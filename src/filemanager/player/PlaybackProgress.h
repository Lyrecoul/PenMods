// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include "common/service/Singleton.h"

#include <QElapsedTimer>
#include <QJsonObject>
#include <QObject>

namespace mod::filemanager {

class PlaybackProgress : public QObject, public Singleton<PlaybackProgress> {
    Q_OBJECT
    Q_PROPERTY(bool enabled READ enabled WRITE setEnabled NOTIFY enabledChanged)

public:
    struct MediaFile {
        QString path;
        qint64  size{0};
        qint64  modifiedAt{0};

        static MediaFile identify(const QString& path);
        bool             matches(const QJsonObject& record) const;
        bool             operator==(const MediaFile& other) const;
    };

    static constexpr int SaveIntervalMs = 90000;

    bool   enabled() const { return mEnabled; }
    void   setEnabled(bool enabled);
    qint64 position(const MediaFile& media);
    void   save(const MediaFile& media, qint64 position, qint64 duration);
    void   forget(const MediaFile& media);
    void   removePath(const QString& path, bool directory);
    void   flushNow();

signals:
    void enabledChanged();

private:
    friend Singleton<PlaybackProgress>;
    PlaybackProgress();
    ~PlaybackProgress() override;

    void load();
    void flush();

    bool          mEnabled;
    bool          mLoaded{false};
    bool          mDirty{false};
    QElapsedTimer mLastFlush;
    QJsonObject   mRecords;
};

} // namespace mod::filemanager
