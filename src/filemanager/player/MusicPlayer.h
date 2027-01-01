// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include "LyricTimeline.h"
#include "PlaybackProgress.h"
#include "base/YEnum.h"

#include "common/service/Logger.h"

#include <QDir>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QPointer>
#include <QTimer>
#include <QVariantList>
#include <functional>
#include <optional>

namespace mod::filemanager {

using PlayFile = std::shared_ptr<QFileInfo>;
using PlayList = std::vector<PlayFile>;

class MusicPlayer : public QObject, public Singleton<MusicPlayer>, private Logger {
    Q_OBJECT

    Q_PROPERTY(bool pauseOnScan READ getPauseOnScan WRITE setPauseOnScan NOTIFY pauseOnScanChanged);
    Q_PROPERTY(
        bool hideFloatingWindow READ getHideFloatingWindow WRITE setHideFloatingWindow NOTIFY hideFloatingWindowChanged
    );
    // 下拉面板上次停留的视图: true = 音乐控制, false = 快捷设置
    Q_PROPERTY(
        bool quickPanelMusicView READ getQuickPanelMusicView WRITE setQuickPanelMusicView NOTIFY
            quickPanelMusicViewChanged
    );
    Q_PROPERTY(bool shutdownTimerEnabled READ shutdownTimerEnabled NOTIFY shutdownTimerChanged);
    Q_PROPERTY(int shutdownTimerMinutes READ shutdownTimerMinutes NOTIFY shutdownTimerChanged);
    Q_PROPERTY(
        bool shutdownAfterPlaylist READ shutdownAfterPlaylist WRITE setShutdownAfterPlaylist NOTIFY shutdownTimerChanged
    );

    Q_PROPERTY(bool lyricBusy READ lyricBusy NOTIFY onlineLyricsChanged);
    Q_PROPERTY(QString lyricStatus READ lyricStatus NOTIFY onlineLyricsChanged);
    Q_PROPERTY(QString lyricPreview READ lyricPreview NOTIFY onlineLyricsChanged);
    Q_PROPERTY(QVariantList lyricCandidates READ lyricCandidates NOTIFY onlineLyricsChanged);

    Q_PROPERTY(QVariantList lyricRows READ lyricRows NOTIFY lyricsChanged);
    Q_PROPERTY(bool hasTimeline READ hasTimeline NOTIFY lyricsChanged);
    Q_PROPERTY(bool hasLyricTranslation READ hasLyricTranslation NOTIFY lyricsChanged);

public:
    QVariantList        lyricRows() const;
    bool                hasTimeline() const { return !mLyrics.isEmpty(); }
    bool                hasLyricTranslation() const;
    void                        loadLyrics(const QString& path);
    void                        setLyrics(QVector<LyricLine> lines);
    const QVector<LyricLine>&   lyrics() const { return mLyrics; }
    void                        clearLyrics();
    Q_INVOKABLE int     lyricIndex(qint64 position) const { return lyricLineAt(mLyrics, position); }
    Q_INVOKABLE QString lyricText(int index, qint64 position, const QString& played, const QString& pending) const;
    bool                lyricBusy() const { return mLyricReply; }
    QString             lyricStatus() const { return mLyricStatus; }
    QVariantList        lyricCandidates() const { return mLyricCandidates; }
    Q_INVOKABLE bool    canFetchLyrics() const;
    Q_INVOKABLE QString lyricSearchKeyword() const;
    Q_INVOKABLE void    searchOnlineLyrics(const QString& keyword);
    QString             lyricPreview() const { return mLyricPreview; }
    Q_INVOKABLE void    commitOnlineLyrics();
    Q_INVOKABLE void    saveOnlineLyrics(int index);
    Q_INVOKABLE void    cancelOnlineLyrics();

    /// 播放列表中的第 idx 首。
    /// @param showPlayerUi 是否把宿主播放页（YGlobal::showAudioPlayer）调到前台：只有用户显式
    ///        选曲才为 true；曲末自动切曲/单曲循环必须为 false，否则每首放完都会弹回播放页。
    /// @param selectedPosition 文件列表中的续播选择，单位为毫秒；0 清除记录，空值用于播放列表切歌。
    void             play(size_t idx, bool showPlayerUi = true, std::optional<qint64> selectedPosition = std::nullopt);
    bool             isPlayingFile(const QString& path) const;
    Q_INVOKABLE void saveProgress();

