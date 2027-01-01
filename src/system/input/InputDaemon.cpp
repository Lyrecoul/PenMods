// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "system/input/InputDaemon.h"
#include "system/input/HeadsetControls.h"
#include "system/input/ScreenManager.h"

#include "system/battery/BatteryInfo.h"

#include "common/Event.h"
#include "common/Utils.h"

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QTimer>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <fstream>
#include <limits>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>
#include <signal.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace mod {

namespace {

// Bounded process polling runs exclusively on the serial backend worker.
constexpr int         kDaemonStopTimeoutMs   = 200;
constexpr int         kDaemonStartTimeoutMs  = 150;
constexpr int         kDaemonStartAttempts   = 3;
constexpr int         kDaemonPollStepMs      = 20;
constexpr int         kDaemonDeferredRetryMs = 1500;
constexpr int         kDaemonWatchdogMs        = 15000;
constexpr int         kTouchRecoveryCooldownMs = 30000;
constexpr int         kTouchRecoveryPollMs     = 100;
#ifdef PENMODS_INPUT_TEST_ROOT
constexpr int         kTouchRecoveryWaitMs = 200;
#else
constexpr int         kTouchRecoveryWaitMs = 3000;
#endif
constexpr const char* kDaemonName            = "input-event-daemon";

// Tests include this translation unit directly and point the filesystem paths
// at a temporary tree; production leaves kTestRoot empty.
#ifdef PENMODS_INPUT_TEST_ROOT
const std::string kTestRoot = PENMODS_INPUT_TEST_ROOT;
#else
const std::string kTestRoot;
#endif

// init 脚本用 `mount --bind <每机型文件> /etc/input-event-daemon.conf` 把机型配置挂到
// daemon 默认读取的位置（daemon 里硬编码的就是这个路径）。
const std::string kConfigRoot          = kTestRoot + "/etc";
const std::string kEffectiveConfigPath = kConfigRoot + "/input-event-daemon.conf";

const std::string kTouchEventPath     = "/dev/input/by-path/platform-ff190000.i2c-event";
const std::string kFt3427DevicePath   = kTestRoot + "/sys/bus/i2c/devices/1-0038";
const std::string kFt3427NamePath     = kTestRoot + "/sys/bus/i2c/devices/1-0038/name";
const std::string kFt3427DriverPath   = kTestRoot + "/sys/bus/i2c/devices/1-0038/driver";
const std::string kFt3427BindPath     = kTestRoot + "/sys/bus/i2c/drivers/ft3427_ts/bind";
const std::string kDegradedConfigPath = kTestRoot + "/tmp/penmods-input-daemon.conf";

std::string pidsOrNone(const std::string& pids) { return pids.empty() ? std::string("none") : pids; }

// The command line is readable for any process we spawned; when it is not
// (tests replace process discovery), the remembered state is the best source.
bool processesUseDegradedConfig(const std::string& pids, bool remembered) {
    if (pids.empty()) return false;
    std::istringstream input(pids);
    long pid;
    while (input >> pid) {
        const std::string path = "/proc/" + std::to_string(pid) + "/cmdline";
        const std::string cmd  = readFile(path.c_str());
        // Ignore unrelated processes when process discovery is mocked or the
        // pid was reused; only a real daemon command line is authoritative.
        if (cmd.find(kDaemonName) == std::string::npos) continue;
        return cmd.find(kDegradedConfigPath) != std::string::npos;
    }
    return remembered;
}

bool writeControlFile(const std::string& path, const char* value, int* error) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        *error = errno;
        return false;
    }
    const ssize_t length  = static_cast<ssize_t>(std::strlen(value));
    const ssize_t written = ::write(fd, value, static_cast<size_t>(length));
    *error = written == length ? 0 : errno;
    ::close(fd);
    return written == length;
}

// The daemon refuses to start when any [Global] listen path is missing (it
// logs the open() failure and calls exit(EXIT_FAILURE)). Touch probing is not
// retried by the kernel after a boot-time I2C failure, so a missing touch
// node must not take the idle timer down with it: drop exactly the listen
// lines whose device does not exist and put them back once it appears.
std::string filterListeners(const std::string& rendered, std::vector<std::string>& missing) {
    std::string              filtered;
    std::istringstream       lines(rendered);
    std::string              line;
    while (std::getline(lines, line)) {
        if (line.rfind("listen = ", 0) == 0) {
            const std::string path = line.substr(9);
            if (!QFileInfo::exists(QString::fromStdString(kTestRoot + path))) {
                missing.push_back(path);
                continue;
            }
        }
        filtered += line;
        filtered += '\n';
    }
    return filtered;
}

// /etc/input-event-daemon.conf 是 init 脚本 mount --bind 出来的文件挂载点。对挂载点做
// rename 一定 EBUSY，所以先判断挂载点、直接走原地镜像，避免每次重写都做一次注定失败的
// QSaveFile commit（也避免在 /etc 留下临时文件）。
// 注意：不能对 procfs 用 QFile::atEnd()（st_size==0 会立刻 EOF），必须 readAll + split。
bool isMountPoint(const std::string& path) {
    QFile file("/proc/self/mountinfo");
    if (!file.open(QIODevice::ReadOnly)) {
        return false;
    }
    const QByteArray data = file.readAll();
    for (const QByteArray& line : data.split('\n')) {
        const auto fields = line.split(' ');
        if (fields.size() > 4 && fields[4] == QByteArray::fromStdString(path)) {
            return true;
        }
    }
    return false;
}

} // namespace

