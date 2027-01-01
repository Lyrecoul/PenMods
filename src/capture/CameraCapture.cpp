// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "capture/CameraCapture.h"

#include "common/Event.h"
#include "tweaker/KeyBoard.h"

#include <QBuffer>
#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QFile>
#include <QImage>
#include <QImageReader>
#include <QMetaObject>
#include <QPainter>
#include <QQmlContext>
#include <QQuickView>
#include <QRunnable>
#include <QThreadPool>

#include <cstring>
#include <dlfcn.h>
#include <limits>
#include <pthread.h>
#include <spdlog/spdlog.h>
#include <type_traits>
#include <utility>

namespace mod::capture {

namespace {

constexpr int    MaxBase64Chars          = 16 * 1024 * 1024;
constexpr int    MaxStitchBase64Chars    = 24 * 1024 * 1024;
constexpr qint64 MaxImagePixels          = 12 * 1024 * 1024;
constexpr qint64 MaxCompositeImagePixels = 16 * 1024 * 1024;
// Raw (still encoded) frames queued for the scan worker before a frame is processed
// inline instead. Only reached when scans arrive faster than they can be decoded.
constexpr qint64 MaxPendingScanBytes = 24 * 1024 * 1024;

struct ImageProcessResult {
    QString data;
    QString error;
};

template <typename Function>
class ImageTask final : public QRunnable {
public:
    explicit ImageTask(Function function) : mFunction(std::move(function)) {}

