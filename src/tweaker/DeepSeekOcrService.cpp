// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "tweaker/DeepSeekOcrService.h"

#include "capture/CameraCapture.h"
#include "common/Event.h"
#include "tweaker/AsrService.h"
#include "tweaker/DeepSeekOcr.h"
#include "tweaker/KeyBoard.h"

#include <QDateTime>
#include <QQmlContext>
#include <QQuickView>
#include <QRegularExpression>
#include <QSet>

namespace mod {

namespace {

constexpr int kMaxGestures = 64;
// OCR 与语音识别背景不同：云端图片识别单张经常 3~9 秒，不能沿用 ASR 的 10 秒超时，
// 否则正常请求会被判超时并重试，反而更慢。
constexpr int kOcrTimeoutMs = 30000;

bool asciiWordChar(QChar c) { return c.isLetterOrNumber() && c.unicode() < 128; }

int contentLength(const QString& text) {
    int count = 0;
    for (QChar c : text) {
        if (c.isLetterOrNumber()) ++count;
    }
    return count;
}

QString cleanCloudMarkup(QString text) {
    // 云端对公式会返回 Markdown/LaTeX；还原成页面里可读的形式，避免 $、\sqrt{} 之类干扰查词。
    static const QRegularExpression sqrtRe(QStringLiteral("\\\\sqrt\\{([^{}]*)\\}"));
    static const QRegularExpression textRe(QStringLiteral("\\\\[a-zA-Z]+\\{([^{}]*)\\}"));
    text.replace(sqrtRe, QStringLiteral("√\\1"));
    text.replace(QStringLiteral("^{\\circ}"), QStringLiteral("°"));
    text.replace(QStringLiteral("^\\circ"), QStringLiteral("°"));
    text.replace(QStringLiteral("\\circ"), QStringLiteral("°"));
    text.replace(QStringLiteral("\\times"), QStringLiteral("×"));
    text.replace(QStringLiteral("\\left"), QString());
    text.replace(QStringLiteral("\\right"), QString());
    text.replace(textRe, QStringLiteral("\\1"));
    text.replace(QStringLiteral("$"), QString());
    text.replace(QStringLiteral("\\("), QString());
    text.replace(QStringLiteral("\\)"), QString());
    text.replace(QStringLiteral("\\["), QString());
    text.replace(QStringLiteral("\\]"), QString());
    return text;
}

bool isSubsequence(const QString& small, const QString& large) {
    if (small.isEmpty() || small.size() >= large.size()) return false;
    int pos = 0;
    for (QChar c : large) {
        if (c == small.at(pos) && ++pos == small.size()) return true;
    }
    return false;
}

} // namespace

DeepSeekOcrService::DeepSeekOcrService() : Logger("DeepSeekOcrService") {
    _load();
    for (int slot = 0; slot < kUploadSlots; ++slot) {
        auto* client = new DeepSeekOcr(this);
        connect(client, &DeepSeekOcr::succeeded, this, [this, slot](const QString& text, int) {
            _finishSuccess(slot, text);
        });
        connect(client, &DeepSeekOcr::failed, this, [this, slot](const QString& reason) {
            _onPartFailed(slot, reason);
        });
        mClients.append(client);
        mSlotImageIndex.append(-1);
        mSlotAttempts.append(0);

        auto* timer = new QTimer(this);
        timer->setSingleShot(true);
        connect(timer, &QTimer::timeout, this, [this, slot]() {
            if (!mBusy) return;
            const int index = mSlotImageIndex.value(slot, -1);
            if (index >= 0) _uploadImage(slot, index);
        });
        mRetryTimers.append(timer);
    }

    auto& camera = capture::CameraCapture::getInstance();
    camera.setScanOcrCaptureEnabled(mEnabled);
    connect(&camera, &capture::CameraCapture::scanOcrImageCaptured, this, &DeepSeekOcrService::_onImageCaptured);
    connect(&camera, &capture::CameraCapture::scanOcrCaptureFailed, this, &DeepSeekOcrService::_onCaptureFailed);

    auto& keyboard = KeyBoard::getInstance();
    connect(&keyboard, &KeyBoard::scanGestureStarted, this, &DeepSeekOcrService::_onScanGestureStarted);
    connect(&keyboard, &KeyBoard::scanFinishedEx, this, &DeepSeekOcrService::_onScanFinishedEx);

    connect(&Event::getInstance(), &Event::beforeUiInitialization, this, [this](QQuickView&, QQmlContext* context) {
        context->setContextProperty("deepSeekOcr", this);
    });
    info("DeepSeek OCR recheck ready: enabled={}", mEnabled);
}

void DeepSeekOcrService::_load() {
    const auto ai = Config::getInstance().read("ai");
    if (!ai.is_object()) return;
    const auto it = ai.find("ocr_button");
    if (it == ai.end() || !it->is_object()) return;
    const auto enabled = it->find("enabled");
    if (enabled != it->end() && enabled->is_boolean()) mEnabled = enabled->get<bool>();
}

void DeepSeekOcrService::setEnabled(bool value) {
    if (mEnabled == value) return;
    mEnabled = value;
    auto ai  = Config::getInstance().read("ai");
    if (!ai.is_object()) ai = json::object();
    if (!ai.contains("ocr_button") || !ai["ocr_button"].is_object()) ai["ocr_button"] = json::object();
    ai["ocr_button"]["enabled"] = value;
    Config::getInstance().write("ai", ai, true);
    capture::CameraCapture::getInstance().setScanOcrCaptureEnabled(value);
    if (!value) {
        _cancelCurrent();
        mGestures.clear();
        mRetryImages.clear();
        mCloudParts.clear();
        mRetryLocalText.clear();
        mAiApplied = false;
        mRetryQuery.clear();
    }
    info("DeepSeek OCR recheck enabled={}", value);
    _bumpState();
    emit settingsChanged();
}

void DeepSeekOcrService::_bumpState() {
    ++mStateVersion;
    emit stateChanged();
}

void DeepSeekOcrService::_cancelCurrent() {
    _resetUploadState();
    mBusy = false;
}

void DeepSeekOcrService::_resetUploadState() {
    for (auto* timer : mRetryTimers) {
        if (timer) timer->stop();
    }
    for (auto* client : mClients) {
        if (client && client->busy()) client->cancel();
    }
    for (int slot = 0; slot < mSlotImageIndex.size(); ++slot) {
        mSlotImageIndex[slot] = -1;
        mSlotAttempts[slot]   = 0;
    }
    mNextUploadIndex = 0;
    mCompletedImages = 0;
}

QString DeepSeekOcrService::_normalize(const QString& value) { return value.simplified().toLower(); }

void DeepSeekOcrService::_onScanGestureStarted() {
    if (!mEnabled) return;
    if (mBusy) {
        _cancelCurrent();
        _bumpState();
    }
    if (mAiApplied) {
        // 上一次 AI 识别已经完成，新扫描不再需要旧扫描的图，清掉避免混入新会话。
        mGestures.clear();
    }
    mRetryImages.clear();
    mCloudParts.clear();
    mRetryLocalText.clear();
    mAiApplied         = false;
    const quint64 next = capture::CameraCapture::getInstance().issuedScanSeq();
    if (!mGestures.isEmpty()) {
        auto& last  = mGestures.last();
        last.endSeq = next;
        last.hasEnd = true;
    }
    Gesture gesture;
    gesture.baselineSeq = next;
    gesture.startedMs   = QDateTime::currentMSecsSinceEpoch();
    mGestures.append(gesture);
    while (mGestures.size() > kMaxGestures) mGestures.removeFirst();
    info("DeepSeek OCR gesture start: gestures={} baselineSeq={}", mGestures.size(), next);
    _bumpState();
}

int DeepSeekOcrService::_groupForSeq(quint64 seq) const {
    for (int i = mGestures.size() - 1; i >= 0; --i) {
        const auto& gesture = mGestures.at(i);
        if (gesture.hasEnd) {
            if (seq >= gesture.baselineSeq && seq < gesture.endSeq) return i;
        } else if (seq >= gesture.baselineSeq) {
            return i;
        }
    }
    return -1;
}

int DeepSeekOcrService::_imageTargetForSeq(quint64 seq) const {
    int fifo = -1;
    for (int i = 0; i < mGestures.size(); ++i) {
        const auto& gesture = mGestures.at(i);
        if (!gesture.finished || gesture.images.isEmpty()) {
            fifo = i;
            break;
        }
    }
    const int bySeq = _groupForSeq(seq);
    if (bySeq >= 0 && (fifo < 0 || bySeq <= fifo)) return bySeq;
    // 只要还有未收尾的手势，晚于下一行 onScanStart 分配 seq 的图仍可能是上一行的候选图
    // （PP-OCR 一行可能落多张）；继续补给最早还缺图的手势，避免多行时把上一行图塞给下一行。
    return fifo;
}

void DeepSeekOcrService::_onImageCaptured(quint64 seq, const QString& data, int width, int height, int pass) {
    if (!mEnabled || data.isEmpty()) return;
    int index = _imageTargetForSeq(seq);
    if (index < 0) {
        // 会话中没有任何未收尾/缺图手势：以这张图开一个手势，避免丢图。
        Gesture gesture;
        gesture.baselineSeq = seq;
        mGestures.append(gesture);
        while (mGestures.size() > kMaxGestures) mGestures.removeFirst();
        index = mGestures.size() - 1;
    }
    mGestures[index].images.append(ScanImage{seq, data, width, height, pass});
    info(
        "DeepSeek OCR image: seq={} pass={} {}x{} -> gesture {} images={}",
        seq,
        pass,
        width,
        height,
        index,
        mGestures[index].images.size()
    );
    _bumpState();
}

void DeepSeekOcrService::_onCaptureFailed(quint64 seq, const QString& error, int pass) {
    Q_UNUSED(seq);
    Q_UNUSED(pass);
    if (!mEnabled) return;
    warn("DeepSeek OCR capture failed: {}", error.left(120).toStdString());
    _bumpState();
}

void DeepSeekOcrService::_onScanFinishedEx(const QString& raw, const QString& merged, int scanType, bool blocked) {
    if (!mEnabled) return;
    int target = -1;
    for (int i = 0; i < mGestures.size(); ++i) {
        if (!mGestures.at(i).finished) {
            target = i;
            break;
        }
    }
    if (target < 0) {
        Gesture gesture;
        if (!mGestures.isEmpty()) {
            const auto& previous = mGestures.last();
            gesture.baselineSeq =
                previous.hasEnd ? previous.endSeq : capture::CameraCapture::getInstance().issuedScanSeq();
        } else {
            gesture.baselineSeq = capture::CameraCapture::getInstance().issuedScanSeq();
        }
        mGestures.append(gesture);
        while (mGestures.size() > kMaxGestures) mGestures.removeFirst();
        target = mGestures.size() - 1;
    }
    auto& gesture      = mGestures[target];
    gesture.raw        = raw;
    gesture.merged     = merged.isEmpty() ? raw : merged;
    gesture.scanType   = scanType;
    gesture.blocked    = blocked;
    gesture.finished   = true;
    gesture.finishedMs = QDateTime::currentMSecsSinceEpoch();
    // 与按下手势顺序 FIFO 配对：完成时把本组终点钉在真实已分配序号，并把后续组起点后移，
    // 解决 PP-OCR 上一行结果晚于下一行开始才到达造成的行归属错位。
    const quint64 finishedSeq = capture::CameraCapture::getInstance().issuedScanSeq();
    gesture.endSeq            = finishedSeq;
    gesture.hasEnd            = true;
    for (int i = target + 1; i < mGestures.size(); ++i) {
        if (mGestures[i].baselineSeq < finishedSeq) mGestures[i].baselineSeq = finishedSeq;
    }
    info(
        "DeepSeek OCR gesture finish: gestures={} images={} rawLen={} mergedLen={} blocked={}",
        mGestures.size(),
        gesture.images.size(),
        gesture.raw.size(),
        gesture.merged.size(),
        blocked
    );
    _bumpState();
}

const DeepSeekOcrService::ScanImage* DeepSeekOcrService::_bestImage(const Gesture& gesture) const {
    const ScanImage* best = nullptr;
    for (const auto& image : gesture.images) {
        if (!best || image.height > best->height
            || (image.height == best->height
                && (image.width > best->width || (image.width == best->width && image.seq > best->seq)))) {
            best = &image;
        }
    }
    return best;
}

QList<int> DeepSeekOcrService::_gesturesForQuery(const QString& query) const {
    QList<int>    result;
    const QString target = _normalize(query);
    if (target.isEmpty()) return result;

    int end = -1;
    for (int i = mGestures.size() - 1; i >= 0; --i) {
        const auto& gesture = mGestures.at(i);
        if (gesture.blocked || !gesture.finished) continue;
        const QString text = gesture.merged.isEmpty() ? gesture.raw : gesture.merged;
        if (_normalize(text) == target) {
            end = i;
            break;
        }
    }
    if (end < 0) return result;
    result.prepend(end);

    // 多行扫描：从最后一行往前回溯到本段起点（merged == raw）。每一段的第一行没有追加基串，
    // 因此合并文本必然等于 raw；用这个边界而不是时间窗/前缀比较，PP-OCR 结果晚到或标点差异
    // 也不会让按钮消失，同时不会把上一段扫描混进本次查询。
    const auto&   endGesture = mGestures.at(end);
    const QString endMerged  = endGesture.merged.isEmpty() ? endGesture.raw : endGesture.merged;
    if (_normalize(endMerged) != _normalize(endGesture.raw)) {
        for (int j = end - 1; j >= 0; --j) {
            const auto& prev = mGestures.at(j);
            if (prev.blocked || !prev.finished) break;
            result.prepend(j);
            const QString prevMerged = prev.merged.isEmpty() ? prev.raw : prev.merged;
            if (_normalize(prevMerged) == _normalize(prev.raw)) break;
        }
    }
    // 如果回溯到的第一段本身已经是“追加后的文本”（merged != raw），说明更早的行已经丢失，
    // 此时绝不能只拿后半段图片上传，宁可隐藏按钮。
    const auto&   first       = mGestures.at(result.first());
    const QString firstMerged = first.merged.isEmpty() ? first.raw : first.merged;
    if (_normalize(firstMerged) != _normalize(first.raw)) return {};
    return result;
}

QList<int> DeepSeekOcrService::_textSessionGestures() const {
    QList<int> result;
    int        end = -1;
    for (int i = mGestures.size() - 1; i >= 0; --i) {
        if (!mGestures.at(i).blocked && mGestures.at(i).finished) {
            end = i;
            break;
        }
    }
    if (end < 0) return result;
    // 只用原生合并文本找段落起点，不设时间窗：用户看结果后再扫下一行、或 PP-OCR
    // 单行延迟较大时，只要原厂 still 把该行追加进了当前查询，前面的图就必须全部保留。
    for (int j = end; j >= 0; --j) {
        const auto& gesture = mGestures.at(j);
        if (gesture.blocked) break;
        result.prepend(j);
        const QString merged = gesture.merged.isEmpty() ? gesture.raw : gesture.merged;
        if (gesture.finished && (!gesture.raw.isEmpty() || !merged.isEmpty())
            && _normalize(merged) == _normalize(gesture.raw)) {
            break;
        }
    }
    return result;
}

QList<int> DeepSeekOcrService::_latestSessionGestures() const {
    QList<int> result;
    int        end = -1;
    for (int i = mGestures.size() - 1; i >= 0; --i) {
        if (!mGestures.at(i).blocked && mGestures.at(i).finished) {
            end = i;
            break;
        }
    }
    if (end < 0) return result;

    bool startFound = false;
    for (int j = end; j >= 0; --j) {
        const auto& gesture = mGestures.at(j);
        if (gesture.blocked) break;
        result.prepend(j);
        const QString merged = gesture.merged.isEmpty() ? gesture.raw : gesture.merged;
        // 每一段第一行：原生合并后文本等于本行 raw。带上结束时间上限，避免极端情况下把
        // 很久以前未收尾的手势误当成这次多行。
        if (gesture.finished && _normalize(merged) == _normalize(gesture.raw)) {
            startFound = true;
            break;
        }
        if (mGestures.at(end).finishedMs > 0 && gesture.startedMs > 0
            && mGestures.at(end).finishedMs - gesture.startedMs > 120000) {
            break;
        }
    }
    if (result.isEmpty()) return {};
    if (!startFound && result.first() != 0) return {};
    for (int index : result) {
        if (!_bestImage(mGestures.at(index))) return {};
    }
    return result;
}

QList<int> DeepSeekOcrService::_recentSessionGestures() const {
    QList<int> result;
    int        end = -1;
    for (int i = mGestures.size() - 1; i >= 0; --i) {
        if (!mGestures.at(i).blocked && mGestures.at(i).finished) {
            end = i;
            break;
        }
    }
    if (end < 0) return result;
    // 多行继续扫描要求抬笔后 2 秒内开始下一行；PP-OCR 结果延迟不影响这个节奏。
    // 因此相邻手势开始时间间隔超过 4 秒就是另一段查询，之前的图不能混进来。
    constexpr qint64 kMaxGestureGapMs = 8000;
    for (int j = end; j >= 0; --j) {
        const auto& gesture = mGestures.at(j);
        if (gesture.blocked) break;
        if (j < end && gesture.startedMs > 0 && mGestures.at(j + 1).startedMs > 0
            && mGestures.at(j + 1).startedMs - gesture.startedMs > kMaxGestureGapMs) {
            break;
        }
        result.prepend(j);
        if (mGestures.at(end).startedMs > 0 && gesture.startedMs > 0
            && mGestures.at(end).startedMs - gesture.startedMs > 120000) {
            result.removeFirst();
            break;
        }
    }
    return result;
}

QList<int> DeepSeekOcrService::_retryTargets(const QString& query) const {
    const auto valid = [this](const QList<int>& indices) {
        if (indices.isEmpty()) return false;
        for (int index : indices) {
            if (!mGestures.at(index).images.isEmpty()) return true;
        }
        return false;
    };
    // 首选按原生合并文本回溯的整段会话（不设时间窗，慢节奏/PP-OCR 延迟也不会丢前几行）。
    // 只要该会话内有任意一张图就允许按钮；点击时会把会话里所有手势的图都拿出来。
    auto indices = _textSessionGestures();
    if (valid(indices)) return indices;
    // 文本会话里暂时没有任何图（例如图片晚到/归到别的组）：再退回按当前查询/最近时序找。
    indices = _gesturesForQuery(query);
    if (valid(indices)) return indices;
    // 多行查询在极少数情况下当前查询文本与原厂 merged 有细微差异；只要当前页面仍是扫描结果，
    // 就回退到“最近一次扫描会话”的全部图片，而不是让按钮消失。
    indices = _latestSessionGestures();
    if (valid(indices)) return indices;
    indices = _recentSessionGestures();
    return valid(indices) ? indices : QList<int>{};
}

bool DeepSeekOcrService::canRetry(const QString& query) const {
    if (!mEnabled || query.simplified().isEmpty()) return false;
    if (mAiApplied) return false;
    if (mBusy) return _normalize(query) == _normalize(mRetryQuery);
    return !_retryTargets(query).isEmpty();
}

void DeepSeekOcrService::retry(const QString& query) {
    if (!mEnabled) {
        emit retryFailed(query, QStringLiteral("未启用 DeepSeek OCR"));
        return;
    }
    if (mBusy) {
        emit retryFailed(query, QStringLiteral("正在识别中，请稍候"));
        return;
    }
    if (mAiApplied) {
        emit retryFailed(query, QStringLiteral("本次扫描已完成 AI 识别"));
        return;
    }
    const auto indices = _retryTargets(query);
    if (indices.isEmpty()) {
        emit retryFailed(query, QStringLiteral("没有本次扫描的可用图片"));
        return;
    }
    QStringList images;
    QStringList imageSizes;
    // 捕获层已经把 all_result 切成单行图。这里去掉整次请求内重复的图片，再按扫描顺序
    // 分批并发上传；合并仍按图片顺序进行。
    QSet<QString> seenImages;
    for (int index : indices) {
        const auto& gesture = mGestures.at(index);
        for (const auto& image : gesture.images) {
            if (image.data.isEmpty() || seenImages.contains(image.data)) continue;
            seenImages.insert(image.data);
            images.append(image.data);
            imageSizes.append(QStringLiteral("%1x%2").arg(image.width).arg(image.height));
        }
    }
    if (images.isEmpty()) {
        emit retryFailed(query, QStringLiteral("没有本次扫描的可用图片"));
        return;
    }
    const QString key = AsrService::getInstance().deepSeekApiKey();
    if (key.isEmpty()) {
        emit retryFailed(query, QStringLiteral("未配置 DeepSeek API Key，请在「文字和语音识别」中配置"));
        return;
    }

    mRetryQuery      = query;
    mRetryScanType   = mGestures.at(indices.last()).scanType >= 0 ? mGestures.at(indices.last()).scanType : 1;
    mRetryLocalText  = mGestures.at(indices.last()).merged.isEmpty() ? mGestures.at(indices.last()).raw
                                                                     : mGestures.at(indices.last()).merged;
    mRetryImages     = images;
    mNextUploadIndex = 0;
    mCompletedImages = 0;
    mCloudParts      = QStringList();
    for (int i = 0; i < images.size(); ++i) mCloudParts.append(QString());
    for (int slot = 0; slot < mSlotImageIndex.size(); ++slot) {
        mSlotImageIndex[slot] = -1;
        mSlotAttempts[slot]   = 0;
        mRetryTimers[slot]->stop();
    }
    mBusy = true;
    _bumpState();
    info(
        "DeepSeek OCR recheck start: gestures={} images={} sizes=[{}] concurrency={}",
        indices.size(),
        images.size(),
        imageSizes.join(QLatin1Char(' ')).toStdString(),
        kUploadSlots
    );
    _startUploads();
}

void DeepSeekOcrService::_startUploads() {
    if (!mBusy) return;
    for (int slot = 0; slot < mSlotImageIndex.size(); ++slot) {
        if (mSlotImageIndex.at(slot) >= 0) continue;
        if (mNextUploadIndex >= mRetryImages.size()) break;
        const int index     = mNextUploadIndex++;
        mSlotAttempts[slot] = 0;
        _uploadImage(slot, index);
    }
    if (mCompletedImages >= mRetryImages.size()) {
        _finishCloud();
    }
}

void DeepSeekOcrService::_uploadImage(int slot, int index) {
    if (!mBusy || slot < 0 || slot >= mClients.size()) return;
    if (index < 0 || index >= mRetryImages.size()) return;
    mSlotImageIndex[slot]       = index;
    const QString    base64Data = mRetryImages.at(index);
    const QByteArray image      = QByteArray::fromBase64(base64Data.toLatin1());
    if (image.isEmpty()) {
        _onPartFailed(slot, QStringLiteral("扫描图片为空"));
        return;
    }
    const QString key = AsrService::getInstance().deepSeekApiKey();
    if (key.isEmpty()) {
        _finishFailure(QStringLiteral("未配置 DeepSeek API Key，请在「文字和语音识别」中配置"));
        return;
    }
    // recognize() 失败时会通过 failed 信号回调 _onPartFailed，这里不重复处理。
    mClients.at(slot)->recognize(image, QStringLiteral("image/jpeg"), key, kOcrTimeoutMs);
}

void DeepSeekOcrService::_finishSuccess(int slot, const QString& text) {
    if (!mBusy) return;
    const int index = mSlotImageIndex.value(slot, -1);
    if (index < 0) return;
    // 保留云端返回的换行：每张图可能返回多行，后面要逐行去重/去碎片。
    QString part = text.trimmed();
    if (part.isEmpty()) {
        _onPartFailed(slot, QStringLiteral("没有识别出文字"));
        return;
    }
    mCloudParts[index]    = part;
    mSlotImageIndex[slot] = -1;
    mSlotAttempts[slot]   = 0;
    ++mCompletedImages;
    const int total = mRetryImages.size();
    info("DeepSeek OCR part {}/{} chars={} slot={}", mCompletedImages, total, part.size(), slot);
    if (mCompletedImages >= total) {
        _finishCloud();
        return;
    }
    _startUploads();
}

void DeepSeekOcrService::_onPartFailed(int slot, const QString& reason) {
    if (!mBusy) return;
    const int index = mSlotImageIndex.value(slot, -1);
    if (index < 0) return;
    // 单张请求偶发失败（网络、限流、云端临时返回空文本）时自动退避重试；不因一张失败就丢掉整段。
    constexpr int kMaxRetries = 2;
    if (mSlotAttempts[slot] < kMaxRetries) {
        ++mSlotAttempts[slot];
        warn(
            "DeepSeek OCR part {}/{} retry {}/{} slot={}: {}",
            index + 1,
            mRetryImages.size(),
            mSlotAttempts[slot],
            kMaxRetries,
            slot,
            reason.left(120).toStdString()
        );
        mRetryTimers[slot]->start(600 * mSlotAttempts[slot]);
        _bumpState();
        return;
    }
    _finishFailure(QStringLiteral("第 %1/%2 张图识别失败：%3").arg(index + 1).arg(mRetryImages.size()).arg(reason));
}

QString DeepSeekOcrService::_mergeCloudParts() const {
    const auto compact = [](const QString& text) {
        QString out;
        for (QChar c : text) {
            if (c.isLetterOrNumber()) out += c.toLower();
        }
        return out;
    };
    const auto appendLine = [](QString& result, const QString& piece) {
        if (piece.isEmpty()) return;
        if (result.endsWith(QLatin1Char('-'))) {
            result.chop(1);
            result += piece;
        } else {
            if (!result.isEmpty() && asciiWordChar(result.back()) && asciiWordChar(piece.front()))
                result += QLatin1Char(' ');
            result += piece;
        }
    };

    // 每张图只裁一行，但相邻手势的图仍可能重复同一行，云端单张也可能多回一行。
    // 因此在整个请求范围内按行归并：去掉重复行、被长行包含的碎片和单字标号。
    QList<QPair<QString, QString>> lines;
    for (const QString& part : mCloudParts) {
        const QStringList partLines = part.split(QLatin1Char('\n'));
        for (const QString& rawLine : partLines) {
            QString line = cleanCloudMarkup(rawLine);
            line         = line.simplified();
            if (line.isEmpty()) continue;
            const QString norm = compact(line);
            if (norm.isEmpty()) continue;
            lines.append({line, norm});
        }
    }
    bool hasLong = false;
    for (const auto& entry : lines) {
        if (entry.second.size() >= 6) hasLong = true;
    }
    QList<QPair<QString, QString>> kept;
    for (int j = 0; j < lines.size(); ++j) {
        const QString& line = lines.at(j).first;
        const QString& norm = lines.at(j).second;
        // 单个标点/单字母选项标号（A.、C.、1）是截图边缘噪声，直接丢弃。
        if (norm.size() <= 2) continue;
        // 较短且没有选项编号的碎片（如“正确的是(”“传播速度，”）在有长行时丢弃。
        if (hasLong && norm.size() <= 4) continue;
        bool fragment = false;
        for (int k = 0; k < lines.size(); ++k) {
            if (k == j) continue;
            const QString& other = lines.at(k).second;
            if (other.size() > norm.size() + 1 && isSubsequence(norm, other)) {
                fragment = true;
                break;
            }
        }
        if (fragment) continue;
        bool duplicate = false;
        for (const auto& present : kept) {
            if (present.second == norm) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) continue;
        kept.append({line, norm});
    }
    if (kept.isEmpty()) {
        // 全部被判成碎片时，至少保留最长的一行，避免整段凭空消失。
        int best = -1;
        for (int j = 0; j < lines.size(); ++j) {
            if (best < 0 || lines.at(j).second.size() > lines.at(best).second.size()) best = j;
        }
        if (best >= 0) kept.append(lines.at(best));
    }
    QString result;
    for (const auto& entry : kept) {
        appendLine(result, entry.first);
    }
    return result.trimmed();
}

void DeepSeekOcrService::_finishCloud() {
    if (!mBusy) return;
    _resetUploadState();
    const QString clean = _mergeCloudParts();
    if (clean.isEmpty()) {
        _finishFailure(QStringLiteral("没有识别出文字"));
        return;
    }
    const int localChars = contentLength(mRetryLocalText);
    const int cloudChars = contentLength(clean);
    info("DeepSeek OCR complete: cloudChars={} localChars={}", cloudChars, localChars);
    const QString query = mRetryQuery;
    const int     type  = mRetryScanType;
    mAiApplied          = true;
    mBusy               = false;
    _bumpState();
    emit retrySucceeded(query, clean, type);
}

void DeepSeekOcrService::_finishFailure(const QString& reason) {
    if (!mBusy) return;
    const QString query = mRetryQuery;
    _resetUploadState();
    mBusy = false;
    _bumpState();
    emit retryFailed(query, reason.isEmpty() ? QStringLiteral("DeepSeek OCR 识别失败") : reason.left(200));
}

void DeepSeekOcrService::clearScanContext() {
    _resetUploadState();
    mBusy = false;
    mGestures.clear();
    mRetryImages.clear();
    mCloudParts.clear();
    mRetryLocalText.clear();
    mRetryQuery.clear();
    _bumpState();
}

} // namespace mod