/*
 * Issue #22-1 诊断备注（YDP02X / 系统 2.1.2 / PenMods 2.5.5：充电过夜后“屏幕无法关闭且触控失效”）。
 *
 * 已证实（证据与反汇编见 build/diag/input-fix/）：
 *  - 充电时 vendor /usr/bin/system_sleep_wakeup 的 suspend 分支只对 battery status ==
 *    "Discharging" 真正 `echo mem > /sys/power/state`；插着线时它进入 while 循环每 60s
 *    轮询等拔出。input-event-daemon 的 {system_suspend} idle 动作会先 `killall -9 hilink-server`。
 *  - vendor 在“充电状态上升沿”（YBatteryManager::updateBatteryInfo）执行 `screen_onoff on`
 *    + `reset_input-event &`（后者会注入合成 touch press/release）+ 播 charging.mp3；
 *    满电时状态在 Full/Charging 间抖动就会反复走这个分支。
 *  - /usr/bin/screen_switch off/on 通过 /sys/kernel/debug/touchscreen/suspend 挂起/恢复触控：
 *    “触控失效”= 该节点停在 1 而屏幕已亮；vendor /usr/bin/runDictPen 的恢复兜底在 Exam 机型
 *    写的是不存在的 /sys/kernel/debug/touch3427/suspend。
 *  - 本模块旧实现每次 app 启动必然重启 daemon 两次、用截断方式写配置、killall 后不等旧进程
 *    退出、不校验启动结果；reset() 的排序守卫比较旧值，可能静默丢弃用户保存的休眠时长。
 *
 * Issue #35 后续（Exam_V0，b123688 之后）：开机时 FT3427 探测失败（I2C 无应答）不会重试，
 * 触摸 input 设备与 platform-ff190000.i2c-event 都不存在；daemon 打开 listen 失败后直接退出，
 * 于是自动熄屏与触摸一起失效。这里把不存在的 listen 设备从运行时配置中剔除（写到 /tmp，
 * 不改厂商配置），周期性重试绑定 FT3427，并在亮屏后重启 daemon 让空闲阶梯重新开始。
 *
 * 未证实假设（日志正是为了下次复现时定位它，本修复不依赖该假设）：
 *  vendor 充电沿的 screen_onoff on / 合成 touch 与 PenMods 的 daemon 重启、音频锁 pause/resume
 *  叠加后，daemon 的 freeze 状态、/tmp/screen_status、touch suspend 节点可能失步，形成
 *  “屏幕亮着 + 触控 suspend=1”。因此这里只在确实需要时重启一次 daemon、重启后重放 pause，
 *  并且 ScreenManager 在灭屏期间不再调用 resume()（SIGUSR2 会让积压输入触发 [Idle] reset）。
 */

// Owns all blocking operations. No QObject or GUI-owned singleton is accessed
// here; requests are value snapshots and at most one operation is in flight.
class InputDaemon::Backend : private Logger {
public:
    struct State {
        uint32 mBackLightDown = 30, mScreenOff = 60, mSystemSuspend = 600;
        bool mSystemSuspendOverride = false, mPaused = false, mScreenOn = true;
        bool configure = false, controlPause = false, charging = false, externalPower = false;
        uint64_t configRevision = 0;
        std::string reason;
    };

    Backend() : Logger("InputDaemon"), mThread([this] { run(); }) {}
    ~Backend() {
        {
            std::lock_guard<std::mutex> lock(mMutex);
            mClosing = true;
        }
        mChanged.notify_one();
        mThread.join();
    }

    void submit(State state, bool dispatch) {
        {
            std::lock_guard<std::mutex> lock(mMutex);
            if (!mDesired.mScreenOn && state.mScreenOn) mWakePending = true;
            mDesired = std::move(state);
            ++mRevision;
            if (dispatch) mPending = true;
        }
        mChanged.notify_one();
    }

    bool busy() const {
        std::lock_guard<std::mutex> lock(mMutex);
        return mBusy || mPending;
    }

    std::string pids() const {
        std::lock_guard<std::mutex> lock(mMutex);
        return mKnownPids;
    }

private:
    struct Config {
        std::string mName, mPath, mEffectivePath, mContent;
        bool mLoaded = false;
    };
    void run() {
        std::unique_lock<std::mutex> lock(mMutex);
        while (!mClosing) {
            mChanged.wait(lock, [this] { return mClosing || mPending; });
            if (mClosing) break;
            mPending = false;
            mBusy = true;
            mCurrent = mDesired;
            const auto revision = mRevision;
            const bool wake = std::exchange(mWakePending, false);
            lock.unlock();
            const bool rearm = wake && mDegraded;
            bool ok = false;
            try {
                // The periodic request must still enter _apply: it is the
                // only place that notices a missing daemon, a touch device
                // that appeared again, or a degraded configuration to repair.
                const bool periodic = mCurrent.reason == "watchdog";
                const bool unchanged = !mCurrent.configure
                    || (!periodic && !rearm && mCurrent.configRevision == mInstalledRevision && !_daemonPids().empty());
                ok = unchanged || _apply(mCurrent.reason.c_str(), rearm);
                if (ok && mCurrent.configure) mInstalledRevision = mCurrent.configRevision;
                std::string known;
                if (!unchanged) {
                    std::lock_guard<std::mutex> g(mMutex);
                    known = mKnownPids;
                }
                ok = syncPause(known) && ok;
            } catch (const std::exception& e) {
                error("input daemon worker failed: {}", e.what());
            } catch (...) {
                error("input daemon worker failed with an unknown exception");
            }
            lock.lock();
            mBusy = false;
            if (rearm && !ok) mWakePending = true;
            // Retry once per request; a new request interrupts the delay.
            if (!ok && !mPending && !mClosing && revision == mRevision && mRetriedRevision != revision) {
                mRetriedRevision = revision;
                mBusy = true;
                mChanged.wait_for(lock, std::chrono::milliseconds(kDaemonDeferredRetryMs),
                                  [this, revision] { return mClosing || mRevision != revision; });
                mBusy = false;
                if (!mClosing) mPending = true;
            }
        }
    }

