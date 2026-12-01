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

#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QJsonDocument>
#include <QLocalSocket>
#include <QProcess>
#include <QQmlContext>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrl>
#include <cmath>

namespace mod::filemanager {

namespace {

// 内嵌 FFmpeg 播放器（QML 插件）部署目录，存在时由它接管视频播放，
// 不再拉起独立的 mpv（进程内播放能跟随左右手旋转、支持画面内控件与字幕）。
const char* EmbeddedPlayerDirectory = "/userdata/PenMods/qml/FFmpegPlayer";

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
        if (!mEnded && mStarted) PlaybackProgress::getInstance().save(mMedia, mPosition, mDuration);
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
    connect(&Event::getInstance(), &Event::beforeUiInitialization, [this](QQuickView& view, QQmlContext* context) {
        context->setContextProperty("externalPlayer", this);
    });
} // namespace mod::filemanager

bool ExternalPlayer::hasEmbeddedPlayer() const {
    const QDir moduleDirectory(EmbeddedPlayerDirectory);
    return QFileInfo(moduleDirectory.filePath("libffmpegplayerplugin.so")).isFile()
        && QFileInfo(moduleDirectory.filePath("qmldir")).isFile();
}

void ExternalPlayer::open(const QString& fileName, bool resume) {
    emit mediaAboutToChange();
    mOpeningFilePath = FileManager::getInstance().getCurrentPath().absoluteFilePath(fileName);
    mProgressMedia   = PlaybackProgress::MediaFile::identify(mOpeningFilePath);
    auto& progress   = PlaybackProgress::getInstance();
    mResumePosition  = resume ? progress.position(mProgressMedia) : 0;
    if (!resume) progress.forget(mProgressMedia);
    emit mediaChanged();
    if (!hasEmbeddedPlayer()) fallbackToMpv();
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
