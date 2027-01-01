// SPDX-License-Identifier: GPL-3.0-only

#include "filemanager/player/PlaybackProgress.h"

#include "common/Event.h"
#include "common/util/System.h"
#include "mod/Config.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QQmlContext>
#include <QSaveFile>

namespace mod::filemanager {

namespace {

constexpr qint64 MinimumPositionMs = 5000;

QString recordsPath() { return QDir(util::getStateDirectory()).filePath(QStringLiteral("playback-progress.json")); }

} // namespace

PlaybackProgress::MediaFile PlaybackProgress::MediaFile::identify(const QString& path) {
    if (path.isEmpty()) return {};
    const QFileInfo file(path);
    if (!file.isFile()) return {};
    return {QDir::cleanPath(file.absoluteFilePath()), file.size(), file.lastModified().toMSecsSinceEpoch()};
}

bool PlaybackProgress::MediaFile::matches(const QJsonObject& record) const {
    return !record.isEmpty() && record.value("size").toDouble(-1) == size
        && record.value("modifiedAt").toDouble() == modifiedAt;
}

bool PlaybackProgress::MediaFile::operator==(const MediaFile& other) const {
    return path == other.path && size == other.size && modifiedAt == other.modifiedAt;
}

PlaybackProgress::PlaybackProgress()
: mEnabled(Config::getInstance().read("fm").value("remember_playback_progress", false)) {
    connect(&Event::getInstance(), &Event::beforeUiInitialization, this, [this](QQuickView&, QQmlContext* context) {
        context->setContextProperty("playbackProgress", this);
        if (auto* app = QCoreApplication::instance()) {
            connect(app, &QCoreApplication::aboutToQuit, this, &PlaybackProgress::flushNow);
        }
    });
}

PlaybackProgress::~PlaybackProgress() { flushNow(); }

void PlaybackProgress::setEnabled(bool enabled) {
    if (mEnabled == enabled) return;
    mEnabled                             = enabled;
    auto config                          = Config::getInstance().read("fm");
    config["remember_playback_progress"] = enabled;
    Config::getInstance().write("fm", std::move(config));
    emit enabledChanged();
}

qint64 PlaybackProgress::position(const MediaFile& media) {
    if (!mEnabled || media.path.isEmpty()) return 0;
    load();
    const auto record = mRecords.value(media.path).toObject();
    if (record.isEmpty()) return 0;
    if (!media.matches(record)) {
        removePath(media.path, false);
        return 0;
    }
    const auto position = record.value("position").toVariant().toLongLong();
    return position >= MinimumPositionMs ? position : 0;
}

void PlaybackProgress::save(const MediaFile& media, qint64 position, qint64 duration) {
    if (!mEnabled || media.path.isEmpty() || position < 0 || position >= duration
        || !(media == MediaFile::identify(media.path))) {
        return;
    }
    if (position < MinimumPositionMs) {
        forget(media);
        return;
    }
    load();
    const QJsonObject record{
        {"size",       static_cast<double>(media.size)      },
        {"modifiedAt", static_cast<double>(media.modifiedAt)},
        {"position",   static_cast<double>(position)        }
    };
    if (mRecords.value(media.path) != record) {
        mRecords.insert(media.path, record);
        mDirty = true;
    }
    // Coalesce periodic saves to reduce eMMC flash wear; pause/stop/EOF/quit flush immediately.
    if (!mLastFlush.isValid() || mLastFlush.elapsed() >= SaveIntervalMs) {
        flush();
    }
}

void PlaybackProgress::forget(const MediaFile& media) {
    if (!mEnabled || media.path.isEmpty()) return;
    load();
    if (media.matches(mRecords.value(media.path).toObject())) removePath(media.path, false);
}

void PlaybackProgress::removePath(const QString& path, bool directory) {
    load();
    const auto prefix = path + '/';
    const auto paths  = directory ? mRecords.keys() : QStringList{path};
    for (const auto& key : paths) {
        if ((key == path || (directory && key.startsWith(prefix))) && !mRecords.take(key).isUndefined()) {
            mDirty = true;
        }
    }
    flush();
}

void PlaybackProgress::load() {
    if (mLoaded) return;
    mLoaded = true;
    QFile file(recordsPath());
    if (file.open(QIODevice::ReadOnly)) mRecords = QJsonDocument::fromJson(file.readAll()).object();
}

void PlaybackProgress::flushNow() { flush(); }

void PlaybackProgress::flush() {
    if (!mDirty) return;
    QSaveFile file(recordsPath());
    if (!file.open(QIODevice::WriteOnly)) return;
    const auto data = QJsonDocument(mRecords).toJson(QJsonDocument::Compact);
    if (file.write(data) == data.size() && file.commit()) {
        mDirty = false;
        mLastFlush.restart();
    }
}

} // namespace mod::filemanager