    bool syncPause(const std::string& knownPids = {}) {
        // Discovery may be slow. Take the latest intent only after it returns.
        const auto pids = knownPids.empty() ? _daemonPids() : knownPids;
        std::unique_lock<std::mutex> lock(mMutex);
        if (mClosing || !mDesired.controlPause) return true;
        if (pids.empty()) return false;
        const bool paused = mDesired.mPaused;
        if (!paused && !mDesired.mScreenOn) {
            // A queued resume must not deliver SIGUSR2 after screen-off.
            mPauseKnown = false;
            return true;
        }
        const bool marker = QFile::exists("/tmp/stop_input_event_daemon");
        if (mPauseKnown && mAppliedPaused == paused && marker == paused && mSignalledPids == pids) return true;

        // Equivalent to the vendor shell wrappers, without launching a shell.
        // Keep the intent lock only for these short tmpfs/signal operations.
        if (paused) {
            const int fd = ::open("/tmp/stop_input_event_daemon", O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
            if (fd < 0) { mPauseKnown = false; return false; }
            ::futimens(fd, nullptr); // Match touch: refresh the vendor stale-marker age.
            ::close(fd);
        } else if (::unlink("/tmp/stop_input_event_daemon") != 0 && errno != ENOENT) {
            mPauseKnown = false;
            return false;
        }
        bool ok = true, signalled = false;
        std::istringstream input(pids);
        long pid;
        while (input >> pid) {
            if (pid <= 1 || pid > std::numeric_limits<pid_t>::max()) { ok = false; continue; }
            signalled = true;
            if (::kill(static_cast<pid_t>(pid), paused ? SIGUSR1 : SIGUSR2) != 0) ok = false;
        }
        ok = ok && signalled && input.eof();
        mPauseKnown = ok;
        mAppliedPaused = paused;
        mSignalledPids = pids;
        const auto reason = mDesired.reason;
        lock.unlock();
        info("[{}] async auto screen off {}: pid={} success={}", reason, paused ? "pause" : "resume", pids, ok);
        return ok;
    }

    const Config& _config();
    std::string _renderConfig(const Config& cfg) const;
    std::string _currentConfigContent(const Config& cfg) const;
    bool _apply(const char* reason, bool rearm);
    void _attemptTouchRecovery(const char* reason);
    bool _installConfig(const Config& cfg, const std::string& rendered, const char* reason);
    bool _stopDaemon(const char* reason);
    bool _startDaemon(const char* reason, bool degraded);
    bool _writeFileAtomic(const std::string& path, const std::string& content);
    bool _overwriteFileInPlace(const std::string& path, const std::string& content);
    bool _waitForDaemonState(bool running, int timeoutMs);
    std::string _daemonPids();
    void _logState(const char* phase, const char* reason);
    Config _getConfig();
    std::string _getRawConfigure(const char* model);

    mutable std::mutex mMutex;
    std::condition_variable mChanged;
    State mDesired, mCurrent;
    uint64_t mRevision = 0, mRetriedRevision = 0;
    uint64_t mInstalledRevision = 0;
    bool mClosing = false, mPending = false, mBusy = false;
    std::string mKnownPids;
    // Only the worker accesses configuration and applied state.
    Config mConfig;
    int mSkipCount = 0;
    std::string mSkipContent;
    bool mPauseKnown = false, mAppliedPaused = false;
    std::string mSignalledPids;
    bool mDegraded = false;
    bool mStartedDegraded = false;
    bool mWakePending = false;
    std::chrono::steady_clock::time_point mNextTouchRecovery{};
    std::thread mThread;
};

InputDaemon::InputDaemon() : Logger("InputDaemon") {
    // USB/蓝牙耳机媒体键监听，等 UI 就绪后才启动。
    HeadsetControls::getInstance();
    connect(&Event::getInstance(), &Event::uiCompleted, this, &InputDaemon::onUiCompleted);
}

void InputDaemon::onUiCompleted() {
    // uiCompleted 是 Qt 槽：这里任何异常都必须就地吞掉并记日志，否则会 std::terminate(SIGABRT)。
    try {
        // 上一进程若在音频锁生效时崩溃/被杀，会留下厂商的 pause 标记并把 daemon 留在 freeze
        // 状态（freeze 期间 daemon 不执行 [Idle] 的任何动作 => 自动灭屏/休眠全部失效）。
        // 厂商 cron 要等标记超过 20 分钟才会清理；本进程启动时明确是“未暂停”意图，这里主动
        // 清掉并记录，避免“屏幕/休眠一直不动作”的状态跨进程残留。
        if (QFile::exists("/tmp/stop_input_event_daemon")) {
            warn("启动时发现残留的 /tmp/stop_input_event_daemon（上一进程的 pause 未清理），主动恢复 auto screen off");
            resume("startup-clear-stale-pause");
        }
        info("UI 完成，按持久化设置应用 input-event-daemon 配置（reset）");
        reset();
        if (!mWatchdog) {
            mWatchdog = new QTimer(this);
            mWatchdog->setInterval(kDaemonWatchdogMs);
            connect(mWatchdog, &QTimer::timeout, this, [this] {
                if (mConfigure) _scheduleUpdate("watchdog");
            });
            mWatchdog->start();
        }
    } catch (const std::exception& e) {
        error("InputDaemon::onUiCompleted 异常（已忽略）：{}", e.what());
    } catch (...) {
        error("InputDaemon::onUiCompleted 未知异常（已忽略）");
    }
}

bool InputDaemon::setScreenOff(uint32 sec) {
    mScreenOff     = sec;
    mBackLightDown = sec > 10 ? sec - 10 : 0;
    mConfigure = true;
    ++mConfigRevision;
    _scheduleUpdate("setScreenOff");
    return true;
}

bool InputDaemon::setSystemSuspend(uint32 sec) {
    // daemon 按时间顺序执行 idle 动作：suspend 的截止时间不晚于背光/灭屏，就会在
    // 屏幕还没关时先 suspend。这里只拦“运行期改动”，并在拒绝时明确打日志；持久化值
    // 由 reset() 原样下发，不会出现“用户设置被默认值悄悄替换”的情况。
    if (sec != 0 && mScreenOff != 0 && sec <= mBackLightDown) {
        warn(
            "[setSystemSuspend] 拒绝 {}s：必须晚于 backlight_down（{}s，screen_off={}s）",
            sec,
            mBackLightDown,
            mScreenOff
        );
        return false;
    }
    mSystemSuspend = sec;
    mConfigure = true;
    ++mConfigRevision;
    _scheduleUpdate("setSystemSuspend");
    return true;
}

void InputDaemon::setSystemSuspendOverride(bool enabled) {
    if (mSystemSuspendOverride == enabled) {
        return;
    }
    mSystemSuspendOverride = enabled;
    mConfigure = true;
    ++mConfigRevision;
    _scheduleUpdate(enabled ? "suspend-override-on" : "suspend-override-off");
}

void InputDaemon::reset() {
    // 持久化配置是权威来源：直接赋值，绕开运行期守卫。旧实现先 setScreenOff 再
    // setSystemSuspend，后者用旧的 mSystemSuspend 与新的 mBackLightDown 比较，既会
    // 静默丢弃用户保存的休眠时长，又让一次 reset 必然触发两次 killall/重启。
    mScreenOff     = ScreenManager::getInstance().getAutoSleepDuration();
    mBackLightDown = mScreenOff > 10 ? mScreenOff - 10 : 0;
    mSystemSuspend = BatteryInfo::getInstance().getAutoSuspendDuration();
    if (mSystemSuspend != 0 && mScreenOff != 0 && mSystemSuspend <= mBackLightDown) {
        warn(
            "持久化配置里 system_suspend={}s 不晚于 backlight_down={}s，仍按用户保存值写入",
            mSystemSuspend,
            mBackLightDown
        );
    }
    info(
        "[reset] 持久化设置：screen_off={}s（backlight_down={}s）system_suspend={}s",
        mScreenOff,
        mBackLightDown,
        mSystemSuspend
    );
    mConfigure = true;
    ++mConfigRevision;
    _scheduleUpdate("reset");
}

InputDaemon::~InputDaemon() {
    // Stop the periodic worker request before members (the backend thread) go
    // away; otherwise a queued timeout during shutdown could recreate it.
    if (mWatchdog) {
        mWatchdog->stop();
        delete mWatchdog;
        mWatchdog = nullptr;
    }
}

void InputDaemon::_scheduleUpdate(const char* reason) {
    mReason = reason;
    if (!mBackend) mBackend = std::make_unique<Backend>();
    const auto snapshot = [this] {
        return Backend::State{mBackLightDown, mScreenOff, mSystemSuspend, mSystemSuspendOverride,
            mPaused, mScreenOn, mConfigure, mControlPause,
            BatteryInfo::getInstance().isCharging(), BatteryInfo::getInstance().isOnExternalPower(),
            mConfigRevision, mReason};
    };
    // Publish controls immediately, so an in-flight restart cannot replay stale
    // pause/resume. Coalesce requests from this GUI turn before starting work.
    mBackend->submit(snapshot(), false);
    if (mUpdateQueued) return;
    mUpdateQueued = true;
    QTimer::singleShot(0, this, [this, snapshot] {
        mUpdateQueued = false;
        mBackend->submit(snapshot(), true);
    });
}

void InputDaemon::pause(const char* reason) {
    mPaused = true;
    mControlPause = true;
    _scheduleUpdate(reason);
}

void InputDaemon::resume(const char* reason) {
    mPaused = false;
    mControlPause = true;
    _scheduleUpdate(reason);
}

void InputDaemon::onScreenStateChanged(bool screenOn) {
    if (mScreenOn == screenOn) return;
    mScreenOn = screenOn;
    if (mBackend) _scheduleUpdate(screenOn ? "screen-on" : "screen-off");
}

bool InputDaemon::isUpdating() const { return mUpdateQueued || (mBackend && mBackend->busy()); }
std::string InputDaemon::daemonPids() { return mBackend ? mBackend->pids() : std::string{}; }

const InputDaemon::Backend::Config& InputDaemon::Backend::_config() {
    if (!mConfig.mLoaded) {
        mConfig         = _getConfig();
        mConfig.mLoaded = true;
        info("daemon 配置：model={} path={} effective={}", mConfig.mName, mConfig.mPath, mConfig.mEffectivePath);
    }
    return mConfig;
}

std::string InputDaemon::Backend::_renderConfig(const Config& cfg) const {
    // The audio lock suppresses suspend at runtime without discarding the
    // user's configured duration.
    const uint32 suspend = mCurrent.mSystemSuspendOverride ? 0 : mCurrent.mSystemSuspend;
    return QString::fromStdString(cfg.mContent)
        .replace("{backlight_down}", mCurrent.mBackLightDown ? QString::number(mCurrent.mBackLightDown) : "#")
        .replace("{screen_off}", mCurrent.mScreenOff ? QString::number(mCurrent.mScreenOff) : "#")
        .replace("{system_suspend}", suspend ? QString::number(suspend) : "#")
        .toStdString();
}

std::string InputDaemon::Backend::_currentConfigContent(const Config& cfg) const {
    const std::string effective = readFile(cfg.mEffectivePath.c_str());
    if (!effective.empty()) {
        return effective;
    }
    return readFile(cfg.mPath.c_str());
}

bool InputDaemon::Backend::_apply(const char* reason, bool rearm) {
    const Config&     cfg      = _config();
    const std::string rendered = _renderConfig(cfg);

    std::vector<std::string> missing;
    std::string              filtered = filterListeners(rendered, missing);
    const auto               touchMissing = [&missing] {
        for (const auto& path : missing) {
            if (path == kTouchEventPath) return true;
        }
        return false;
    };
    if (touchMissing()) {
        _attemptTouchRecovery(reason);
        missing.clear();
        filtered = filterListeners(rendered, missing);
    }
    const bool        degraded = !missing.empty();
    const std::string active   = degraded ? filtered : rendered;
    if (degraded != mDegraded) {
        std::string names;
        for (const auto& name : missing) names += (names.empty() ? "" : ", ") + name;
        if (degraded) {
            warn("[{}] 以下 listen 设备不存在：{} → 用 /tmp 临时配置启动 daemon，暂停监听这些设备，"
                 "保证 [Idle] 定时动作仍可执行；设备出现后自动恢复完整配置",
                 reason,
                 names);
        } else {
            info("[{}] listen 设备已恢复 → 恢复完整配置并重启 daemon", reason);
        }
    }
    mDegraded = degraded;

    const std::string pids       = _daemonPids();
    const bool        configSame = _currentConfigContent(cfg) == rendered;
    bool              activeSame = true;
    if (degraded) {
        QDir().mkpath(QString::fromStdString(kDegradedConfigPath).section('/', 0, -2));
        activeSame = readFile(kDegradedConfigPath.c_str()) == active;
    }
    const bool runningDegraded = processesUseDegradedConfig(pids, mStartedDegraded);

    // In degraded mode the touch device is gone, so the vendor wake contains no
    // event on any remaining listener and the one-shot idle ladder stays
    // exhausted. Restarting the process resets idle_time for the new screen-on
    // session; this is the reason we cannot simply keep the running daemon.
    rearm = rearm && degraded;
    if ((degraded || configSame) && activeSame && !pids.empty() && !rearm && runningDegraded == degraded) {
        // 配置没变就别重启：重启会清掉 daemon 的空闲状态并丢掉厂商的 freeze 状态
        // （实测下一次输入会走 [Idle] reset 把刚熄的屏幕点亮）。重复的相同调用降级到
        // debug，避免音频锁之类的频繁 toggle 刷屏。
        if (mSkipCount++ == 0 || mSkipContent != rendered) {
            info(
                "[{}] 配置无变化且 daemon 在跑（pid={}），跳过重启；screen_off={}s system_suspend={}s override={} "
                "charging={} screen_on={} paused={} degraded={}",
                reason,
                pids,
                mCurrent.mScreenOff,
                mCurrent.mSystemSuspend,
                mCurrent.mSystemSuspendOverride,
                mCurrent.charging,
                mCurrent.mScreenOn,
                mCurrent.mPaused,
                mDegraded
            );
            mSkipContent = rendered;
        } else {
            debug("[{}] 配置仍无变化，跳过重启（第 {} 次）", reason, mSkipCount);
        }
        return true;
    }
    mSkipCount = 0;
    mSkipContent.clear();

    _logState("apply-begin", reason);
    if (!degraded && !configSame) {
        info("[{}] daemon 配置与渲染结果不同 → 重写配置并重启 daemon", reason);
    } else if (pids.empty()) {
        warn("[{}] 配置一致但 input-event-daemon 不在跑 → 重新拉起", reason);
    } else {
        info("[{}] 配置一致但需要重启 daemon（降级状态变化或亮屏后重新计时）", reason);
    }

    // 先停 daemon：避免 bind mount 的 in-place 镜像有并发读者，也保证新 daemon 不会
    // 读到任何半写内容。（rename 是原子的；镜像旧 inode 那一步不是，原因见下。）
    if (!_stopDaemon(reason)) return false;
    mPauseKnown = false;
    if (degraded && !activeSame && !_writeFileAtomic(kDegradedConfigPath, active)) {
        error("[{}] 无法写入降级配置 {}", reason, kDegradedConfigPath);
        return false;
    }

    // 配置相同（例如只是 daemon 退出后重拉）时不要重写 flash；降级配置在触摸
    // 恢复后会变得与渲染结果不同，自然走重写路径。
    bool installed = true;
    if (!degraded && !configSame) {
        const std::string previous = _currentConfigContent(cfg);
        installed                  = _installConfig(cfg, rendered, reason);
        if (!installed) {
            error("[{}] 配置写入失败，回滚到上一份内容后再拉起 daemon", reason);
            if (!previous.empty() && !_installConfig(cfg, previous, "rollback")) {
                error("[{}] 回滚也失败；daemon 将读取磁盘上的现有内容", reason);
            }
        }
    }
    const bool started = _startDaemon(reason, degraded);
    if (started) mStartedDegraded = degraded;
    _logState(started ? "apply-end" : "apply-end(daemon-missing)", reason);
    return installed && started;
}

bool InputDaemon::Backend::_installConfig(const Config& cfg, const std::string& rendered, const char* reason) {
    const QString effective    = QString::fromStdString(cfg.mEffectivePath);
    const bool    hasEffective = cfg.mEffectivePath != cfg.mPath && QFile::exists(effective);

    // Preserve the pre-PenMods contents before touching either inode. A bind
    // mount aliases the model file, so backing up after the write is too late.
    // Existing backups are never refreshed; older releases may already have
    // replaced the factory contents, which cannot be reconstructed here.
    const auto backup = [this, reason](const std::string& path) {
        const QString source = QString::fromStdString(path);
        const QString saved  = source + ".factory-bak";
        if (!QFile::exists(source) || QFile::exists(saved)) {
            return true;
        }
        if (!QFile::copy(source, saved)) {
            error("[{}] 无法备份 {} 到 {}，拒绝覆盖配置", reason, path, saved.toStdString());
            return false;
        }
        info("[{}] 已保留首次修改前的配置：{}", reason, saved.toStdString());
        return true;
    };
    if (!backup(cfg.mPath) || (hasEffective && !backup(cfg.mEffectivePath))) {
        return false;
    }

    // daemon 实际读取 /etc/input-event-daemon.conf；boot 时 init 脚本把它 `mount --bind`
    // 到每机型文件上，两者共享同一个 inode（正常状态）。
    bool sharedInode      = false;
    bool effectiveMounted = false;
    if (hasEffective) {
        struct stat stModel{};
        struct stat stEffective{};
        if (::stat(cfg.mPath.c_str(), &stModel) == 0 && ::stat(cfg.mEffectivePath.c_str(), &stEffective) == 0) {
            sharedInode = stModel.st_dev == stEffective.st_dev && stModel.st_ino == stEffective.st_ino;
        }
        effectiveMounted = isMountPoint(cfg.mEffectivePath);
    }

    // 【A】正常状态：机型文件就是 bind mount 的源，两者共享 inode。
    // 只能通过机型文件（位于 rw 的 / 挂载上）原地写：写入的就是挂载点服务的那个 inode。
    // **不能 rename 机型文件**，也**不能直接写挂载点**：init 建立 bind mount 时 / 还是 ro，
    // 挂载点自身带 ro 标志（C2 实测对 /etc/input-event-daemon.conf 做 open(O_TRUNC) 返回
    // EROFS）；一旦 rename 换掉机型文件 inode，ro 挂载点仍固定旧 inode，之后再也更新不到
    // daemon 读的那份文件。所以这是本机型唯一无法"临时文件+rename"的路径：先停 daemon，
    // 再原地写+fsync，写完校验，且 daemon 只在启动时读配置 → 不会读到半写内容。
    if (sharedInode) {
        if (!_overwriteFileInPlace(cfg.mPath, rendered)) {
            error("[{}] bind mount 源文件原地写入失败：{}", reason, cfg.mPath);
            return false;
        }
        info(
            "[{}] {} 与 {} 共享 inode（bind mount 源）：通过可写源文件原地写入 {} 字节"
            "（挂载点只读、且不能 rename，见注释；daemon 已停止，无半写读者）",
            reason,
            cfg.mPath,
            cfg.mEffectivePath,
            rendered.size()
        );
        const std::string installed = _currentConfigContent(cfg);
        if (installed != rendered) {
            error(
                "[{}] 校验失败：{} 的内容与渲染结果不一致（读回 {} 字节，期望 {} 字节）",
                reason,
                cfg.mEffectivePath,
                installed.size(),
                rendered.size()
            );
            return false;
        }
        debug("[{}] 校验通过：{} 内容已是新配置", reason, cfg.mEffectivePath);
        return true;
    }

    // 【B】其它情况：机型文件可以原子替换。
    if (!_writeFileAtomic(cfg.mPath, rendered)) {
        warn("[{}] 原子写入 {} 失败，退化为原文件覆写", reason, cfg.mPath);
        if (!_overwriteFileInPlace(cfg.mPath, rendered)) {
            error("[{}] 无法写入 {}", reason, cfg.mPath);
            return false;
        }
    } else {
        info("[{}] 已原子写入配置 {}（{} 字节）", reason, cfg.mPath, rendered.size());
    }

    if (!hasEffective) {
        return true;
    }

    if (effectiveMounted) {
        // 分叉状态：机型文件曾被人 rename，ro 挂载点仍固定旧 inode（本代码的历史 bug 可能造成）。
        // 挂载点只读，无法就地修正；本次只更新机型文件，并明确告警 + 校验，重启后 init 重新
        // bind mount 即可自愈。
        warn(
            "[{}] {} 是只读 bind mount 且与机型文件 inode 已分离（历史 rename 遗留）；"
            "本次只更新 {}，daemon 在重启前仍读旧内容，重启后自愈",
            reason,
            cfg.mEffectivePath,
            cfg.mPath
        );
        if (readFile(cfg.mPath.c_str()) != rendered) {
            error("[{}] 校验失败：{} 内容与渲染结果不一致", reason, cfg.mPath);
            return false;
        }
        return true;
    }

    // 【C】非挂载点的独立文件：同样原子替换。
    if (_writeFileAtomic(cfg.mEffectivePath, rendered)) {
        info("[{}] 已原子替换 daemon 实际读取的 {}", reason, cfg.mEffectivePath);
    } else if (_overwriteFileInPlace(cfg.mEffectivePath, rendered)) {
        warn("[{}] 原子替换 {} 失败，已退化为原地覆写", reason, cfg.mEffectivePath);
    } else {
        error("[{}] 无法更新 {}", reason, cfg.mEffectivePath);
        return false;
    }

    if (_currentConfigContent(cfg) != rendered || readFile(cfg.mPath.c_str()) != rendered) {
        error("[{}] 校验失败：配置内容与渲染结果不一致", reason);
        return false;
    }
    debug("[{}] 校验通过：{} 与 {} 内容均为新配置", reason, cfg.mPath, cfg.mEffectivePath);
    return true;
}

bool InputDaemon::Backend::_stopDaemon(const char* reason) {
    const std::string before = _daemonPids();
    if (before.empty()) {
        debug("[{}] 没有运行中的 input-event-daemon", reason);
        return true;
    }
    info("[{}] 停止 input-event-daemon（pid={}）", reason, before);
    exec("killall input-event-daemon");
    // poll 而不是死等：killall 是异步的，不确认旧进程退出就启动新进程会出现两个
    // daemon 同时读同一批 event 设备（并让随后重启丢失的状态判断失准）。
    const bool gone = _waitForDaemonState(false, kDaemonStopTimeoutMs);
    if (!gone) {
        warn(
            "[{}] killall 后约 {}ms 仍能看到 input-event-daemon（pid={}），取消本次配置写入",
            reason,
            kDaemonStopTimeoutMs,
            _daemonPids()
        );
    } else {
        info("[{}] input-event-daemon 已退出", reason);
    }
    return gone;
}

bool InputDaemon::Backend::_startDaemon(const char* reason, bool degraded) {
    // 绝不能给 exec() 加 -v/--verbose：daemon(1,1) 会保留 stdout（也就是 popen 的管道
    // 写端），exec() 里的 pclose() 就会一直等 EOF，把 UI 线程永久卡住。
    const std::string command =
        degraded ? std::string(kDaemonName) + " -c " + kDegradedConfigPath : std::string(kDaemonName);
    for (int attempt = 1; attempt <= kDaemonStartAttempts; ++attempt) {
        exec(command.c_str());
        if (_waitForDaemonState(true, kDaemonStartTimeoutMs)) {
            const std::string pids = _daemonPids();
            info(
                "[{}] input-event-daemon 已启动（pid={}，第 {}/{} 次尝试）",
                reason,
                pids,
                attempt,
                kDaemonStartAttempts
            );
            return true;
        }
        warn(
            "[{}] 第 {}/{} 次拉起 input-event-daemon 后约 {}ms 内没看到进程",
            reason,
            attempt,
            kDaemonStartAttempts,
            kDaemonStartTimeoutMs
        );
    }
    error("[{}] {} 次尝试后仍无法拉起 input-event-daemon", reason, kDaemonStartAttempts);
    return false;
}

void InputDaemon::Backend::_attemptTouchRecovery(const char* reason) {
    // Re-binding is done through sysfs; never loop faster than the vendor
    // driver would settle, and never write into a bound driver.
    const auto        now       = std::chrono::steady_clock::now();
    const std::string touchPath = kTestRoot + kTouchEventPath;
    if (now < mNextTouchRecovery) return;
    mNextTouchRecovery = now + std::chrono::milliseconds(kTouchRecoveryCooldownMs);

    if (!QFileInfo::exists(QString::fromStdString(kFt3427DevicePath))) return;
    const std::string name = readFile(kFt3427NamePath.c_str());
    if (name.find("3427") == std::string::npos) return; // a different touch controller
    if (QFileInfo::exists(QString::fromStdString(kFt3427DriverPath))) {
        // Driver is bound but the input device has not appeared yet; the next
        // watchdog tick re-checks, so do not bind twice.
        return;
    }

    int error = 0;
    if (!writeControlFile(kFt3427BindPath, "1-0038\n", &error)) {
        warn("[{}] 重新绑定 ft3427_ts（1-0038）失败：{}", reason, std::strerror(error));
        return;
    }
    info("[{}] 触摸设备未注册 → 已向 ft3427_ts/bind 写入 1-0038，等待重新探测", reason);
    for (int waited = 0; waited < kTouchRecoveryWaitMs; waited += kTouchRecoveryPollMs) {
        if (QFileInfo::exists(QString::fromStdString(touchPath))) break;
        ::usleep(kTouchRecoveryPollMs * 1000);
    }
    if (QFileInfo::exists(QString::fromStdString(touchPath))) {
        info("[{}] 触摸设备重新探测成功：{}", reason, touchPath);
    } else {
        warn("[{}] 等待 {}ms 后触摸设备仍未出现：{}", reason, kTouchRecoveryWaitMs, touchPath);
    }
}

bool InputDaemon::Backend::_writeFileAtomic(const std::string& path, const std::string& content) {
    QSaveFile file(QString::fromStdString(path));
    // 不允许 QSaveFile 退化成“直接写目标文件”：那样截断瞬间就会暴露半写配置。
    file.setDirectWriteFallback(false);
    if (!file.open(QIODevice::WriteOnly)) {
        warn("QSaveFile 打开 {} 失败：{}", path, file.errorString().toStdString());
        return false;
    }
    const QByteArray data = QByteArray::fromStdString(content);
    if (file.write(data) != data.size()) {
        warn("QSaveFile 写入 {} 失败：{}", path, file.errorString().toStdString());
        file.cancelWriting();
        return false;
    }
    if (!file.commit()) {
        warn("QSaveFile 提交 {} 失败（bind mount 挂载点会返回 EBUSY）：{}", path, file.errorString().toStdString());
        return false;
    }
    return true;
}

bool InputDaemon::Backend::_overwriteFileInPlace(const std::string& path, const std::string& content) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        // EROFS 通常表示路径是 ro bind mount（本机型 /etc/input-event-daemon.conf），
        // 此时必须改走「写机型文件」的分支，详见 _installConfig 的注释。
        warn("open({}) 失败（原地覆写）：errno={} ({})", path, errno, std::strerror(errno));
        return false;
    }
    size_t written = 0;
    bool   ok      = true;
    while (written < content.size()) {
        const ssize_t n = ::write(fd, content.data() + written, content.size() - written);
        if (n <= 0) {
            ok = false;
            break;
        }
        written += static_cast<size_t>(n);
    }
    if (ok && ::fsync(fd) != 0) {
        // fsync 失败不致命：紧接着启动的 daemon 读的是同一份 page cache。
        warn("fsync({}) 失败", path);
    }
    ::close(fd);
    if (!ok) {
        warn("写入 {} 失败（原地覆写，已写 {} 字节）", path, written);
    }
    return ok;
}

