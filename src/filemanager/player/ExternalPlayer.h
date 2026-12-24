// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include "PlaybackProgress.h"

namespace mod::filemanager {

class ExternalPlayer : public QObject, public Singleton<ExternalPlayer> {
    Q_OBJECT

    Q_PROPERTY(QString path READ getOpeningPath NOTIFY mediaChanged);
    Q_PROPERTY(QString title READ getTitle NOTIFY mediaChanged);
    Q_PROPERTY(QString subtitlePath READ getSubtitlePath NOTIFY mediaChanged);
    Q_PROPERTY(QString currentDirectory READ getCurrentDirectory NOTIFY mediaChanged);
    Q_PROPERTY(int directoryVideoCount READ getDirectoryVideoCount NOTIFY directoryInfoChanged);
    Q_PROPERTY(qint64 resumePosition READ resumePosition NOTIFY mediaChanged)

    /// 内嵌播放器（QML 插件）是否已部署。QML 页面据此决定加载哪套界面：
    /// 没有插件时退回"拉起 mpv + 占位页"的老行为。
    Q_PROPERTY(bool hasEmbeddedPlayer READ hasEmbeddedPlayer CONSTANT)
    Q_PROPERTY(QString playMode READ playMode WRITE setPlayMode NOTIFY playModeChanged)

public:
    Q_INVOKABLE void open(const QString& fileName, bool resume = false);
    Q_INVOKABLE bool fallbackToMpv();
    Q_INVOKABLE void saveProgress(qint64 position, qint64 duration);
    Q_INVOKABLE void finishProgress();
    Q_INVOKABLE void refreshDirectoryInfo();
    Q_INVOKABLE bool advanceForEndOfMedia();

    QString getOpeningPath();

    /// 供播放页显示的标题（不含扩展名的文件名）
    QString getTitle();

    /// 同目录同名的 .ass/.lrc 字幕（file:// URL），没有则返回空串
    QString getSubtitlePath();

    /// 当前播放视频所在的目录路径
    [[nodiscard]] QString getCurrentDirectory() const;
    [[nodiscard]] int     getDirectoryVideoCount() const { return mDirectoryVideoCount; }

    [[nodiscard]] bool    hasEmbeddedPlayer() const;
    [[nodiscard]] QString playMode() const { return mPlayMode; }
    void                  setPlayMode(const QString& mode);
    qint64                resumePosition() const { return mResumePosition; }

signals:

    void mediaAboutToChange();
    void mediaChanged();
    void directoryInfoChanged();
    void openOverlayRequested();
    void playModeChanged();

private:
    friend Singleton<ExternalPlayer>;
    explicit ExternalPlayer();

    void updateDirectoryVideoCount(int count);

    QString                     mOpeningFilePath;
    PlaybackProgress::MediaFile mProgressMedia;
    qint64                      mResumePosition{0};
    QString                     mPlayMode{QStringLiteral("once")};
    int                         mDirectoryVideoCount{0};
};

} // namespace mod::filemanager
