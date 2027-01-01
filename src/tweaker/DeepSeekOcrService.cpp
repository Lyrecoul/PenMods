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

#include <QNetworkAccessManager>
#include <QQmlContext>
#include <QQuickView>
#include <QRegularExpression>
#include <QSet>

namespace mod {

namespace {

constexpr int    kMaxGestures           = 64;
constexpr qint64 kMaxBufferedImageBytes = 8 * 1024 * 1024;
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
        connect(client, &DeepSeekOcr::failed, this, [this, slot, client](const QString& reason) {
            _onPartFailed(slot, reason, client->lastErrorRetryable());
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
        mRetryApiKey.clear();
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

void DeepSeekOcrService::_trimGestureBuffer() {
    while (mGestures.size() > kMaxGestures) mGestures.removeFirst();
    qint64 totalBytes = 0;
    for (const auto& gesture : mGestures) {
        for (const auto& image : gesture.images) totalBytes += image.data.size();
    }
    while (totalBytes > kMaxBufferedImageBytes && mGestures.size() > 1) {
        for (const auto& image : mGestures.first().images) totalBytes -= image.data.size();
        mGestures.removeFirst();
    }
}

void DeepSeekOcrService::_onImageCaptured(quint64 seq, const QString& data, int width, int height, int pass) {
    if (!mEnabled || data.isEmpty()) return;
    const QByteArray rawBytes = QByteArray::fromBase64(data.toLatin1());
    if (rawBytes.isEmpty()) return;
    int index = _imageTargetForSeq(seq);
    if (index < 0) {
        // 会话中没有任何未收尾/缺图手势：以这张图开一个手势，避免丢图。
        Gesture gesture;
        gesture.baselineSeq = seq;
        mGestures.append(gesture);
        index = mGestures.size() - 1;
    }
    mGestures[index].images.append(ScanImage{seq, rawBytes, width, height, pass});
    _trimGestureBuffer();
    if (index >= mGestures.size()) index = mGestures.size() - 1;
    info(
        "DeepSeek OCR image: seq={} pass={} {}x{} bytes={} -> gesture {} images={}",
        seq,
        pass,
        width,
        height,
        rawBytes.size(),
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

QList<int> DeepSeekOcrService::_retryTargets(const QString& query) const {
    const auto indices = _textSessionGestures();
    if (indices.isEmpty()) return {};
    const auto& last = mGestures.at(indices.last());
    const QString text = last.merged.isEmpty() ? last.raw : last.merged;
    if (_normalize(text) != _normalize(query)) return {};
    for (int index : indices) {
        const auto& gesture = mGestures.at(index);
        if (!gesture.finished || gesture.blocked || gesture.images.isEmpty()) return {};
    }
    return indices;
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
    QList<QByteArray> images;
    QStringList       imageSizes;
    // 捕获层已经把 all_result 切成单行图。这里去掉整次请求内重复的图片，再按扫描顺序
    // 分批并发上传；合并仍按图片顺序进行。
    QSet<QByteArray> seenImages;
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
    if (!mNetwork) {
        mNetwork = new QNetworkAccessManager(this);
        for (auto* client : mClients) {
            if (client) client->setNetworkAccessManager(mNetwork);
        }
    }

    mRetryQuery      = query;
    mRetryScanType   = mGestures.at(indices.last()).scanType >= 0 ? mGestures.at(indices.last()).scanType : 1;
    mRetryLocalText  = mGestures.at(indices.last()).merged.isEmpty() ? mGestures.at(indices.last()).raw
                                                                     : mGestures.at(indices.last()).merged;
    mRetryImages     = images;
    mRetryApiKey     = key;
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
    mSlotImageIndex[slot]  = index;
    const QByteArray image = mRetryImages.at(index);
    if (image.isEmpty()) {
        _onPartFailed(slot, QStringLiteral("扫描图片为空"), false);
        return;
    }
    if (mRetryApiKey.isEmpty()) {
        _finishFailure(QStringLiteral("未配置 DeepSeek API Key，请在「文字和语音识别」中配置"));
        return;
    }
    // recognize() 失败时会通过 failed 信号回调 _onPartFailed，这里不重复处理。
    mClients.at(slot)->recognize(image, QStringLiteral("image/jpeg"), mRetryApiKey, kOcrTimeoutMs);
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

void DeepSeekOcrService::_onPartFailed(int slot, const QString& reason, bool retryable) {
    if (!mBusy) return;
    const int index = mSlotImageIndex.value(slot, -1);
    if (index < 0) return;
    // 单张请求偶发失败（网络、限流、云端临时返回空文本）时自动退避重试；4xx/空图等确定性错误直接失败。
    constexpr int kMaxRetries = 2;
    if (retryable && mSlotAttempts[slot] < kMaxRetries) {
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