bool InputDaemon::Backend::_waitForDaemonState(bool running, int timeoutMs) {
    for (int waited = 0; waited <= timeoutMs; waited += kDaemonPollStepMs) {
        const bool isRunning = !_daemonPids().empty();
        if (isRunning == running) {
            return true;
        }
        ::usleep(kDaemonPollStepMs * 1000);
    }
    return !_daemonPids().empty() == running;
}

std::string InputDaemon::Backend::_daemonPids() {
#ifdef PENMODS_INPUT_TEST_ROOT
    try {
        auto pids = exec("pidof input-event-daemon");
        std::lock_guard<std::mutex> lock(mMutex);
        mKnownPids = pids;
        return pids;
    } catch (const std::exception& e) {
        warn("pidof input-event-daemon 执行失败：{}", e.what());
        return {};
    }
#else
    // Linux truncates /proc/<pid>/comm to TASK_COMM_LEN - 1 (15 bytes), so
    // "input-event-daemon" (18 bytes) becomes "input-event-dae". Confirm the
    // full argv[0] basename via /proc/<pid>/cmdline to avoid false matches.
    constexpr const char* kCommPrefix = "input-event-dae";
    auto isDaemonPid = [](const std::string& pidStr) -> bool {
        std::ifstream comm("/proc/" + pidStr + "/comm");
        std::string   name;
        if (!comm.good() || !std::getline(comm, name) || name != kCommPrefix) {
            return false;
        }
        std::ifstream cmd("/proc/" + pidStr + "/cmdline", std::ios::binary);
        std::string   argv0;
        if (!cmd.good() || !std::getline(cmd, argv0, '\0')) {
            return false;
        }
        const auto slash = argv0.rfind('/');
        const auto base  = slash == std::string::npos ? argv0 : argv0.substr(slash + 1);
        return base == kDaemonName;
    };

    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (!mKnownPids.empty() && mKnownPids.find(' ') == std::string::npos && isDaemonPid(mKnownPids)) {
            return mKnownPids;
        }
    }

    // Fallback: scan /proc directly instead of spawning /bin/sh + pidof.
    std::string found;
    QDir        proc(QStringLiteral("/proc"));
    for (const auto& entry : proc.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        bool ok = false;
        entry.toInt(&ok);
        if (!ok) continue;
        const std::string pidStr = entry.toStdString();
        if (isDaemonPid(pidStr)) {
            if (!found.empty()) found += ' ';
            found += pidStr;
        }
    }
    std::lock_guard<std::mutex> lock(mMutex);
    mKnownPids = found;
    return found;
