// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "filemanager/player/ExternalPlayer.h"

#include "base/YPointer.h"

#include "filemanager/FileManager.h"

#include "common/Event.h"
#include "common/Utils.h"
#include "mod/Config.h"

#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QJsonDocument>
#include <QLocalSocket>
#include <QProcess>
#include <QQmlContext>
#include <QRandomGenerator>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrl>
#include <algorithm>
#include <cmath>

namespace mod::filemanager {

namespace {

// 内嵌 FFmpeg 播放器（QML 插件）部署目录，存在时由它接管视频播放，
// 不再拉起独立的 mpv（进程内播放能跟随左右手旋转、支持画面内控件与字幕）。
const char* EmbeddedPlayerDirectory = "/userdata/PenMods/qml/FFmpegPlayer";

// 与 FileManager.cpp 保持一致的自然排序标志位
constexpr int kNaturalSortFlag = 0x10000;

QString normalizePlayMode(const QString& mode) {
    if (mode == QLatin1String("order") || mode == QLatin1String("random") || mode == QLatin1String("loop")) {
        return mode;
    }
    return QStringLiteral("once");
}

bool isVideoFileInfo(const QFileInfo& info) {
    if (!info.isFile()) return false;
    const QString ext = info.suffix().toLower();
    return ext == QLatin1String("avi") || ext == QLatin1String("mp4") || ext == QLatin1String("mov")
        || ext == QLatin1String("flv") || ext == QLatin1String("mkv") || ext == QLatin1String("webm");
}

QStringList listDirectoryVideos(const QString& currentFilePath) {
    if (currentFilePath.isEmpty()) return {};
    const QFileInfo currentInfo(currentFilePath);
    const QDir      dir = currentInfo.absoluteDir();
    if (!dir.exists()) return {};

    auto&      fm           = FileManager::getInstance();
    const bool rootMode     = fm.getRootMode();
    const bool showHidden   = fm.getShowHiddenFiles();
    const int  order        = fm.getOrder();
    const bool useNatural   = (order & kNaturalSortFlag) != 0;
    const bool isReversed   = fm.getOrderReversed() || (order & QDir::Reversed);

    // Cache directory listing by (dirPath, mtime, flags) so next/prev avoids repeated scans & sorts.
    struct DirCache {
        QString     dirPath;
        qint64      mtimeMs    = -1;
        bool        rootMode   = false;
        bool        showHidden = false;
        int         order      = 0;
        bool        isReversed = false;
        QStringList paths;
    };
    static DirCache cache;
    const QString   dirPath = dir.absolutePath();
    const qint64    dirMtime = QFileInfo(dirPath).lastModified().toMSecsSinceEpoch();
    if (cache.dirPath == dirPath && cache.mtimeMs == dirMtime && cache.rootMode == rootMode
        && cache.showHidden == showHidden && cache.order == order && cache.isReversed == isReversed
        && (!currentInfo.fileName().startsWith('.') || cache.paths.contains(currentInfo.absoluteFilePath()))) {
        return cache.paths;
    }

    QDir::Filters flags = QDir::Files | QDir::NoDotAndDotDot;
    if (rootMode) flags |= QDir::System | QDir::Hidden;
    if (showHidden || currentInfo.fileName().startsWith('.')) flags |= QDir::Hidden;

    QDir::SortFlags sortFlags = QDir::NoSort;
    if (!useNatural) {
        sortFlags = static_cast<QDir::SortFlags>(order | QDir::IgnoreCase);
        if (isReversed) sortFlags |= QDir::Reversed;
    }

    QFileInfoList entries = dir.entryInfoList(flags, sortFlags);
    QFileInfoList videos;
    videos.reserve(entries.size());
    const QString currentAbs = currentInfo.absoluteFilePath();
    for (const auto& entry : entries) {
        if (!isVideoFileInfo(entry)) continue;
        if (!rootMode && !showHidden && entry.fileName().startsWith('.') && entry.absoluteFilePath() != currentAbs) {
            continue;
        }
        videos.append(entry);
    }

    if (useNatural && videos.size() > 1) {
        const bool sortByTime = (order & QDir::Time) != 0;
        const bool sortBySize = (order & QDir::Size) != 0;
        std::sort(
            videos.begin(),
            videos.end(),
            [isReversed, sortByTime, sortBySize](const QFileInfo& a, const QFileInfo& b) {
                if (a.isSymLink() && !b.isSymLink()) return false;
                if (!a.isSymLink() && b.isSymLink()) return true;

                auto compareLogic = [&](const QFileInfo& fa, const QFileInfo& fb) -> bool {
                    const QString nameA = fa.fileName();
                    const QString nameB = fb.fileName();
                    if (!nameA.isEmpty() && !nameB.isEmpty()) {
                        const QChar cA = nameA.front();
                        const QChar cB = nameB.front();
                        if (!cA.isDigit() && !cB.isDigit() && cA.toLower() != cB.toLower()) {
                            return cA.toLower() < cB.toLower();
                        }
                    }
                    if (nameA == nameB) {
                        if (sortByTime) return fa.lastModified() < fb.lastModified();
                        if (sortBySize) return fa.size() < fb.size();
                        return fa.absoluteFilePath() < fb.absoluteFilePath();
                    }
                    return FileManager::naturalCompare(nameA, nameB);
                };

                return isReversed ? compareLogic(b, a) : compareLogic(a, b);
            }
        );
    }

    QStringList paths;
    paths.reserve(videos.size());
    for (const auto& video : videos) {
        paths.append(video.absoluteFilePath());
    }
    cache = {dirPath, dirMtime, rootMode, showHidden, order, isReversed, paths};
    return paths;
}

// 左右手模式只在主程序的 QML 层做 180° 旋转, mpv 作为独立进程拿不到这个信息.
bool isLeftHandMode() {
    auto* settingManager = YPointer<YSettingManager>::getInstance();
    if (!settingManager) {
        return false;
    }
    auto getter = reinterpret_cast<bool (*)(void*)>(PEN_SYM("_ZNK15YSettingManager15isRightHandModeEv"));
    if (!getter) {
        return false;
    }
    return !getter(settingManager);
}

// mpv runs outside the app. A private IPC socket lets it share the same records and EOF handling
// as the embedded player, while leaving the existing detached playback lifecycle in place.
class MpvProgress : public QObject {
public:
    explicit MpvProgress(PlaybackProgress::MediaFile media)
    : mMedia(std::move(media)),
      mSocketDirectory(QDir::temp().filePath("penmods-mpv-XXXXXX")) {
        connect(&mTimer, &QTimer::timeout, this, [this]() {
            if (mSocket.state() == QLocalSocket::ConnectedState) save();
            else if (mStartup.hasExpired(10000)) deleteLater();
            else if (mSocket.state() == QLocalSocket::UnconnectedState) mSocket.connectToServer(socketPath());
        });
        connect(&mSocket, &QLocalSocket::connected, this, [this]() {
            mTimer.start(PlaybackProgress::SaveIntervalMs);
            mSocket.write(
                R"({"command":["observe_property",1,"time-pos"]})"
                "\n"
                R"({"command":["observe_property",2,"duration"]})"
                "\n"
                R"({"command":["observe_property",3,"pause"]})"
                "\n"
            );
        });
        connect(&mSocket, &QLocalSocket::readyRead, this, &MpvProgress::readEvents);
        connect(&mSocket, &QLocalSocket::disconnected, this, &MpvProgress::finish);
    }