    /// 宿主按下播放键后调用：宿主会先查 localFile 是否存在，临时软链接丢了就只发
    /// fileNotExist + onResetPlayer（之后按多少次都没反应），这里补上链接或整首重放。
    void recoverIfPlayFailed();

    /// 需求 5：键盘语言识别（厂商 ASR / DeepSeek 接管）在开始录音前会 `forceStop` 掉
    /// 与音乐共用的解码器 —— 播放状态和 sound 进程会被一起清理，识别结束后没有任何恢复
    /// 路径（用户看到的就是"播放状态无法恢复"）。识别开始前调用本函数记录现场
    /// （曲目、进度、播放/暂停态），不释放临时软链接、不停止进程；识别结束后用
    /// restoreAfterVoiceInterrupt() 按现场恢复。可重入/幂等（已有现场时保留最早那份）。
    Q_INVOKABLE void rememberVoiceInterrupt();

    /// 录音结束后留出音频会话收尾时间，再恢复播放。
    Q_INVOKABLE void scheduleVoiceRestore(int delayMs);

    /// 识别没有真正开始（回落失败、被取消）时丢弃现场，避免兜底定时器过一会儿误恢复。
    void forgetVoiceInterrupt();

    void clickNext(bool showPlayerUi = true);

    void clickPrev(bool showPlayerUi = true);

    void clickRand(bool showPlayerUi = true);

    void onSoundEnd();

    PlayList& getPlayListRef() { return mPlayList; };

    static AudioSequence getCurrentAudioSequence();

    static bool mIsTakeOver;

    [[nodiscard]] bool isPausedByScan() const { return mPausedByScan; }
    int64_t            normalizePositionDuringScan(int64_t requestedPosition);
    void               onPlaybackResumedAfterScan();
    Q_INVOKABLE bool   isScanPauseActive() const { return mPausedByScan; }
    Q_INVOKABLE bool   shouldPreserveMusicOnScanResultClose();
    Q_INVOKABLE void   finishScanPause();
    /// Only the verified native scan-start suspend may use this predicate; never explicit pause/TTS.
    bool shouldPreventNativeScanSuspend(void* soundCenter) const;

    [[nodiscard]] bool getPauseOnScan() const;
    void               setPauseOnScan(bool enabled);

    [[nodiscard]] bool getHideFloatingWindow() const;
    void               setHideFloatingWindow(bool hidden);

    [[nodiscard]] bool getQuickPanelMusicView() const;
    void               setQuickPanelMusicView(bool showMusicControls);

    /// 供 QML 调用：将当前音频定位到指定的毫秒位置
    Q_INVOKABLE void seekToPosition(qint64 position);

    /// 供 QML 调用：终止当前音乐并释放播放器状态
    Q_INVOKABLE void stop();

    /// 供 QML 调用：释放当前 MUSIC 引用（播放停止/关闭播放器时）
    Q_INVOKABLE void releaseAudio();

    /// 页面导航隐藏播放器时，保留由扫描暂停的播放会话
    Q_INVOKABLE void releaseAudioAfterHide();
    Q_INVOKABLE void setShutdownTimerMinutes(int minutes);
    Q_INVOKABLE void cancelShutdownTimer();
    bool             shutdownTimerEnabled() const { return mShutdownTimer.isActive() || mShutdownPending; }
    int              shutdownTimerMinutes() const { return mShutdownTimerMinutes; }
    bool             shutdownAfterPlaylist() const { return mShutdownAfterPlaylist; }
    void             setShutdownAfterPlaylist(bool enabled);

signals:
    void lyricsChanged();
    void onlineLyricsChanged();
    void pauseOnScanChanged();
    void hideFloatingWindowChanged();
    void quickPanelMusicViewChanged();
    void shutdownTimerChanged();
    void stopRequested();

private:
    friend Singleton<MusicPlayer>;
    explicit MusicPlayer();