#endif
}

void InputDaemon::Backend::_logState(const char* phase, const char* reason) {
    const Config&     cfg      = _config();
    const std::string pids     = _daemonPids();
    const std::string rendered = _renderConfig(cfg);
    info(
        "[{}] phase={} screen_off={}s backlight_down={}s system_suspend={}s suspend_override={} "
        "charging={} external_power={} screen_on={} paused={} daemon_running={} daemon_pid={} "
        "config={} (model={}) content_matches={} degraded={}",
        reason,
        phase,
        mCurrent.mScreenOff,
        mCurrent.mBackLightDown,
        mCurrent.mSystemSuspend,
        mCurrent.mSystemSuspendOverride,
        mCurrent.charging,
        mCurrent.externalPower,
        mCurrent.mScreenOn,
        mCurrent.mPaused,
        !pids.empty(),
        pidsOrNone(pids),
        cfg.mPath,
        cfg.mName,
        _currentConfigContent(cfg) == rendered,
        mDegraded
    );
}

InputDaemon::Backend::Config InputDaemon::Backend::_getConfig() {
    auto pcba = exec("get_pcba_version");
    if (pcba == "Dictpen2.0_V4") {
        return {"V4", kConfigRoot + "/input-event-daemon_V4.conf", kEffectiveConfigPath, _getRawConfigure("V4")};
    }
    if (pcba == "Dictpen2.0_V0") {
        return {"V0", kConfigRoot + "/input-event-daemon_V0.conf", kEffectiveConfigPath, _getRawConfigure("V0")};
    }
    if (pcba == "Exam_V0") {
        return {"Exam", kConfigRoot + "/input-event-daemon_Exam.conf", kEffectiveConfigPath, _getRawConfigure("Exam")};
    }
    if (pcba.find("Cherry_V0") != std::string::npos) {
        return {
            "Cherry",
            kConfigRoot + "/input-event-daemon_Cherry.conf",
            kEffectiveConfigPath,
            _getRawConfigure("Cherry")
        };
    }
    if (pcba.find("Cherry-3566") != std::string::npos || pcba == "Kiwi-3566_V0") {
        return {
            "Cherry_3566",
            kConfigRoot + "/input-event-daemon_Cherry-3566.conf",
            kEffectiveConfigPath,
            _getRawConfigure("Cherry_3566")
        };
    }
    warn("Unable to find a matching input-event-daemon configuration file for this pcba({}).", pcba);
    return {
        "V0(fallback)",
        kConfigRoot + "/input-event-daemon_V0.conf",
        kEffectiveConfigPath,
        _getRawConfigure("V0")
    };
}

