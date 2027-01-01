// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include "mod/Config.h"

#include <QByteArray>
#include <QHash>
#include <QImage>
#include <QList>
#include <QMutex>
#include <QPair>
#include <QRect>
#include <QSet>
#include <QSize>
#include <QString>
#include <QStringList>
#include <QThreadPool>
#include <atomic>

namespace mod::capture {

class CameraCapture : public QObject, public Singleton<CameraCapture> {
    Q_OBJECT

    Q_PROPERTY(bool captureEnabled READ isCaptureEnabled WRITE setCaptureEnabled NOTIFY captureEnabledChanged)
    Q_PROPERTY(
        QString defaultStitchDirection READ defaultStitchDirection WRITE setDefaultStitchDirection NOTIFY
            defaultsChanged
    )
    Q_PROPERTY(QString defaultCropMode READ defaultCropMode WRITE setDefaultCropMode NOTIFY defaultsChanged)

public:
    [[nodiscard]] bool isCaptureEnabled() const;

    void setCaptureEnabled(bool val);

    /// 扫描 OCR 服务自己的落图开关：与 QML 页面拥有的 captureEnabled 相互独立，
    /// 任何一方需要落图都会解码/裁剪/编码并发出 imageCaptured，避免切换 AI 拍照页时
    /// 把 OCR 需要的图一起关掉。
    void setScanOcrCaptureEnabled(bool val);
    [[nodiscard]] bool isScanOcrCaptureEnabled() const;

    [[nodiscard]] QString defaultStitchDirection() const;
    [[nodiscard]] QString defaultCropMode() const;
    void                  setDefaultStitchDirection(const QString& direction);
    void                  setDefaultCropMode(const QString& mode);

    // pass: 1=lines_OCR, 2=paragraphs_OCR；仅用于 OCR 分组诊断，不改变原生调用。
    void onScanComplete(int pass = 0);
    // 新一轮扫描即将开始：跳过下一次 OCR_capture 进入时的抓图。此时 all_result 里仍是
    // 上一轮最后几行，不是本次扫描内容；返回时的图只作为当前手势的末行后备。
    bool consumeEntrySkip();
    // OCR_capture 抓取厂商 all_result 中的完整行；pendingOnly 只暂存当前行，作为末行后备。
    void onOcrCaptureLine(int pass, bool pendingOnly = false);

    Q_INVOKABLE QString cropImage(const QString& base64Data, int x, int y, int w, int h);

    Q_INVOKABLE QString stitchImages(const QStringList& imageList, const QString& direction);

    Q_INVOKABLE void cropImageAsync(quint64 requestId, const QString& base64Data, int x, int y, int w, int h);

    Q_INVOKABLE void stitchImagesAsync(quint64 requestId, const QStringList& imageList, const QString& direction);

    /// 最近一次 `imageCaptured` 携带的扫描序号（每次 onScanComplete 自增一次）。
    /// QML 在 onImageCaptured 里同步读取它就能把落图和"这一次扫描"对上，从而丢弃上一次
    /// 扫描排队到现在的残留图（异步落图 + 连续扫描时，先到的图不一定是本次扫描的）。
    [[nodiscard]] Q_INVOKABLE quint64 lastImageSeq() const { return mLastImageSeq; }
    /// 已分配的扫描序号（下一次扫描会使用它）；用于在会话收尾后过滤上一扫描的迟到图。
    [[nodiscard]] quint64 issuedScanSeq() const { return mScanSeq.load(std::memory_order_relaxed); }

signals:

    void captureEnabledChanged();

    void defaultsChanged();

    void captureFailed(const QString& errorMessage);
    void scanStarted(quint64 nextImageSeq);

    void imageCaptured(const QString& base64Data);

    // DS OCR 独立消费 all_result 裁出的单行图，不受 AI 拍照页 defaultCropMode 影响。
    void scanOcrImageCaptured(quint64 seq, const QString& base64Data, int width, int height, int pass);
    void scanOcrCaptureFailed(quint64 seq, const QString& errorMessage, int pass);

    void cropImageCompleted(quint64 requestId, const QString& base64Data, const QString& errorMessage);

    void stitchImagesCompleted(quint64 requestId, const QString& base64Data, const QString& errorMessage);

private:
    friend Singleton<CameraCapture>;
    explicit CameraCapture();

    // Scan frames are validated (cheap, header only) on the capture thread and then
    // decoded/cropped/re-encoded on mScanPool. Every result walks through
    // emitScanResult() so imageCaptured/captureFailed stay in scan order even if a
    // frame had to be processed inline.
    struct LineImage {
        QString data;
        int     width{0};
        int     height{0};
        int     pass{0};
    };

    struct ScanResult {
        QString          data;
        QString          error;
        QString          ocrData;
        QString          ocrError;
        int              ocrWidth{0};
        int              ocrHeight{0};
        int              pass{0};
        bool             ocrEnabled{false};
        // 只为推进输出序号而补的空结果：捕获开关在扫描结束时恰好关闭，
        // 不向任一接收方发图/错误。
        bool             suppressOutput{false};
        QList<LineImage> extraOcrLines;
    };

    ~CameraCapture() override;

    void dispatchScanFrame(
        quint64          seq,
        QByteArray       rawData,
        const QRect&     cropRect,
        const QRect&     ocrCropRect,
        int              pass,
        bool             ocrEnabled,
        QList<LineImage> extraOcrLines = {}
    );
    void processScanFrame(
        quint64          seq,
        const QByteArray& rawData,
        const QRect&     cropRect,
        const QRect&     ocrCropRect,
        int              pass,
        bool             ocrEnabled,
        QList<LineImage> extraOcrLines = {}
    );
    void postScanResult(
        quint64          seq,
        const QString&   data,
        const QString&   error,
        int              pass          = 0,
        QList<LineImage> extraOcrLines = {}
    );
    void postScanResult(quint64 seq, const ScanResult& result);
    void emitScanResult(quint64 seq, const ScanResult& result);

    std::string      mClassName = "capture";
    json             mCfg;
    std::atomic_bool mCaptureEnabled{false};
    std::atomic_bool mScanOcrCaptureEnabled{false};
    std::atomic_int  mDefaultCropMode{1};

    // One worker only: QThreadPool runs queued tasks in submission order, so frames
    // complete in capture order and at most one decoded frame is alive at a time.
    QThreadPool          mScanPool;
    std::atomic<qint64>  mPendingScanBytes{0};
    std::atomic<quint64> mScanSeq{0};
    // UI-thread only: results waiting for their predecessor so emission order == scan order.
    quint64                                 mNextScanEmit = 0;
    QHash<quint64, ScanResult>              mPendingScanResults;
    // UI-thread only: 最近一次 imageCaptured 的序号（见 lastImageSeq()）。
    // 捕获线程：本次手势中每行识别完成时抓到的图，onScanComplete 时统一发出并清空。
    QList<LineImage> mLineImages;
    QSet<QByteArray> mLineImageHashes;
    // OCR_capture 返回时的图只作为末行后备；保留原始灰度 QImage，仅在兜底命中时延迟编码 JPEG+Base64。
    QImage     mPendingLastLine;
    int        mPendingLastLinePass{0};
    QByteArray mPendingLastLineHash;
    bool      mHasPendingLastLine{false};
    QMutex mLinesMutex;
    std::atomic_bool mSkipNextEntryCapture{false};
    quint64 mLastImageSeq = 0;
};

} // namespace mod::capture