    ~MpvProgress() override { mSocket.disconnect(this); }

    QString socketPath() const { return mSocketDirectory.isValid() ? mSocketDirectory.filePath("ipc") : QString(); }

    void start() {
        mStartup.start();
        mTimer.start(200);
        mSocket.connectToServer(socketPath());
    }

    void finish() {
        mTimer.stop();
        readEvents();
        save();
        mEnded = true;
        deleteLater();
    }

private:
    static qint64 milliseconds(const QJsonValue& value) {
        const double seconds = value.toDouble(-1);
        return seconds >= 0 && seconds < 1e12 ? std::llround(seconds * 1000) : -1;
    }

    void save() {
        if (!mEnded && mStarted) {
            PlaybackProgress::getInstance().save(mMedia, mPosition, mDuration);
            PlaybackProgress::getInstance().flushNow();
        }
    }

    void readEvents() {
        while (!mEnded && mSocket.canReadLine()) {
            const auto msg   = QJsonDocument::fromJson(mSocket.readLine()).object();
            const auto event = msg.value("event").toString();
            if (event == "property-change") {
                const auto name = msg.value("name").toString();
                const auto data = msg.value("data");
                if (name == "time-pos" && data.isDouble()) {
                    mPosition = milliseconds(data);
                    mStarted  = mStarted || mPosition > 0;
                } else if (name == "duration" && data.isDouble()) mDuration = milliseconds(data);
                else if (name == "pause" && data.toBool()) save();
            } else if (event == "end-file") {
                if (msg.value("reason").toString() == "eof") PlaybackProgress::getInstance().forget(mMedia);
                else save();
                mEnded = true;
            }
        }
    }