std::string InputDaemon::Backend::_getRawConfigure(const char* model) {
    switch (H(model)) {
    case H("Cherry"):
        return R"(
#
# /etc/input-event-daemon.conf
#

[Global]
listen = /dev/input/by-path/platform-adc-keys-event
listen = /dev/input/by-path/platform-led_control-event
listen = /dev/input/by-path/platform-ff190000.i2c-event


[Keys]
#POWER        = system_sleep_wakeup auto
#POWER         = screen_onoff switch
#POWER        = system_sleep_wakeup resume
#MUTE         = amixer -q set Master mute
#FN+VOLUMEUP  = factory_reset_cfg
#CTRL+ALT+ESC = beep

[Switches]
RADIO:0 = ifconfig wlan0 down

[Idle]
{backlight_down}s = screen_onoff backlight_down
{screen_off}s = len_onoff.sh off; screen_onoff off
{system_suspend}s = killall -9 hilink-server; system_sleep_wakeup suspend
reset = sleep 0.1;screen_onoff on; sleep 1; killall -9 system_sleep_wakeup
)";
    case H("Cherry_3566"):
        return R"(#
# /etc/input-event-daemon.conf
#

[Global]
listen = /dev/input/by-path/platform-adc-keys-event
listen = /dev/input/by-path/platform-led_control-event
listen = /dev/input/by-path/platform-fe5a0000.i2c-event

[Keys]
#POWER        = system_sleep_wakeup auto
#POWER         = screen_onoff switch
#POWER        = system_sleep_wakeup resume
#MUTE         = amixer -q set Master mute
#FN+VOLUMEUP  = factory_reset_cfg
#CTRL+ALT+ESC = beep

[Switches]
RADIO:0 = ifconfig wlan0 down

[Idle]
{backlight_down}s = screen_onoff backlight_down
{screen_off}s = len_onoff.sh off; screen_onoff off
{system_suspend}s = killall -9 hilink-server; system_sleep_wakeup suspend
reset = sleep 0.1; screen_onoff on; system_post_wakeup; sleep 1; killall -9 system_sleep_wakeup
)";
    case H("V4"):
        return R"(