    void run() override { mFunction(); }

private:
    Function mFunction;
};

template <typename Function>
QRunnable* makeImageTask(Function&& function) {
    using Task = ImageTask<std::decay_t<Function>>;
    return new Task(std::forward<Function>(function));
}

ImageProcessResult decodeImage(const QString& base64Data, QImage& image) {
    if (base64Data.isEmpty()) {
        return {{}, "图片数据为空"};
    }
    if (base64Data.size() > MaxBase64Chars) {
        return {{}, "图片数据过大"};
    }

    QByteArray decoded = QByteArray::fromBase64(base64Data.toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
    if (decoded.isEmpty()) {
        return {{}, "图片解码失败"};
    }
    {
        QBuffer header(&decoded);
        header.open(QIODevice::ReadOnly);
        QImageReader reader(&header);
        const QSize  dims = reader.canRead() ? reader.size() : QSize();
        if (!dims.isEmpty() && qint64(dims.width()) * dims.height() > MaxImagePixels) {
            return {{}, "图片分辨率过高"};
        }
    }
    if (!image.loadFromData(decoded)) {
        return {{}, "图片解码失败"};
    }
    if (qint64(image.width()) * image.height() > MaxImagePixels) {
        image = {};
        return {{}, "图片分辨率过高"};
    }
    return {};
}

ImageProcessResult cropImageImpl(const QString& base64Data, int x, int y, int w, int h) {
    QImage image;
    auto   decoded = decodeImage(base64Data, image);
    if (!decoded.error.isEmpty()) {
        return decoded;
    }

    x = std::max(0, std::min(image.width() - 1, x));
    y = std::max(0, std::min(image.height() - 1, y));
    w = std::max(1, std::min(image.width() - x, w));
    h = std::max(1, std::min(image.height() - y, h));

    QImage     cropped = image.copy(x, y, w, h);
    QByteArray ba;
    QBuffer    buffer(&ba);
    buffer.open(QIODevice::WriteOnly);
    if (!cropped.save(&buffer, "JPEG", 90)) {
        return {{}, "裁剪图片编码失败"};
    }
    return {QString::fromLatin1(ba.toBase64()), {}};
}

ImageProcessResult stitchImagesImpl(const QStringList& imageList, const QString& direction) {
    if (imageList.size() < 2) {
        return {{}, "至少需要两张图片"};
    }
    if (direction != "horizontal" && direction != "vertical") {
        return {{}, "拼接方向无效"};
    }

    qint64 totalBase64Chars = 0;
    for (const auto& imageData : imageList) {
        totalBase64Chars += imageData.size();
        if (totalBase64Chars > MaxStitchBase64Chars) {
            return {{}, "待拼接图片总大小过大"};
        }
    }

    const bool horizontal  = direction == "horizontal";
    qint64     totalWidth  = 0;
    qint64     totalHeight = 0;
    int        maxWidth    = 0;
    int        maxHeight   = 0;

    // Pass 1: header-only dimension probe so we never hold all decoded QImages in RAM at once.
    QVector<QSize> sizes;
    sizes.reserve(imageList.size());
    for (const auto& imageData : imageList) {
        if (imageData.isEmpty()) return {{}, "图片数据为空"};
        if (imageData.size() > MaxBase64Chars) return {{}, "图片数据过大"};
        QByteArray decoded = QByteArray::fromBase64(imageData.toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
        if (decoded.isEmpty()) return {{}, "图片解码失败"};
        QBuffer      header(&decoded);
        header.open(QIODevice::ReadOnly);
        QImageReader reader(&header);
        QSize        dims = reader.canRead() ? reader.size() : QSize();
        if (dims.isEmpty()) {
            QImage probe;
            if (!probe.loadFromData(decoded) || probe.isNull()) return {{}, "图片解码失败"};
            dims = probe.size();
        }
        if (dims.isEmpty() || qint64(dims.width()) * dims.height() > MaxImagePixels) {
            return {{}, "图片分辨率过高"};
        }
        if (horizontal) {
            totalWidth  += dims.width();
            maxHeight    = std::max(maxHeight, dims.height());
            totalHeight  = maxHeight;
        } else {
            totalHeight += dims.height();
            maxWidth     = std::max(maxWidth, dims.width());
            totalWidth   = maxWidth;
        }
        if (totalWidth <= 0 || totalHeight <= 0 || totalWidth * totalHeight > MaxCompositeImagePixels
            || totalWidth > std::numeric_limits<int>::max() || totalHeight > std::numeric_limits<int>::max()) {
            return {{}, "拼接结果尺寸过大"};
        }
        sizes.append(dims);
    }

    QImage composite(static_cast<int>(totalWidth), static_cast<int>(totalHeight), QImage::Format_RGB32);
    if (composite.isNull()) {
        return {{}, "无法分配拼接图片内存"};
    }
    composite.fill(Qt::white);
    QPainter painter(&composite);

    // Pass 2: stream-decode each image one by one directly onto composite.
    int offset = 0;
    for (int i = 0; i < imageList.size(); ++i) {
        QImage image;
        auto   decoded = decodeImage(imageList.at(i), image);
        if (!decoded.error.isEmpty()) {
            painter.end();
            return decoded;
        }
        if (image.size() != sizes.at(i)) {
            painter.end();
            return {{}, "图片解码失败"};
        }
        if (horizontal) {
            painter.drawImage(offset, 0, image);
            offset += image.width();
        } else {
            painter.drawImage(0, offset, image);
            offset += image.height();
        }
    }
    painter.end();

    QByteArray ba;
    QBuffer    buffer(&ba);
    buffer.open(QIODevice::WriteOnly);
    if (!composite.save(&buffer, "JPEG", 90)) {
        return {{}, "拼接图片编码失败"};
    }
    return {QString::fromLatin1(ba.toBase64()), {}};
}

} // namespace

// ── call ydstitch_save_img across ABI boundary ─────────────────────
//
// libYoudaoStitch.so's ydstitch_save_img() returns libstdc++ std::string
// (32 bytes on ARM64) via X8 hidden pointer (Itanium C++ ABI).
// PenMods uses libc++, so we cannot use std::string directly.
//
// A 32-byte POD struct triggers the same X8 calling convention on ARM64
// (AAPCS64: structs > 16 bytes returned via hidden pointer).

struct StitchString {
    char data[32];
};

static_assert(sizeof(StitchString) == 32, "must match libstdc++ std::string size");

static bool parseStitchString(const StitchString& s, std::string& out) {
    const char* data   = nullptr;
    size_t      length = 0;
    std::memcpy(&data, s.data, 8);
    std::memcpy(&length, s.data + 8, 8);

    uint64 dataAddr = reinterpret_cast<uint64>(data);
    uint64 objAddr  = reinterpret_cast<uint64>(&s);

    if (dataAddr >= objAddr && dataAddr < objAddr + sizeof(StitchString)) {
        data = s.data + 16;
    }

    if (!data || length == 0) {
        return false;
    }
    out.assign(data, length);
    return true;
}

static bool callYdstitchSaveImg(std::string& outPath) {
    static void* sym = nullptr;
    if (!sym) {
        sym = dlsym(RTLD_DEFAULT, "ydstitch_save_img");
        if (!sym) {
            static bool once = false;
            if (!once) {
                once = true;
                spdlog::warn("[CameraCapture] ydstitch_save_img not found.");
            }
            return false;
        }
    }

    using Fn = StitchString (*)();
    auto fn  = reinterpret_cast<Fn>(sym);

    StitchString result = fn();

    const bool valid = parseStitchString(result, outPath);
    // The returned path owns libstdc++ storage. Destroy it with its own ABI,
    // otherwise every continuous scan leaks the native path allocation.
    using StringDestructor    = void (*)(StitchString*);
    static auto destroyString = reinterpret_cast<StringDestructor>(
        dlsym(RTLD_DEFAULT, "_ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEED1Ev")
    );
    if (destroyString) destroyString(&result);
    if (!valid) {
        spdlog::warn("[CameraCapture] ydstitch_save_img returned empty/invalid path.");
        return false;
    }
    spdlog::info("[CameraCapture] ydstitch_save_img -> {}", outPath);
    return true;
}

// 厂商 all_result 保留当前已完成行的完整渲染结果（8UC1，灰度）。OCR_capture 返回时它
// 常常已经被重置为下一行的空白画布（70x109），所以要在 OCR_capture 进入时抓上一行、
// 手势结束时抓最终图；读取时用厂商 result_mutex 保护，避免与拼接线程竞争。
static QImage readYdstitchAllResult() {
    static auto mutex = static_cast<pthread_mutex_t*>(dlsym(RTLD_DEFAULT, "result_mutex"));
    bool locked = false;
    if (mutex) {
        // 厂商拼接线程只会短暂持有该锁；短暂重试，避免恰好撞上时丢掉一行完整图。
        for (int attempt = 0; attempt < 10; ++attempt) {
            if (pthread_mutex_trylock(mutex) == 0) {
                locked = true;
                break;
            }
            usleep(1000);
        }
        if (!locked) return {};
    }
    auto unlock = [&]() {
        if (locked) pthread_mutex_unlock(mutex);
    };
    static const auto* mat = static_cast<const char*>(dlsym(RTLD_DEFAULT, "all_result"));
    if (!mat) {
        unlock();
        return {};
    }
    int    flags = 0, dims = 0, rows = 0, cols = 0;
    quintptr data = 0;
    std::memcpy(&flags, mat, sizeof(int));
    std::memcpy(&dims, mat + 4, sizeof(int));
    std::memcpy(&rows, mat + 8, sizeof(int));
    std::memcpy(&cols, mat + 12, sizeof(int));
    std::memcpy(&data, mat + 16, sizeof(quintptr));
    if (dims != 2 || rows <= 0 || cols <= 0 || !data) {
        unlock();
        return {};
    }
    if (qint64(rows) * cols > MaxImagePixels) {
        unlock();
        return {};
    }
    // flags & 0xFFF: depth=低3位, channels=(bits 3..11)+1。
    const int depth    = flags & 7;
    const int channels = ((flags >> 3) & 511) + 1;
    if (depth != 0 || (channels != 1 && channels != 3) || !(flags & 0x4000)) {
        unlock();
        return {};
    }
    const QImage::Format format = channels == 1 ? QImage::Format_Grayscale8 : QImage::Format_RGB888;
    QImage image(reinterpret_cast<const uchar*>(data), cols, rows, cols * channels, format);
    QImage copy = image.isNull() ? QImage() : image.copy();
    unlock();
    return copy;
}

// all_result 在每行开始时只有 70px 空白画布；要求有一定宽度与墨迹，避免把空白/一行边缘
// 上传给云端（否则云端会返回 1~2 个字的噪声并把结果拼乱）。
bool allResultHasText(const QImage& image) {
    if (image.isNull()) return false;
    if (image.width() < 100) return false;
    const QImage gray = image.format() == QImage::Format_Grayscale8
                            ? image
                            : image.convertToFormat(QImage::Format_Grayscale8);
    qint64 total = 0, dark = 0;
    for (int y = 0; y < gray.height(); y += 2) {
        const uchar* line = gray.constScanLine(y);
        for (int x = 0; x < gray.width(); x += 2) {
            ++total;
            if (line[x] < 120) ++dark;
        }
    }
    return total > 0 && dark >= 12 && dark * 1000 >= total * 2;
}

// all_result 实际是一块约两行高的画布（已完成的两行 + 下一行的半截图）。整张上传会让
// 云端每次复读同样的行，多张叠加后文本重复。按行墨迹投影切成单行，只保留高度接近
// 完整行的带（丢弃底部半截），这样每个上传请求只识别一行，云端结果就能按行去重。
QList<QImage> extractYdstitchLineImages(const QImage& image) {
    QList<QImage> lines;
    if (image.isNull()) return lines;
    const QImage gray = image.format() == QImage::Format_Grayscale8
                            ? image
                            : image.convertToFormat(QImage::Format_Grayscale8);
    const int width  = gray.width();
    const int height = gray.height();
    if (width <= 0 || height <= 0) return lines;

    QList<int> inkCounts;
    inkCounts.reserve(height);
    for (int y = 0; y < height; ++y) {
        const uchar* row = gray.constScanLine(y);
        int          count = 0;
        for (int x = 0; x < width; ++x) {
            if (row[x] < 140) ++count;
        }
        inkCounts.append(count);
    }

    // 间隙里的压缩噪点远低于整行文字的覆盖率，2.5% 宽度可把两行分开。
    const int needed = std::max(3, width / 40);
    QList<QPair<int, int>> bands;
    int                    start = -1;
    for (int y = 0; y <= height; ++y) {
        const bool inked = y < height && inkCounts.at(y) >= needed;
        if (inked && start < 0) start = y;
        if (!inked && start >= 0) {
            bands.append({start, y});
            start = -1;
        }
    }
    if (bands.isEmpty()) return lines;

    int maxBandHeight = 0;
    for (const auto& band : bands) {
        maxBandHeight = std::max(maxBandHeight, band.second - band.first);
    }
    const int minBandHeight = std::max(16, maxBandHeight * 55 / 100);
    for (const auto& band : bands) {
        if (band.second - band.first < minBandHeight) continue; // 底部未扫完的那一行
        int minX = width, maxX = -1;
        for (int y = band.first; y < band.second; ++y) {
            const uchar* row = gray.constScanLine(y);
            for (int x = 0; x < width; ++x) {
                if (row[x] < 140) {
                    minX = std::min(minX, x);
                    maxX = std::max(maxX, x);
                }
            }
        }
        if (maxX < minX) continue;
        const int  padX = 6, padY = 3;
        const QRect rect(
            std::max(0, minX - padX),
            std::max(0, band.first - padY),
            std::min(width, maxX + 1 + padX) - std::max(0, minX - padX),
            std::min(height, band.second + padY) - std::max(0, band.first - padY)
        );
        if (rect.width() < 100 || rect.height() <= 0) continue;
        lines.append(gray.copy(rect));
    }
    return lines;
}

QByteArray lineImageHash(const QImage& image) {
    QImage gray = image.format() == QImage::Format_Grayscale8
                      ? image
                      : image.convertToFormat(QImage::Format_Grayscale8);
    QByteArray bytes(reinterpret_cast<const char*>(gray.constBits()), gray.sizeInBytes());
    return QCryptographicHash::hash(bytes, QCryptographicHash::Sha1);
}

// ── CameraCapture ──────────────────────────────────────────────────

CameraCapture::CameraCapture() {
    mCfg = Config::getInstance().read(mClassName);
    // Capture is a page-owned runtime state, never a persisted preference.
    mCaptureEnabled     = false;
    const auto cropMode = mCfg.value("default_crop_mode", std::string("upper"));
    mDefaultCropMode    = cropMode == "upper" ? 1 : cropMode == "lower" ? 2 : 0;

    // Scan frames are decoded/re-encoded here instead of on the capture thread. A single
    // worker keeps them in capture order (QThreadPool runs queued tasks FIFO) and never
    // holds more than one decoded frame at a time.
    mScanPool.setMaxThreadCount(1);

    // Snapshot issued frames before the OCR hooks enqueue this scan's images.
    connect(
        &Event::getInstance(),
        &Event::ocrStarted,
        this,
        [this]() { emit scanStarted(mScanSeq.load(std::memory_order_relaxed)); },
        Qt::DirectConnection
    );

    connect(&Event::getInstance(), &Event::beforeUiInitialization, [this](QQuickView& view, QQmlContext* context) {
        context->setContextProperty("cameraCapture", this);
    });

}

CameraCapture::~CameraCapture() { mScanPool.waitForDone(); }

bool CameraCapture::isCaptureEnabled() const { return mCaptureEnabled; }

void CameraCapture::setCaptureEnabled(bool val) {
    if (mCaptureEnabled.exchange(val) != val) {
        emit captureEnabledChanged();
    }
}

void CameraCapture::setScanOcrCaptureEnabled(bool val) { mScanOcrCaptureEnabled = val; }

bool CameraCapture::isScanOcrCaptureEnabled() const { return mScanOcrCaptureEnabled; }

QString CameraCapture::defaultStitchDirection() const {
    return mCfg.value("default_stitch_direction", std::string("vertical")) == "horizontal" ? "horizontal" : "vertical";
}

QString CameraCapture::defaultCropMode() const {
    const int mode = mDefaultCropMode.load();
    return mode == 1 ? "upper" : mode == 2 ? "lower" : "none";
}

void CameraCapture::setDefaultStitchDirection(const QString& direction) {
    if ((direction != "horizontal" && direction != "vertical") || direction == defaultStitchDirection()) return;
    UPDATE_CFG("default_stitch_direction", direction.toStdString());
    emit defaultsChanged();
}

void CameraCapture::setDefaultCropMode(const QString& mode) {
    if ((mode != "upper" && mode != "lower" && mode != "none") || mode == defaultCropMode()) return;
    mDefaultCropMode = mode == "upper" ? 1 : mode == "lower" ? 2 : 0;
    UPDATE_CFG("default_crop_mode", mode.toStdString());
    emit defaultsChanged();
}

void CameraCapture::onScanComplete(int pass) {
    const bool ocrEnabled = mScanOcrCaptureEnabled.load(std::memory_order_relaxed);
    QList<LineImage> lineImages;
    {
        QMutexLocker locker(&mLinesMutex);
        if (!ocrEnabled) {
            mLineImages.clear();
        }
        lineImages = ocrEnabled ? mLineImages : QList<LineImage>{};
        if (ocrEnabled) mLineImages.clear();
    }
    if (!mCaptureEnabled && !ocrEnabled) {
        return;
    }

    // One sequence number per scan, taken before anything can fail: imageCaptured and
    // captureFailed are then emitted in exactly the order the scans happened, even though
    // most of the work now runs on the scan worker (the old code emitted inline, in order).
    const quint64 seq = mScanSeq++;
    // 多行手势内每次 OCR_capture 已经把 all_result 切成若干单行图；这里先收集，统一通过
    // postScanResult()/mPendingScanResults 按扫描顺序在主线程发出。
    QList<LineImage> extraOcrLines;
    const bool lineImagesReady = ocrEnabled && !lineImages.isEmpty();
    if (lineImagesReady) {
        extraOcrLines.append(lineImages);
    }
    spdlog::info(
        "[CameraCapture] OCR emit seq={} pass={} lineImages={}",
        seq,
        pass,
        lineImages.size()
    );
    bool finalImageReady = false;
    // 每次手势结束都从最终 all_result 抓最后一行；先哈希去重再做 JPEG+Base64 编码。
    if (ocrEnabled) {
        const QImage finalImage = readYdstitchAllResult();
        const QList<QImage> finalLines = extractYdstitchLineImages(finalImage);
        QList<LineImage>    finalImages;
        // 手势结束时的 all_result 可能同时包含上一行和最后一行；上一行在下一行开始抓图
        // 时已经抓到，这里只取最后一条完整行，避免同文重复。
        QList<QImage> lastFinalLines;
        if (!finalLines.isEmpty()) lastFinalLines.append(finalLines.last());
        for (const auto& lineImage : lastFinalLines) {
            if (!allResultHasText(lineImage)) continue;
            const QByteArray hash = lineImageHash(lineImage);
            {
                QMutexLocker locker(&mLinesMutex);
                if (mLineImageHashes.contains(hash)) continue;
                mLineImageHashes.insert(hash);
            }
            QByteArray bytes;
            QBuffer    buffer(&bytes);
            buffer.open(QIODevice::WriteOnly);
            if (!lineImage.save(&buffer, "JPEG", 90) || bytes.size() > (MaxBase64Chars / 4) * 3) continue;
            finalImages.append(LineImage{QString::fromLatin1(bytes.toBase64()), lineImage.width(), lineImage.height(), 3});
        }
        if (!finalImages.isEmpty()) {
            finalImageReady = true;
            extraOcrLines.append(finalImages);
            spdlog::info(
                "[CameraCapture] OCR final lines captured seq={} lines={}",
                seq,
                finalImages.size()
            );
        } else {
            spdlog::info(
                "[CameraCapture] OCR final skipped seq={} {}x{}",
                seq,
                finalImage.width(),
                finalImage.height()
            );
        }
        // 手势结束时 all_result 偶尔已被清空；用 OCR_capture 返回时暂存的原始末行图懒编码补上。
        if (!finalImageReady) {
            QImage     pendingImage;
            QByteArray pendingHash;
            int        pendingPass = 3;
            bool       hasPending  = false;
            {
                QMutexLocker locker(&mLinesMutex);
                hasPending   = mHasPendingLastLine;
                pendingImage = mPendingLastLine;
                pendingHash  = mPendingLastLineHash;
                pendingPass  = mPendingLastLinePass;
            }
            bool usePending = false;
            if (hasPending && !pendingImage.isNull()) {
                QMutexLocker locker(&mLinesMutex);
                if (!mLineImageHashes.contains(pendingHash)) {
                    mLineImageHashes.insert(pendingHash);
                    usePending = true;
                }
            }
            if (usePending) {
                QByteArray bytes;
                QBuffer    buffer(&bytes);
                buffer.open(QIODevice::WriteOnly);
                if (pendingImage.save(&buffer, "JPEG", 90) && bytes.size() <= (MaxBase64Chars / 4) * 3) {
                    finalImageReady = true;
                    extraOcrLines.append(
                        LineImage{
                            QString::fromLatin1(bytes.toBase64()),
                            pendingImage.width(),
                            pendingImage.height(),
                            pendingPass > 0 ? pendingPass : 3,
                        }
                    );
                    spdlog::info(
                        "[CameraCapture] OCR final line from pending seq={} {}x{}",
                        seq,
                        pendingImage.width(),
                        pendingImage.height()
                    );
                }
            }
        }
    }
    // 去重只在一次手势内有效。扫描相同的文本两次时，下一手势的第一张图会与上一手势
    // 相同；跨手势保留哈希会误删新扫描的图片，AI 按钮随之消失。
    {
        QMutexLocker locker(&mLinesMutex);
        mLineImageHashes.clear();
        mHasPendingLastLine = false;
        mPendingLastLine = QImage{};
        mPendingLastLinePass = 0;
        mPendingLastLineHash.clear();
    }
    // 上一轮扫描已经结束，all_result 里仍留着它的最后几行。下一次 OCR_capture 进入时
    // 抓到的就是这些旧行；只跳过这一次的进入抓图，避免旧文本混入新结果。
    mSkipNextEntryCapture.store(true, std::memory_order_relaxed);
    const bool ocrEndEnabled = ocrEnabled && !lineImagesReady && !finalImageReady;
    if (!mCaptureEnabled && !ocrEndEnabled) {
        ScanResult skipped;
        skipped.suppressOutput = true;
        skipped.extraOcrLines  = std::move(extraOcrLines);
        postScanResult(seq, skipped);
        return;
    }
    QElapsedTimer captureTimer;
    captureTimer.start();

    std::string origPath;
    if (!callYdstitchSaveImg(origPath)) {
        postScanResult(seq, {}, "扫描图片保存失败，请重新扫描", pass, std::move(extraOcrLines));
        return;
    }

    // Snapshot the vendor's file instead of decoding it here. The vendor reuses that path
    // for the next scan, so the bytes have to be taken now, but a plain read costs a
    // fraction of the decode + q85 re-encode that used to block the next frame.
    QByteArray raw;
    {
        QFile file(QString::fromStdString(origPath));
        if (!file.open(QIODevice::ReadOnly)) {
            spdlog::warn("[CameraCapture] onScanComplete: failed to open {}", origPath);
            postScanResult(seq, {}, "扫描图片读取失败，请重新扫描", pass, std::move(extraOcrLines));
            return;
        }
        raw = file.readAll();
    }
    if (raw.isEmpty()) {
        spdlog::warn("[CameraCapture] onScanComplete: failed to read image");
        postScanResult(seq, {}, "扫描图片读取失败，请重新扫描", pass, std::move(extraOcrLines));
        return;
    }

    // Only the dimensions are needed here: the pixel cap and the crop geometry must both be
    // decided on this thread (the vendor's crop_result globals belong to *this* frame), and
    // neither needs the pixels.
    QSize frameSize;
    {
        QBuffer header(&raw);
        header.open(QIODevice::ReadOnly);
        QImageReader reader(&header);
        if (reader.canRead()) {
            frameSize = reader.size();
        }
    }
    if (frameSize.isEmpty()) {
        // Header probe could not report a size (exotic container). Decode once to obtain the
        // dimensions the old code read, so the checks below keep identical outcomes.
        QImage probe;
        if (!probe.loadFromData(raw) || probe.isNull()) {
            spdlog::warn("[CameraCapture] onScanComplete: failed to load image");
            postScanResult(seq, {}, "扫描图片读取失败，请重新扫描", pass, std::move(extraOcrLines));
            return;
        }
        frameSize = probe.size();
    }
    if (frameSize.isEmpty() || qint64(frameSize.width()) * frameSize.height() > MaxImagePixels) {
        spdlog::warn("[CameraCapture] onScanComplete: image resolution is too high");
        postScanResult(seq, {}, "扫描图片分辨率过高", pass, std::move(extraOcrLines));
        return;
    }

    static const auto* cropResultSym = static_cast<const char*>(dlsym(RTLD_DEFAULT, "crop_result"));
    static const auto* middleLineSym = static_cast<const char*>(dlsym(RTLD_DEFAULT, "result_middle_line"));
    const int          cropMode      = mDefaultCropMode.load();
    QRect              cropRect;
    QRect              ocrCropRect;
    if (cropMode != 0) {
        // Native save_img stacks crop_result above result_middle_line, not all_result.
        // Only read cv::Mat's stable initial int fields; never cross its C++ ABI.
        int upperHeight = 0, upperWidth = 0, lowerHeight = 0, lowerWidth = 0;
        if (cropResultSym && middleLineSym) {
            std::memcpy(&upperHeight, cropResultSym + 8, sizeof(int));
            std::memcpy(&upperWidth, cropResultSym + 12, sizeof(int));
            std::memcpy(&lowerHeight, middleLineSym + 8, sizeof(int));
            std::memcpy(&lowerWidth, middleLineSym + 12, sizeof(int));
        }
        if (upperHeight <= 0 || lowerHeight <= 0 || upperWidth <= 0 || lowerWidth <= 0
            || qint64(upperHeight) + lowerHeight != frameSize.height()
            || std::max(upperWidth, lowerWidth) != frameSize.width()) {
            spdlog::warn(
                "[CameraCapture] scan {} 裁剪区域与整图尺寸不一致（{}x{} vs {}x{}），改为使用整图",
                seq,
                upperWidth,
                upperHeight,
                frameSize.width(),
                frameSize.height()
            );
            cropRect = QRect();
        } else {
            cropRect =
                cropMode == 1 ? QRect(0, 0, upperWidth, upperHeight) : QRect(0, upperHeight, lowerWidth, lowerHeight);
            ocrCropRect = QRect(0, 0, upperWidth, upperHeight);
        }
    }
    if (ocrEndEnabled && ocrCropRect.isNull()) {
        int upperHeight = 0, upperWidth = 0, lowerHeight = 0, lowerWidth = 0;
        if (cropResultSym && middleLineSym) {
            std::memcpy(&upperHeight, cropResultSym + 8, sizeof(int));
            std::memcpy(&upperWidth, cropResultSym + 12, sizeof(int));
            std::memcpy(&lowerHeight, middleLineSym + 8, sizeof(int));
            std::memcpy(&lowerWidth, middleLineSym + 12, sizeof(int));
        }
        if (upperHeight > 0 && lowerHeight > 0 && upperWidth > 0 && lowerWidth > 0
            && qint64(upperHeight) + lowerHeight == frameSize.height()
            && std::max(upperWidth, lowerWidth) == frameSize.width()) {
            ocrCropRect = QRect(0, 0, upperWidth, upperHeight);
        }
    }

    dispatchScanFrame(seq, raw, cropRect, ocrCropRect, pass, ocrEndEnabled, std::move(extraOcrLines));
    // Per-scan timing on the capture thread: this used to include the JPEG decode and the
    // q85 re-encode (the expensive part, now on the worker).
    spdlog::info(
        "[CameraCapture] scan {} accepted in {} ms ({} KB raw)",
        seq,
        captureTimer.elapsed(),
        raw.size() / 1024
    );
}

void CameraCapture::onOcrCaptureLine(int pass, bool pendingOnly) {
    if (!mScanOcrCaptureEnabled.load(std::memory_order_relaxed)) return;
    if (pass == 0) return;

    // all_result 保留约最近两行的完整渲染图。整张上传时云端会反复识别相同的行；这里
    // 按墨迹投影把每张 all_result 切成单行图，每行只上传一次。
    QImage selected = readYdstitchAllResult();
    if (selected.isNull()) {
        // 极少数 all_result 尚未生成的时机，退回保存图，再按同样的方法切行。
        std::string origPath;
        if (!callYdstitchSaveImg(origPath)) return;
        QFile file(QString::fromStdString(origPath));
        if (!file.open(QIODevice::ReadOnly)) return;
        const QByteArray raw = file.readAll();
        if (raw.isEmpty()) return;
        if (!selected.loadFromData(raw) || selected.isNull()) return;
    }
    if (selected.width() <= 0 || selected.height() <= 0) return;
    if (qint64(selected.width()) * selected.height() > MaxImagePixels) return;
    const QList<QImage> detectedLines = extractYdstitchLineImages(selected);
    if (detectedLines.isEmpty()) {
        spdlog::info(
            "[CameraCapture] OCR line skipped seq={} pass={} {}x{} (no complete line band)",
            mScanSeq.load(std::memory_order_relaxed),
            pass,
            selected.width(),
            selected.height()
        );
        return;
    }

    // 此时 all_result 里可能有先前已抓过的行；只取最后一条完整行，保证每行只上传一次。
    QList<QImage> lastLines;
    if (!detectedLines.isEmpty()) lastLines.append(detectedLines.last());
    for (const auto& lineImage : lastLines) {
        if (!allResultHasText(lineImage)) continue;
        const QByteArray hash = lineImageHash(lineImage);
        if (pendingOnly) {
            // 退出抓图只暂存原始灰度图，正常不编码不上传；若手势结束时 all_result 已被清空，再懒编码补最后一行。
            QMutexLocker locker(&mLinesMutex);
            mPendingLastLine     = lineImage;
            mPendingLastLinePass = pass;
            mPendingLastLineHash = hash;
            mHasPendingLastLine  = true;
            continue;
        }
        // 先查去重哈希再做 JPEG+Base64 编码，避免重复行浪费 CPU。
        {
            QMutexLocker locker(&mLinesMutex);
            if (mLineImageHashes.contains(hash)) continue;
        }
        QByteArray bytes;
        QBuffer    buffer(&bytes);
        buffer.open(QIODevice::WriteOnly);
        if (!lineImage.save(&buffer, "JPEG", 90) || bytes.size() > (MaxBase64Chars / 4) * 3) continue;

        LineImage line;
        line.data   = QString::fromLatin1(bytes.toBase64());
        line.width  = lineImage.width();
        line.height = lineImage.height();
        line.pass   = pass;
        {
            QMutexLocker locker(&mLinesMutex);
            if (mLineImageHashes.contains(hash)) continue;
            mLineImageHashes.insert(hash);
            mLineImages.append(line);
        }
        spdlog::info(
            "[CameraCapture] OCR line captured seq={} pass={} {}x{}",
            mScanSeq.load(std::memory_order_relaxed),
            pass,
            line.width,
            line.height
        );
    }
}

bool CameraCapture::consumeEntrySkip() {
    return mSkipNextEntryCapture.exchange(false, std::memory_order_relaxed);
}

void CameraCapture::dispatchScanFrame(
    quint64          seq,
    QByteArray       rawData,
    const QRect&     cropRect,
    const QRect&     ocrCropRect,
    int              pass,
    bool             ocrEnabled,
    QList<LineImage> extraOcrLines
) {
    const qint64 frameBytes = rawData.size();
    // Bounded memory: when the worker is backed up (rapid scanning) decode this frame on
    // the calling thread instead of queueing one more undecoded frame. The result is the
    // same; emitScanResult() keeps the emission order intact either way.
    if (mPendingScanBytes.load(std::memory_order_relaxed) + frameBytes > MaxPendingScanBytes) {
        spdlog::warn("[CameraCapture] onScanComplete: scan worker is busy, decoding inline");
        processScanFrame(seq, rawData, cropRect, ocrCropRect, pass, ocrEnabled, std::move(extraOcrLines));
        return;
    }

    mPendingScanBytes.fetch_add(frameBytes, std::memory_order_relaxed);
    mScanPool.start(makeImageTask([this,
                                   seq,
                                   rawData       = std::move(rawData),
                                   cropRect,
                                   ocrCropRect,
                                   pass,
                                   ocrEnabled,
                                   extraOcrLines = std::move(extraOcrLines),
                                   frameBytes]() mutable {
        QElapsedTimer decodeTimer;
        decodeTimer.start();
        processScanFrame(seq, rawData, cropRect, ocrCropRect, pass, ocrEnabled, std::move(extraOcrLines));
        mPendingScanBytes.fetch_sub(frameBytes, std::memory_order_relaxed);
        spdlog::info("[CameraCapture] scan {} decoded/encoded in {} ms", seq, decodeTimer.elapsed());
    }));
}

void CameraCapture::processScanFrame(
    quint64          seq,
    const QByteArray& rawData,
    const QRect&     cropRect,
    const QRect&     ocrCropRect,
    int              pass,
    bool             ocrEnabled,
    QList<LineImage> extraOcrLines
) {
    QImage img;
    if (!img.loadFromData(rawData) || img.isNull()) {
        postScanResult(seq, {}, "扫描图片读取失败，请重新扫描", pass, std::move(extraOcrLines));
        return;
    }
    if (qint64(img.width()) * img.height() > MaxImagePixels) {
        postScanResult(seq, {}, "扫描图片分辨率过高", pass, std::move(extraOcrLines));
        return;
    }

    ScanResult result;
    result.pass          = pass;
    result.ocrEnabled    = ocrEnabled;
    result.extraOcrLines = std::move(extraOcrLines);
    auto encode = [&img](const QRect& rect, int quality, QString& output, QString& error, QSize* size = nullptr) {
        QImage selected = img;
        if (!rect.isNull()) {
            const int x = std::max(0, std::min(img.width() - 1, rect.x()));
            const int y = std::max(0, std::min(img.height() - 1, rect.y()));
            const int w = std::max(1, std::min(img.width() - x, rect.width()));
            const int h = std::max(1, std::min(img.height() - y, rect.height()));
            selected = img.copy(x, y, w, h);
        }
        QByteArray bytes;
        QBuffer buffer(&bytes);
        buffer.open(QIODevice::WriteOnly);
        if (!selected.save(&buffer, "JPEG", quality) || bytes.size() > (MaxBase64Chars / 4) * 3) {
            error = QStringLiteral("扫描图片编码失败或图片过大");
            return;
        }
        output = QString::fromLatin1(bytes.toBase64());
        if (size) *size = selected.size();
    };
    encode(cropRect, 85, result.data, result.error);
    if (ocrEnabled) {
        QSize ocrSize;
        encode(ocrCropRect, 90, result.ocrData, result.ocrError, &ocrSize);
        result.ocrWidth = ocrSize.width();
        result.ocrHeight = ocrSize.height();
    }
    postScanResult(seq, result);
}

void CameraCapture::postScanResult(
    quint64          seq,
    const QString&   data,
    const QString&   error,
    int              pass,
    QList<LineImage> extraOcrLines
) {
    ScanResult result;
    result.data          = data;
    result.error         = error;
    result.ocrError      = error;
    result.pass          = pass;
    result.ocrEnabled    = mScanOcrCaptureEnabled.load(std::memory_order_relaxed);
    result.extraOcrLines = std::move(extraOcrLines);
    postScanResult(seq, result);
}

void CameraCapture::postScanResult(quint64 seq, const ScanResult& result) {
    // QString is implicitly shared, so this hand-off does not copy the payload.
    QMetaObject::invokeMethod(
        this,
        [this, seq, result]() { emitScanResult(seq, result); },
        Qt::QueuedConnection
    );
}

void CameraCapture::emitScanResult(quint64 seq, const ScanResult& result) {
    mPendingScanResults.insert(seq, result);
    // Emit strictly in scan order: a frame processed inline must not overtake frames that
    // are still decoding on the worker (the old code emitted inside the capture hook).
    while (true) {
        auto it = mPendingScanResults.find(mNextScanEmit);
        if (it == mPendingScanResults.end()) {
            break;
        }
        const quint64 orderedSeq = mNextScanEmit;
        const auto    ordered    = it.value();
        mPendingScanResults.erase(it);
        ++mNextScanEmit;
        for (const auto& line : ordered.extraOcrLines) {
            emit scanOcrImageCaptured(orderedSeq, line.data, line.width, line.height, line.pass);
        }
        if (ordered.suppressOutput) continue;
        if (!ordered.error.isEmpty()) {
            spdlog::warn("[CameraCapture] onScanComplete: {}", ordered.error.toStdString());
            if (mCaptureEnabled.load(std::memory_order_relaxed)) emit captureFailed(ordered.error);
        } else {
            // QML 在 onImageCaptured 槽里同步读 lastImageSeq()，用来判断这张图是不是"这一次扫描"的。
            // 只为「按需 AI 识别」开启抓图时，不向拍照/聊天页广播普通 imageCaptured。
            if (mCaptureEnabled.load(std::memory_order_relaxed)) {
                mLastImageSeq = seq;
                emit imageCaptured(ordered.data);
            }
        }
        if (ordered.ocrEnabled) {
            if (!ordered.ocrError.isEmpty()) {
                emit scanOcrCaptureFailed(seq, ordered.ocrError, ordered.pass);
            } else {
                emit scanOcrImageCaptured(
                    seq, ordered.ocrData, ordered.ocrWidth, ordered.ocrHeight, ordered.pass
                );
            }
        }
    }
}

QString CameraCapture::cropImage(const QString& base64Data, int x, int y, int w, int h) {
    auto result = cropImageImpl(base64Data, x, y, w, h);
    if (!result.error.isEmpty()) {
        spdlog::warn("[CameraCapture] cropImage: {}", result.error.toStdString());
    }
    return result.data;
}

QString CameraCapture::stitchImages(const QStringList& imageList, const QString& direction) {
    auto result = stitchImagesImpl(imageList, direction);
    if (!result.error.isEmpty()) {
        spdlog::warn("[CameraCapture] stitchImages: {}", result.error.toStdString());
    }
    return result.data;
}

void CameraCapture::cropImageAsync(quint64 requestId, const QString& base64Data, int x, int y, int w, int h) {
    QThreadPool::globalInstance()->start(makeImageTask([this, requestId, base64Data, x, y, w, h]() {
        auto result = cropImageImpl(base64Data, x, y, w, h);
        QMetaObject::invokeMethod(
            this,
            [this, requestId, result = std::move(result)]() {
                emit cropImageCompleted(requestId, result.data, result.error);
            },
            Qt::QueuedConnection
        );
    }));
}

void CameraCapture::stitchImagesAsync(quint64 requestId, const QStringList& imageList, const QString& direction) {
    QThreadPool::globalInstance()->start(makeImageTask([this, requestId, imageList, direction]() {
        auto result = stitchImagesImpl(imageList, direction);
        QMetaObject::invokeMethod(
            this,
            [this, requestId, result = std::move(result)]() {
                emit stitchImagesCompleted(requestId, result.data, result.error);
            },
            Qt::QueuedConnection
        );
    }));
}

} // namespace mod::capture

// ── Hooks ──────────────────────────────────────────────────────────

// 当前处于 lines_OCR 还是 paragraphs_OCR，供 OCR_capture 逐行抓图时透传。
static thread_local int g_ocrCapturePass = 0;

// paragraphs_OCR 内部会多次调用 OCR_capture（一次一行）；进入时抓上一行完整图，
// 返回时只暂存当前行作为后备，手势结束时由 onScanComplete 统一发出。
PEN_HOOK(void, _ZN8YCapture11OCR_captureEv, uint64 self) {
    // 只在这里抓：进入 OCR_capture 时，all_result 里是上一行已经完全识别好的图；
    // 返回时 all_result 可能只是当前行扫到一半的增量图，会和下一次进入抓的完整图重复。
    // 最后一行由 onScanComplete 的最终 all_result 抓。上一轮扫描结束时标记跳过下一次
    // 进入抓图，避免把上一轮最后一行带进新结果；当前行由后续进入或最终图补上。
    auto& capture = mod::capture::CameraCapture::getInstance();
    const bool skipEntry = capture.consumeEntrySkip();
    if (!skipEntry) {
        capture.onOcrCaptureLine(g_ocrCapturePass);
    } else {
        spdlog::info("[CameraCapture] OCR entry capture skipped: previous scan content");
    }
    origin(self);
    // 返回时的 all_result 往往是当前行的增量图，只暂存为末行后备，正常不上传。
    capture.onOcrCaptureLine(g_ocrCapturePass, true);
}

PEN_HOOK(uint64, _ZN8YCapture9lines_OCREii, uint64 self, uint32 a2, uint32 a3) {
    g_ocrCapturePass = 1;
    uint64 ret = origin(self, a2, a3);
    g_ocrCapturePass = 0;
    mod::capture::CameraCapture::getInstance().onScanComplete(1);
    return ret;
}

PEN_HOOK(uint64, _ZN8YCapture14paragraphs_OCREii, uint64 self, uint32 a2, uint32 a3) {
    g_ocrCapturePass = 2;
    uint64 ret = origin(self, a2, a3);
    g_ocrCapturePass = 0;
    mod::capture::CameraCapture::getInstance().onScanComplete(2);
    return ret;
}
