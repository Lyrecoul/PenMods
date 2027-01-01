// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "system/input/ScreenManager.h"
#include "system/input/InputDaemon.h"
#include "system/sound/AudioDaemon.h"

#include "system/battery/BatteryInfo.h"

#include "base/YEnum.h"

#include "common/Event.h"
#include "tweaker/ReadingLoop.h"

#include <QCoreApplication>
#include <QDebug>
#include <QFile>
#include <QMouseEvent>
#include <QProcess>
#include <QQmlContext>
#include <QTimer>

namespace mod {

ScreenManager::ScreenManager() : Logger("ScreenManager") {

    mCfg = Config::getInstance().read(mClassName);

    mAutoSleepDuration    = mCfg["sleep_duration"];
    mAutoShutdownDuration  = mCfg.value("shutdown_duration", 0);
    mIntelSleep           = mCfg["intel_sleep"];
    mIntelSleepAudioLock  = mCfg["intel_sleep_audio_lock"];

    connect(&Event::getInstance(), &Event::beforeUiInitialization, [this](QQuickView& view, QQmlContext* context) {
        context->setContextProperty("screenManager", this);

        // Install the filter on the application object so it observes events sent
        // to every receiver, including windows/scenes created by plugins.
        if (!mEventFilterInstalled) {
            if (auto* app = QCoreApplication::instance()) {
                app->installEventFilter(this);
                mEventFilterInstalled = true;
                qInfo() << "screenManager: installed global input event filter";
            }
        }
    });

    connect(&Event::getInstance(), &Event::currentPageIndexChanged, this, [this](int) {
        resetInactivityTimer();
    });
    connect(&Event::getInstance(), &Event::ocrStarted, this, [this]() {
        resetInactivityTimer();
    });

    connect(&AudioDaemon::getInstance(), &AudioDaemon::stateChanged, this, &ScreenManager::onAudioDaemonStateChanged);
    connect(&ReadingLoop::getInstance(), &ReadingLoop::activeChanged, this, &ScreenManager::onAudioDaemonStateChanged);
    mInactivityTimer.setSingleShot(true);
    connect(&mInactivityTimer, &QTimer::timeout, this, &ScreenManager::onInactivityTimeout);
    if (mAutoShutdownDuration > 0) mInactivityTimer.start(mAutoShutdownDuration * 1000);
}

void ScreenManager::onPlayStateChanged(PlayState state) {
    mPlayState = state;
    rtSetAutoScreenOff(!(mPlayState == PlayState::PLAYING && mLrcShowing && mInPlayerPage));
}

void ScreenManager::onLrcShowChanged(bool show) {
    mLrcShowing = show;
    rtSetAutoScreenOff(!(mPlayState == PlayState::PLAYING && mLrcShowing && mInPlayerPage));
}

void ScreenManager::onInPlayerPageChanged(bool in) {
    mInPlayerPage = in;
    rtSetAutoScreenOff(!(mPlayState == PlayState::PLAYING && mLrcShowing && mInPlayerPage));
}

// Dynamic Actions
void ScreenManager::reportAction(const QString& action) {
    resetInactivityTimer();
    if (!getIntelSleep()) {
        return;
    }
    switch (H(action.toLocal8Bit().data())) {
    case H("wordbook_cardview_enter"):
        rtSetAutoScreenOff(false);
        break;
    case H("wordbook_cardview_quit"):
        rtSetAutoScreenOff(true);
        break;
    case H("musicplayer_lrc_show"):
        onLrcShowChanged(true);
        break;
    case H("musicplayer_lrc_hide"):
        onLrcShowChanged(false);
        break;
    }
}

QString ScreenManager::getAutoShutdownDurationStr() const {
    if (mAutoShutdownDuration == 0) return "关闭";
    return QString::number(mAutoShutdownDuration / 60) + "分钟";
}

void ScreenManager::setAutoShutdownDurationStr(const QString& str) {
    int duration = 0;
    if (str != "关闭") {
        duration = str.left(str.indexOf("分钟")).toInt() * 60;
    }
    if (duration == mAutoShutdownDuration) return;
    mAutoShutdownDuration = duration;
    mCfg["shutdown_duration"] = duration;
    WRITE_CFG;
    resetInactivityTimer();
    emit autoShutdownDurationChanged();
}

void ScreenManager::setSystemBase(YSystemBase* systemBase) {
    if (mSystemBase == nullptr && systemBase != nullptr) {
        mSystemBase = systemBase;
        qInfo() << "captured YSystemBase instance";
    }
}

bool ScreenManager::eventFilter(QObject* watched, QEvent* event) {
    switch (event->type()) {
    case QEvent::MouseButtonPress:
    case QEvent::MouseButtonRelease:
    case QEvent::MouseButtonDblClick:
    case QEvent::KeyPress:
    case QEvent::KeyRelease:
    case QEvent::Wheel:
    case QEvent::TouchBegin:
    case QEvent::TouchUpdate:
    case QEvent::TouchEnd:
    case QEvent::TabletPress:
    case QEvent::TabletMove:
    case QEvent::TabletRelease:
        emit userInteraction();
        mLastActivity.restart();
        if (mAutoShutdownDuration > 0 && !mInactivityTimer.isActive()) {
            mInactivityTimer.start(mAutoShutdownDuration * 1000);
        }
        break;
    case QEvent::MouseMove: {
        // Only treat dragging/scrolling as activity; a bare hover would let touch
        // noise keep the pen awake forever.
        auto* mouseEvent = static_cast<QMouseEvent*>(event);
        if (mouseEvent->buttons() != Qt::NoButton) {
            emit userInteraction();
            mLastActivity.restart();
            if (mAutoShutdownDuration > 0 && !mInactivityTimer.isActive()) {
                mInactivityTimer.start(mAutoShutdownDuration * 1000);
            }
        }
        break;
    }
    default:
        break;
    }
    return QObject::eventFilter(watched, event);
}

void ScreenManager::onScreenOn() {
    const bool wasScreenOn = mScreenOn;
    mScreenOn              = true;
    InputDaemon::getInstance().onScreenStateChanged(true);
    if (!wasScreenOn) {
        emit screenStatusChanged(true);
        const auto sequence = ++mScreenStateSeq;
        // Power-key wake bypasses [Idle] reset. Finish the vendor off/on pair
        // after onScreenOn returns, otherwise its screen_off press can leave
        // the host's radio power-saving timer armed. Never wake a dark screen.
        QTimer::singleShot(0, this, [this, sequence]() {
            if (!mScreenOn || sequence != mScreenStateSeq || !QFile::exists("/tmp/screen_status")) {
                return;
            }
            auto* process = new QProcess(this);
            connect(process, &QProcess::errorOccurred, this, [this, process](QProcess::ProcessError) {
                warn("补齐厂商屏幕唤醒失败：{}", process->errorString().toStdString());
                process->deleteLater();
            });
            connect(
                process,
                QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
                this,
                [this, process](int code, QProcess::ExitStatus status) {
                    if (code != 0 || status != QProcess::NormalExit) {
                        warn("补齐厂商屏幕唤醒失败：exit={}", code);
                    }
                    process->deleteLater();
                }
            );
            process->start("screen_onoff", {"on"});
        });
        // 息屏时音频路由/输出可能已被系统回收；亮屏稳定后再确保当前播放会话重建输出。
        QTimer::singleShot(300, this, [this, sequence]() {
            // 仍有引用时 recoverOutput 只会重新执行打开、不会关闭输出；没有引用时才
            // 重建残留会话。这里不能按引用数拦截，否则亮屏后音乐仍可能没有声音。
            if (mScreenOn && sequence == mScreenStateSeq)
                AudioDaemon::getInstance().recoverOutput(QStringLiteral("亮屏恢复"));
        });
    }
    info(
        "screen on：charging={} external_power={}（重置关机计时；audio_lock={}）",
        BatteryInfo::getInstance().isCharging(),
        BatteryInfo::getInstance().isOnExternalPower(),
        mAudioLockActive
    );
    if (mResumePending) {
        // 补做 rtSetAutoScreenOff 延迟的那次 resume。厂商 onScreenOn 还在执行时不能立刻
        // 发 SIGUSR2：daemon 退出 freeze 会处理积压的输入事件并执行 [Idle] reset
        // （screen_onoff on），正是过渡期“误调会点亮屏幕的函数”的窗口。推迟到本轮
        // 事件循环之后再补做。
        info("屏幕已亮，推迟到事件循环末尾补做 start_auto_screen_off");
        QTimer::singleShot(0, this, [this]() {
            if (!mResumePending || !mScreenOn) {
                return;
            }
            mResumePending = false;
            info("补做延迟的 start_auto_screen_off");
            InputDaemon::getInstance().resume("deferred-screen-on");
        });
    }
    resetInactivityTimer();
}

void ScreenManager::onScreenOff() {
    ++mScreenStateSeq;
    const bool wasScreenOn = mScreenOn;
    mScreenOn              = false;
    InputDaemon::getInstance().onScreenStateChanged(false);
    if (wasScreenOn) {
        emit screenStatusChanged(false);
    }
    info(
        "screen off：charging={} external_power={}（重置关机计时）",
        BatteryInfo::getInstance().isCharging(),
        BatteryInfo::getInstance().isOnExternalPower()
    );
    resetInactivityTimer();
}

void ScreenManager::resetInactivityTimer() {
    mLastActivity.restart();
    if (mAutoShutdownDuration > 0) mInactivityTimer.start(mAutoShutdownDuration * 1000);
    else mInactivityTimer.stop();
}

void ScreenManager::onInactivityTimeout() {
    // Check elapsed monotonic time since last high-frequency input event.
    if (mAutoShutdownDuration > 0 && mLastActivity.isValid()) {
        const qint64 limitMs   = static_cast<qint64>(mAutoShutdownDuration) * 1000;
        const qint64 elapsedMs = mLastActivity.elapsed();
        if (elapsedMs < limitMs) {
            mInactivityTimer.start(static_cast<int>(limitMs - elapsedMs));
            return;
        }
    }
    // Only inactivity shutdown is deferred by playback. A music sleep timer is
    // an explicit request to stop listening and must still be able to power off.
    if (mAudioLockActive) {
        qInfo() << "inactivity shutdown timer expired but audio lock is active; deferring";
        resetInactivityTimer();
        return;
    }
    requestPowerOff();
}

void ScreenManager::requestPowerOff() {
    if (mSystemBase == nullptr) {
        qWarning() << "cannot power off: YSystemBase is not captured";
        return;
    }
    qInfo() << "calling YSystemBase::powerOff()";
    PEN_CALL(void*, "_ZN11YSystemBase8powerOffEv", void*)(mSystemBase);
}

QString ScreenManager::getAutoSleepDurationStr() const {
    auto dur = getAutoSleepDuration();
    if (dur == 0) {
        return "永不";
    }
    if (dur == 30) {
        return "30秒";
    }
    return QString::fromStdString(std::to_string(dur / 60) + "分钟");
}

void ScreenManager::setAutoSleepDurationStr(const QString& str) {
    int dur = 30;
    if (str == "永不") {
        dur = 0;
    }
    if (str.contains("秒")) {
        dur = (int)strtol(str.mid(0, str.indexOf("秒")).toStdString().c_str(), nullptr, 10);
    }
    if (str.contains("分")) {
        dur = (int)strtol(str.mid(0, str.indexOf("分")).toStdString().c_str(), nullptr, 10) * 60;
    }
    setAutoSleepDuration(dur);
}

int ScreenManager::getAutoSleepDuration() const { return mAutoSleepDuration; }

bool ScreenManager::getIntelSleep() const { return mIntelSleep; }

void ScreenManager::setAutoSleepDuration(int val) {
    if (mAutoSleepDuration != val) {
        mAutoSleepDuration     = val;
        mCfg["sleep_duration"] = val;
        InputDaemon::getInstance().setScreenOff(val);
        WRITE_CFG;
        emit autoSleepDurationChanged();
    }
}

void ScreenManager::setIntelSleep(bool val) {
    if (mIntelSleep != val) {
        mIntelSleep         = val;
        mCfg["intel_sleep"] = val;
        WRITE_CFG;
        emit intelSleepChanged();
    }
}

bool ScreenManager::getIntelSleepAudioLock() const { return mIntelSleepAudioLock; }

void ScreenManager::setIntelSleepAudioLock(bool val) {
    if (mIntelSleepAudioLock != val) {
        mIntelSleepAudioLock         = val;
        mCfg["intel_sleep_audio_lock"] = val;
        WRITE_CFG;
        emit intelSleepAudioLockChanged();
        onAudioDaemonStateChanged();
    }
}

void ScreenManager::onAudioDaemonStateChanged() {
    bool audioActive = AudioDaemon::getInstance().state() == AudioDaemonState::PLAYING;
    // A reading session owns suspend protection even between utterances. It
    // does not itself pause screen-off: the user may keep listening in the dark.
    bool shouldLock = mIntelSleepAudioLock && audioActive;
    InputDaemon::getInstance().setSystemSuspendOverride(shouldLock || ReadingLoop::getInstance().active());
    if (shouldLock != mAudioLockActive) {
        info(
            "audio lock {}：state={} charging={} screen_on={} suspend_override={}",
            shouldLock ? "armed" : "cleared",
            static_cast<int>(AudioDaemon::getInstance().state()),
            BatteryInfo::getInstance().isCharging(),
            mScreenOn,
            shouldLock || ReadingLoop::getInstance().active()
        );
    }
    if (shouldLock && !mAudioLockActive) {
        mAudioLockActive = true;
        // InputDaemon coalesces the configuration and pause intent, then applies
        // both on its serial worker. A restarted daemon receives the latest pause.
        rtSetAutoScreenOff(false);
    } else if (mAudioLockActive && !shouldLock) {
        mAudioLockActive = false;
        rtSetAutoScreenOff(true);
    }
}

void ScreenManager::rtSetAutoScreenOff(bool val) {
    if (!val) {
        mResumePending = false;
        info(
            "pause auto screen off：screen_on={} charging={} playState={} lrc={} inPlayer={} audioLock={}",
            mScreenOn,
            BatteryInfo::getInstance().isCharging(),
            static_cast<int>(mPlayState),
            mLrcShowing,
            mInPlayerPage,
            mAudioLockActive
        );
        InputDaemon::getInstance().pause("rtSetAutoScreenOff(false)");
        return;
    }
    if (!mScreenOn) {
        // 屏幕灭着时调厂商的 start_auto_screen_off()（SIGUSR2）会让 daemon 处理积压
        // 输入并执行 [Idle] reset，实测就是“按电源键熄屏后马上又亮”的位置；所以先
        // 记一笔，等 onScreenOn 再补做。
        mResumePending = true;
        info(
            "屏幕未亮，延迟 start_auto_screen_off（charging={} playState={}）",
            BatteryInfo::getInstance().isCharging(),
            static_cast<int>(mPlayState)
        );
        return;
    }
    mResumePending = false;
    InputDaemon::getInstance().resume("rtSetAutoScreenOff(true)");
}

} // namespace mod

