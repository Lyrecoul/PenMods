// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include "common/service/Logger.h"
#include "mod/Config.h"

#include <QList>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTimer>

class QQmlContext;

namespace mod {

class DeepSeekOcr;

/// 按需 DeepSeek OCR：在单词页按钮点击后，把本次扫描的逐行图并发上传到云端并合并文本。
/// 不参与扫描识别、不改变本地查词/历史/页面流程；键盘页、AI 助手等其它扫描路径完全不受影响。
class DeepSeekOcrService : public QObject, public Singleton<DeepSeekOcrService>, private Logger {
    Q_OBJECT

    Q_PROPERTY(bool enabled READ enabled WRITE setEnabled NOTIFY settingsChanged)
    Q_PROPERTY(bool busy READ busy NOTIFY stateChanged)
    // 供 QML 绑定在扫描/抓图变化时重新求值 canRetry()。
    Q_PROPERTY(int stateVersion READ stateVersion NOTIFY stateChanged)

public:
    [[nodiscard]] bool enabled() const { return mEnabled; }
    void               setEnabled(bool value);
    [[nodiscard]] bool busy() const { return mBusy; }
    [[nodiscard]] int  stateVersion() const { return mStateVersion; }

    /// 当前单词页查询是否正好来自最近一次非拦截扫描，并且该查询的所有行图都齐全。
    Q_INVOKABLE bool canRetry(const QString& query) const;
    /// 用本次扫描的逐行图发起 DeepSeek OCR；结果通过 retrySucceeded 返回。
    Q_INVOKABLE void retry(const QString& query);
    /// 离开单词页时清掉本轮扫描上下文，避免手动搜索同词时误显示按钮。
    Q_INVOKABLE void clearScanContext();

signals:
    void settingsChanged();
    void stateChanged();
    void retrySucceeded(QString query, QString text, int scanType);
    void retryFailed(QString query, QString reason);

private:
    friend Singleton<DeepSeekOcrService>;
    explicit DeepSeekOcrService();

    struct ScanImage {
        quint64 seq{0};
        QString data;
        int     width{0};
        int     height{0};
        int     pass{0};
    };

    struct Gesture {
        QList<ScanImage> images;
        QString          raw;
        QString          merged;
        int              scanType{-1};
        bool             blocked{false};
        bool             finished{false};
        quint64          baselineSeq{0};
        quint64          endSeq{0};
        bool             hasEnd{false};
        qint64           startedMs{0};
        qint64           finishedMs{0};
    };

    void    _load();
    void    _onScanGestureStarted();
    void    _onImageCaptured(quint64 seq, const QString& data, int width, int height, int pass);
    void    _onCaptureFailed(quint64 seq, const QString& error, int pass);
    void    _onScanFinishedEx(const QString& raw, const QString& merged, int scanType, bool blocked);
    void    _startUploads();
    void    _uploadImage(int slot, int index);
    void    _finishSuccess(int slot, const QString& text);
    void    _onPartFailed(int slot, const QString& reason);
    void    _finishCloud();
    void    _finishFailure(const QString& reason);
    void    _cancelCurrent();
    void    _resetUploadState();
    void    _bumpState();
    QString _mergeCloudParts() const;

    int              _groupForSeq(quint64 seq) const;
    int              _imageTargetForSeq(quint64 seq) const;
    const ScanImage* _bestImage(const Gesture& gesture) const;
    QList<int>       _gesturesForQuery(const QString& query) const;
    QList<int>       _textSessionGestures() const;
    QList<int>       _latestSessionGestures() const;
    QList<int>       _recentSessionGestures() const;
    QList<int>       _retryTargets(const QString& query) const;
    static QString   _normalize(const QString& value);

    // 云端单张约 2.4~3 秒；8 路并发可让常见 2~8 行扫描基本在一轮内完成。
    static constexpr int kUploadSlots = 8;
    QList<DeepSeekOcr*>  mClients;
    QList<QTimer*>       mRetryTimers;
    QList<int>           mSlotImageIndex;
    QList<int>           mSlotAttempts;
    int                  mNextUploadIndex{0};
    int                  mCompletedImages{0};
    QList<Gesture>       mGestures;
    bool                 mEnabled{false};
    bool                 mBusy{false};
    int                  mStateVersion{0};
    // 每次扫描会话的全部单行图片；按扫描顺序分批并发上传，结果仍按图片顺序合并。
    QStringList mRetryImages;
    // 按图片顺序保存各张云端结果；并行完成顺序不同，合并仍按扫描顺序。
    QStringList mCloudParts;
    QString     mRetryLocalText;
    // 本扫描会话已经完成过一次 AI 重识别；返回该文本页时不再显示按钮，直到下一次扫描。
    bool    mAiApplied{false};
    QString mRetryQuery;
    int     mRetryScanType{1};
};

} // namespace mod