#
# /etc/input-event-daemon.conf
#

[Global]
listen = /dev/input/by-path/platform-adc-keys-event
listen = /dev/input/by-path/platform-led_control-event
listen = /dev/input/by-path/platform-ff190000.i2c-event

[Keys]
#POWER        = system_sleep_wakeup auto
#POWER         = screen_onoff switch
#POWER        = system_sleep_wakeup resume
#MUTE         = amixer -q set Master mute
#FN+VOLUMEUP  = factory_reset_cfg
#CTRL+ALT+ESC = beep

[Switches]
RADIO:0 = ifconfig wlan0 down

[Idle]
{backlight_down}s = screen_onoff backlight_down
{screen_off}s = len_onoff.sh off; screen_onoff off
{system_suspend}s = killall -9 hilink-server; system_sleep_wakeup suspend
reset = screen_onoff on; sleep 1; killall -9 system_sleep_wakeup
)";
    case H("Exam"):
        return R"(
#
# /etc/input-event-daemon.conf
#

[Global]
listen = /dev/input/by-path/platform-adc-keys-event
listen = /dev/input/by-path/platform-led_control-event
listen = /dev/input/by-path/platform-ff190000.i2c-event

[Keys]
#POWER        = system_sleep_wakeup auto
#POWER         = screen_onoff switch
#POWER        = system_sleep_wakeup resume
#MUTE         = amixer -q set Master mute
#FN+VOLUMEUP  = factory_reset_cfg
#CTRL+ALT+ESC = beep