// Capture the power controller at startup, not only after a long power-key press.
PEN_HOOK(void, _ZN11YSystemBaseC2EP7QObject, YSystemBase* self, QObject* parent) {
    origin(self, parent);
    mod::ScreenManager::getInstance().setSystemBase(self);
}

// Screen state transitions are reliable user-activity signals: waking the pen
// consumes the first tap inside the input daemon, so it never reaches Qt.
PEN_HOOK(void, _ZN11YSystemBase10onScreenOnEv, void* self) {
    mod::ScreenManager::getInstance().onScreenOn();
    origin(self);
}

PEN_HOOK(void, _ZN11YSystemBase11onScreenOffEv, void* self) {
    mod::ScreenManager::getInstance().onScreenOff();
    auto& reading = mod::ReadingLoop::getInstance();
    reading.beginScreenOff();
    origin(self);
    reading.endScreenOff();
}

PEN_HOOK(uint64, _ZN7YGlobal27isInPlayerCenterPageChangedEv, uint64 self, uint64 a2, uint64 a3, uint64 a4, uint64 a5) {
    bool isInPage = PEN_CALL(bool, "_ZNK7YGlobal20isInPlayerCenterPageEv", uint64)(self);
    mod::ScreenManager::getInstance().onInPlayerPageChanged(isInPage);
    // 离开播放器页面**不能**删临时软链接：宿主 YMediaPlayerManager 还拿着那条 localFile，
    // onClickedPlay 会先查它是否存在，链接一没就直接 fileNotExist() + onResetPlayer()，
    // 回到播放页按播放键再也不会有反应。链接由 MusicPlayer 自己管（进程内留存、启动时清）。
    mod::ScreenManager::getInstance().resetInactivityTimer();
    return origin(self, a2, a3, a4, a5);
}

PEN_HOOK(
    uint64,
    _ZN19YMediaPlayerManager16playStateChangedEv,
    uint64 self,
    uint64 a2,
    uint64 a3,
    uint64 a4,
    uint64 a5
) {
    mod::ScreenManager::getInstance().onPlayStateChanged(
        PEN_CALL(PlayState, "_ZNK19YMediaPlayerManager9playStateEv", uint64)(self)
    );
    // origin 的实参按 ABI 顺序 a2,a3,a4,a5 传，调换会让回读到的 playState 变成别的字段。
    return origin(self, a2, a3, a4, a5);
}
