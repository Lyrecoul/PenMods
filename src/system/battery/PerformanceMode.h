// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include <QObject>
#include <QProcess>
#include <QTimer>

namespace mod {

// Only send transitions and a slow heartbeat. The child owns both frequency
// floors and releases them even if the UI hangs or exits without unwinding.
class PerformanceMode : public QObject {
    Q_OBJECT

public:
    PerformanceMode();
    ~PerformanceMode() override;

    bool    supported() const { return mSupported; }
    bool    enabled() const { return mEnabled; }
    QString notice() const { return mNotice; }

    void setEnabled(bool enabled);
    void screenChanged(bool on);
    void interaction();
    void scanStarted();
    void scanStopped();

signals:
    void noticeChanged();
    void failed();

private:
    void start();
    void sendMode();
    void setNotice(const QString& notice);
    void onFailure();

    QProcess mWorker;
    QTimer   mHeartbeat;
    QTimer   mTouch;
    QTimer   mScan;
    QString  mNotice;
    bool     mSupported = false;
    bool     mEnabled   = false;
    bool     mScreenOn  = true;
    bool     mStopping  = false;
};

} // namespace mod