[Switches]
RADIO:0 = ifconfig wlan0 down

[Idle]
{backlight_down}s = screen_onoff backlight_down
{screen_off}s = len_onoff.sh off; screen_onoff off
{system_suspend}s = killall -9 hilink-server; system_sleep_wakeup suspend
reset = sleep 0.1; screen_onoff on; system_post_wakeup; sleep 1; killall -9 system_sleep_wakeup
)";
    case H("V0"):
    default:
        return R"(#
# /etc/input-event-daemon.conf
#

[Global]
listen = /dev/input/event1
listen = /dev/input/event2
listen = /dev/input/event3

[Keys]
#POWER        = system_sleep_wakeup auto
#POWER         = screen_onoff switch
#POWER        = system_sleep_wakeup resume
#MUTE         = amixer -q set Master mute
#FN+VOLUMEUP  = factory_reset_cfg
#CTRL+ALT+ESC = beep

[Switches]
RADIO:0 = ifconfig wlan0 down

[Idle]
{backlight_down}s = screen_onoff backlight_down
{screen_off}s = len_onoff.sh off; screen_onoff off
{system_suspend}s = system_sleep_wakeup suspend
reset = screen_onoff on; sleep 1; killall -9 system_sleep_wakeup
)";
    }
}

} // namespace mod
