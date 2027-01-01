// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "system/input/ScreenGrabber.h"
#include "system/input/ScreenManager.h"

#include "common/Event.h"

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QImageWriter>
#include <QQmlContext>
#include <QScopeGuard>
#include <QThread>

namespace mod {

namespace {

constexpr const char* kReq = "/tmp/penmods_shot";
constexpr const char* kLog = "/tmp/penmods_shot.log";

} // namespace

ScreenGrabber::ScreenGrabber() : Logger("ScreenGrabber") {

    connect(&Event::getInstance(), &Event::beforeUiInitialization, [this](QQuickView& view, QQmlContext* context) {
        mView = &view;
        context->setContextProperty("screenGrabber", this);
        info("宿主窗口已就绪 {}x{}", view.width(), view.height());
    });

    connect(&Event::getInstance(), &Event::uiCompleted, this, [this]() {
        if (!mTimer) return;
        if (ScreenManager::getInstance().isScreenOn()) mTimer->start();
        info("轮询已就绪 {}ms", mTimer->interval());
    });
    connect(&Event::getInstance(), &Event::beforeUiInitialization, this, [this](QQuickView&, QQmlContext*) {
        connect(
            &ScreenManager::getInstance(),
            &ScreenManager::screenStatusChanged,
            this,
            [this](bool on) {
                if (!mTimer) return;
                if (on) {
                    if (!mTimer->isActive()) mTimer->start();
                } else {
                    mTimer->stop();
                }
            },
            Qt::UniqueConnection
        );
    });

    // 1 秒一次，代价只是两次 stat()。不用 QFileSystemWatcher 是因为设备上
    // inotify 对 /tmp（tmpfs）不一定可靠，而这个轮询足够省。
    mTimer = new QTimer(this);
    mTimer->setInterval(1000);
    connect(mTimer, &QTimer::timeout, this, &ScreenGrabber::tick);
}

void ScreenGrabber::tick() {
    // 心跳放在最前面：**无论后面哪个条件不满足，这条都能证明 Timer 真的在跑**。
    // 排查时先看心跳有没有，能立刻把「Timer 没跑」和「跑了但条件不满足」分开。
    if (++mTick % 30 == 0) debug("心跳 tick={} view={}", mTick, mView ? "yes" : "no");

    if (mBusy || !mView) return;
    if (!QFile::exists(kReq)) return;

    // 先删哨兵再抓：grabWindow + save 是同步的，删早了怕丢请求，删晚了同一帧会触发两次
    // —— 先删，失败最多丢一次请求，可接受。
    QFile::remove(QString::fromUtf8(kReq));
    info("命中哨兵，抓一帧");
    grabNow();
}

void ScreenGrabber::setLastError(const QString& error) {
    if (mLastError == error) return;
    mLastError = error;
    emit lastErrorChanged();
}

void ScreenGrabber::setBusy(bool busy) {
    if (mBusy == busy) return;
    mBusy = busy;
    emit busyChanged();
}

QString ScreenGrabber::captureFrame(const QString& targetPath, bool logToSentinelFile, QString& errorOut) {
    setBusy(true);
    // maybe_unused：guard 的作用在**析构时**执行（每个 return 分支都会释放 mBusy），
    // 变量本身读不到，编译器会报 unused-variable。
    [[maybe_unused]] auto guard = qScopeGuard([this] { setBusy(false); });

    auto logLine = [logToSentinelFile](const QString& s) {
        if (!logToSentinelFile) return;
        QFile f(QString::fromUtf8(kLog));
        if (f.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text)) f.write((s + '\n').toUtf8());
    };

    if (!mView) {
        errorOut = QStringLiteral("no-view");
        logLine(QStringLiteral("err no-view"));
        return QString();
    }

    // grabWindow 必须在 GUI 线程。正常情况下 QTimer 就在 GUI 线程，这里显式校验一次
    // —— 万一将来从别的线程调进来，静默失败会很难查。
    if (QThread::currentThread() != mView->thread()) {
        errorOut = QStringLiteral("wrong-thread");
        logLine(QStringLiteral("err wrong-thread %1 vs %2")
                    .arg(quintptr(QThread::currentThread()), 0, 16)
                    .arg(quintptr(mView->thread()), 0, 16));
        return QString();
    }

    QImage img = mView->grabWindow();
    if (img.isNull()) {
        errorOut = QStringLiteral("grab-null");
        logLine(QStringLiteral("err grab-null"));
        return QString();
    }

    // 设备上没有 PNG 编码器的话会写出 0 字节文件，症状和「抓图失败」一模一样，极易误判，
    // 所以先确认再保存。
    if (!QImageWriter::supportedImageFormats().contains(QByteArrayLiteral("png"))) {
        errorOut = QStringLiteral("no-png-enc");
        logLine(QStringLiteral("err no-png-enc fmt=%1")
                    .arg(QString::fromLatin1(QImageWriter::supportedImageFormats().join(','))));
        return QString();
    }

    const QFileInfo fi(targetPath);
    if (!fi.dir().exists() && !fi.dir().mkpath(QStringLiteral("."))) {
        errorOut = QStringLiteral("mkdir-fail");
        logLine(QStringLiteral("err save-fail %1").arg(targetPath));
        return QString();
    }

    if (!img.save(targetPath, "PNG")) {
        errorOut = QStringLiteral("save-fail");
        logLine(QStringLiteral("err save-fail %1").arg(targetPath));
        return QString();
    }

    // exposed 只记录下来、不当门槛：本机实测抓图成功时 isExposed() 仍为 false
    // （Qt 在这个平台收不到 exposure 事件），拿它判断「能不能截」会永远截不到。
    logLine(QStringLiteral("ok %1 %2x%3 exposed=%4")
                .arg(targetPath)
                .arg(img.width())
                .arg(img.height())
                .arg(mView->isExposed() ? 1 : 0));
    errorOut.clear();
    info("已抓取 {}", targetPath.toStdString());
    return targetPath;
}

QString ScreenGrabber::grabNow() {
    QString       error;
    const QString path = QStringLiteral("/tmp/penmods_shot-%1.png").arg(mSeq++);
    const QString out  = captureFrame(path, true, error);
    setLastError(error);
    if (out.isEmpty()) return error;
    return out;
}

QString ScreenGrabber::grab(const QString& outputPath) {
    QString       error;
    const QString path = outputPath.trimmed().isEmpty()
                             ? QStringLiteral("/tmp/penmods_grab-%1.png").arg(mGrabSeq++)
                             : outputPath.trimmed();
    const QString out = captureFrame(path, false, error);
    setLastError(error);
    if (out.isEmpty()) {
        warn("grab failed ({}): {}", path.toStdString(), error.toStdString());
        emit grabFailed(error);
        return QString();
    }
    emit grabbed(out);
    return out;
}

void ScreenGrabber::grabAsync(const QString& outputPath) {
    QTimer::singleShot(0, this, [this, outputPath]() { grab(outputPath); });
}

} // namespace mod