    QVector<LyricLine>      mLyrics;
    QNetworkAccessManager*  mLyricNetwork{nullptr}; // Created only after QCoreApplication exists.
    QPointer<QNetworkReply> mLyricReply;
    QString                 mLyricStatus;
    QVariantList            mLyricCandidates;
    QString                 mLyricPreview;
    QString                 mLyricDownload;
    QString                 mLyricTarget;
    void                    lyricRequest(const QUrl& url, std::function<void(const QByteArray&)> done);

    PlayList mPlayList;

    struct {
        PlayFile mFile;
        size_t   mIndex{0};
        bool     mIsEnd{true};

        void setPlaying(size_t idx, const PlayFile& file) {
            mIsEnd = false;
            mIndex = idx;
            mFile  = file;
        }

    } mCurrentPlaying;

    /// 为非 mp3 文件准备 `.mp3` 后缀的临时软链接（宿主按后缀选解码路径）。
    /// @return 交给宿主的 localFile，若原文件已是 .mp3 或建链失败则返回原路径
    QString prepareTempAudioLink(const PlayFile& file);

    /// 软链接不见了（被清掉、同名覆盖……）时重新建回去；成功返回 true。
    bool repairTempAudioLink();

    /// 建链（已存在且指向同一目标时直接复用，不做 unlink/relink）。
    bool _createTempAudioLink(const QString& linkPath, const QString& target);

    /// 启动时清掉上个进程留下的链接：新进程不可能有引用它们的会话。
    void _purgeStaleAudioLinks();

    void _play(const PlayFile& file, bool showPlayerUi, qint64 resumePosition = 0);
    void restoreProgress();

    PlaybackProgress::MediaFile mProgressMedia;
    QString                     mProgressHostFile;
    QTimer                      mProgressTimer;
    QTimer                      mResumeTimer;
    qint64                      mResumePosition{0};
    int                         mResumeAttempts{0};

    // 当前媒体用到的临时软链接，以及它指向的原文件
    QString mTempAudioLink;
    QString mTempAudioTarget;
    bool    mPauseOnScan{false};
    bool    mHideFloatingWindow{false};
    bool    mQuickPanelMusicView{false};
    QTimer  mShutdownTimer;
    int     mShutdownTimerMinutes{0};
    bool    mShutdownPending{false};
    bool    mShutdownAfterPlaylist{false};
    bool    mPausedByScan{false};
    bool    mPlaybackResumedDuringScan{false};
    bool    mScanResultClosed{false};
    int64_t mScanPausePosition{0};

    /// Bounded page-navigation window only; decoder continuity is enforced at the native scan call site.
    bool   mScanInProgress{false};
    QTimer mScanGuardTimer;

    /// 语音识别打断播放的现场。`valid` 为 false 时 restore 是空操作；`takeOver` 表示这次
    /// 播放是本模块接管起的（只有这种才能整首重放），`hostFile` 是宿主当时的 localFile。
    struct VoiceInterrupt {
        bool     valid{false};
        bool     wasPlaying{false};
        bool     takeOver{false};
        PlayFile file;
        QString  hostFile;
        qint64   position{0};
    } mVoiceInterrupt;
    /// 兜底：识别流程异常结束（超时、页面被销毁、不经过 stopVoiceInput）时仍然恢复播放。
    QTimer mVoiceInterruptGuardTimer;
    QTimer mVoiceRestoreTimer;
    void   restoreAfterVoiceInterrupt();
    void   _recoverInterruptedPlayback(const VoiceInterrupt& snapshot);
    /// 把宿主从"被杀掉的解码器"恢复到播放态；成功返回 true。
    bool _resumeHostPlayback(const QString& hostFile, qint64 position);

    void onOcrStarted();
    void onOcrStopped();
    /// 宿主播放器此刻是否在播（扫描窗口结束时据此决定要不要补一次释放）。
    bool isHostPlaying() const;
    void restoreScanPausePosition();
};
} // namespace mod::filemanager