    PlaybackProgress::MediaFile mMedia;
    QTemporaryDir               mSocketDirectory;
    QElapsedTimer               mStartup;
    QLocalSocket                mSocket;
    QTimer                      mTimer;
    qint64                      mPosition{-1};
    qint64                      mDuration{-1};
    bool                        mStarted{false};
    bool                        mEnded{false};
};

} // namespace

ExternalPlayer::ExternalPlayer() {
    const auto cfg = Config::getInstance().read("fm");
    if (cfg.is_object() && cfg.contains("video_play_mode") && cfg["video_play_mode"].is_string()) {
        mPlayMode = normalizePlayMode(QString::fromStdString(cfg["video_play_mode"].get<std::string>()));
    }
    connect(&Event::getInstance(), &Event::beforeUiInitialization, [this](QQuickView& view, QQmlContext* context) {
        context->setContextProperty("externalPlayer", this);
    });
} // namespace mod::filemanager

bool ExternalPlayer::hasEmbeddedPlayer() const {
    const QDir moduleDirectory(EmbeddedPlayerDirectory);
    return QFileInfo(moduleDirectory.filePath("libffmpegplayerplugin.so")).isFile()
        && QFileInfo(moduleDirectory.filePath("qmldir")).isFile();
}

void ExternalPlayer::setPlayMode(const QString& mode) {
    const QString normalized = normalizePlayMode(mode);
    if (mPlayMode == normalized) return;
    mPlayMode              = normalized;
    auto cfg               = Config::getInstance().read("fm");
    cfg["video_play_mode"] = mPlayMode.toStdString();
    Config::getInstance().write("fm", std::move(cfg));
    emit playModeChanged();
}

void ExternalPlayer::updateDirectoryVideoCount(int count) {
    if (mDirectoryVideoCount == count) return;
    mDirectoryVideoCount = count;
    emit directoryInfoChanged();
}

void ExternalPlayer::refreshDirectoryInfo() {
    updateDirectoryVideoCount(listDirectoryVideos(mOpeningFilePath).size());
}

void ExternalPlayer::open(const QString& fileName, bool resume) {
    emit mediaAboutToChange();
    mOpeningFilePath = FileManager::getInstance().getCurrentPath().absoluteFilePath(fileName);
    mProgressMedia   = PlaybackProgress::MediaFile::identify(mOpeningFilePath);
    auto& progress   = PlaybackProgress::getInstance();
    mResumePosition  = resume ? progress.position(mProgressMedia) : 0;
    if (!resume) progress.forget(mProgressMedia);
    updateDirectoryVideoCount(listDirectoryVideos(mOpeningFilePath).size());
    emit mediaChanged();
    if (!hasEmbeddedPlayer()) fallbackToMpv();
    emit openOverlayRequested();
}

bool ExternalPlayer::advanceForEndOfMedia() {
    if (mOpeningFilePath.isEmpty() || mPlayMode == QLatin1String("once")) return false;

    if (mPlayMode == QLatin1String("loop")) {
        if (!QFileInfo::exists(mOpeningFilePath)) return false;
        mResumePosition = 0;
        PlaybackProgress::getInstance().forget(mProgressMedia);
        return true;
    }

    const QStringList videos = listDirectoryVideos(mOpeningFilePath);
    updateDirectoryVideoCount(videos.size());
    if (videos.isEmpty()) return false;

    const QFileInfo currentInfo(mOpeningFilePath);
    const QString   currentAbs   = currentInfo.absoluteFilePath();
    const QString   currentCanon = currentInfo.canonicalFilePath();
    int             currentIndex = videos.indexOf(currentAbs);
    if (currentIndex < 0 && !currentCanon.isEmpty()) {
        for (int i = 0; i < videos.size(); ++i) {
            if (QFileInfo(videos.at(i)).canonicalFilePath() == currentCanon) {
                currentIndex = i;
                break;
            }
        }
    }

    int nextIndex = 0;
    if (mPlayMode == QLatin1String("order")) {
        nextIndex = currentIndex >= 0 ? (currentIndex + 1) % videos.size() : 0;
    } else if (mPlayMode == QLatin1String("random")) {
        if (videos.size() == 1) {
            nextIndex = 0;
        } else if (currentIndex >= 0) {
            int pick = QRandomGenerator::global()->bounded(videos.size() - 1);
            if (pick >= currentIndex) ++pick;
            nextIndex = pick;
        } else {
            nextIndex = QRandomGenerator::global()->bounded(videos.size());
        }
    } else {
        return false;
    }

    const QString nextPath = videos.at(nextIndex);
    PlaybackProgress::getInstance().forget(mProgressMedia);
    mResumePosition = 0;

    if (nextPath == currentAbs) {
        return true;
    }

    mOpeningFilePath = nextPath;
    mProgressMedia   = PlaybackProgress::MediaFile::identify(mOpeningFilePath);
    emit mediaChanged();
    return true;
}

bool ExternalPlayer::fallbackToMpv() {
    if (mOpeningFilePath.isEmpty()) return false;
    QStringList args;
    if (isLeftHandMode()) args << "--video-rotate=180";
    std::unique_ptr<MpvProgress> observer;
    if (PlaybackProgress::getInstance().enabled() && !mProgressMedia.path.isEmpty()) {
        observer              = std::make_unique<MpvProgress>(mProgressMedia);
        const auto socketPath = observer->socketPath();
        if (!socketPath.isEmpty()) args << "--input-ipc-server=" + socketPath;
        else observer.reset();
        args << "--resume-playback=no" << "--save-position-on-quit=no";
        if (mResumePosition > 0) args << "--start=" + QString::number(mResumePosition / 1000.0, 'f', 3);
    }
    args << mOpeningFilePath;
    if (!QProcess::startDetached(QStringLiteral("/userdisk/VideoPlayer"), args)) return false;
    if (observer) {
        observer->setParent(this);
        connect(this, &ExternalPlayer::mediaAboutToChange, observer.get(), &MpvProgress::finish);
        observer.release()->start();
    }
    return true;
}

QString ExternalPlayer::getOpeningPath() {
    return mOpeningFilePath.isEmpty() ? QString() : QUrl::fromLocalFile(mOpeningFilePath).toString(QUrl::FullyEncoded);
}

QString ExternalPlayer::getTitle() { return QFileInfo(mOpeningFilePath).completeBaseName(); }

QString ExternalPlayer::getCurrentDirectory() const {
    if (mOpeningFilePath.isEmpty()) return {};
    return QFileInfo(mOpeningFilePath).absolutePath();
}

void ExternalPlayer::saveProgress(qint64 position, qint64 duration) {
    PlaybackProgress::getInstance().save(mProgressMedia, position, duration);
}

void ExternalPlayer::finishProgress() { PlaybackProgress::getInstance().forget(mProgressMedia); }

QString ExternalPlayer::getSubtitlePath() {
    if (mOpeningFilePath.isEmpty()) return {};
    const QFileInfo video(mOpeningFilePath);
    const QDir      dir = video.absoluteDir();
    // 外挂字幕：与视频同名的 .ass / .lrc（插件支持这两种），优先级 ass > lrc
    for (const char* suffix : {".ass", ".lrc"}) {
        const QString candidate = dir.absoluteFilePath(video.completeBaseName() + suffix);
        if (QFile::exists(candidate)) return QUrl::fromLocalFile(candidate).toString(QUrl::FullyEncoded);
    }
    return {};
}
} // namespace mod::filemanager
