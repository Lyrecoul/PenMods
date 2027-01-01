// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "system/battery/PerformanceMode.h"

#include <QDebug>
#include <QFile>
#include <QFileInfo>

#include <unistd.h>

namespace mod {
namespace {

bool supportedDevice() {
#if defined(PL_BUILD_YDP02X) && !defined(PL_QEMU)
    QFile compatible("/proc/device-tree/compatible");
    return geteuid() == 0 && compatible.open(QIODevice::ReadOnly)
        && compatible.readAll().split('\0').contains("rockchip,rk3326")
        && QFileInfo("/sys/devices/system/cpu/cpufreq/policy0/scaling_min_freq").isWritable()
        && QFileInfo("/sys/class/devfreq/ff400000.gpu/min_freq").isWritable()
        && QFileInfo("/sys/class/drm/card0-DPI-1/dpms").isReadable();
#else
    return false;
#endif
}

// Run once per activation, never once per touch. BusyBox ash supports timed
// read and all operations below are shell builtins. No init script, temporary
// files or rootfs remount. Only fixed mode names cross the pipe.
constexpr auto kWorker = R"SH(
cpu=/sys/devices/system/cpu/cpufreq/policy0
gpu=/sys/class/devfreq/ff400000.gpu
thermal=/sys/class/thermal/thermal_zone
cmin=$cpu/scaling_min_freq
gmin=$gpu/min_freq

number() {
    read -r n <"$1" || return 1
    case "$n" in ''|*[!0-9]*|???????????*) return 1;; esac
}
matches() {
    read -r value <"$1" && [ "$value" = "$2" ]
}
available() {
    read -r list <"$1" || return 1
    shift
    for freq do
        case " $list " in *" $freq "*) ;; *) return 1;; esac
    done
}

read -r cpu_governor <"$cpu/scaling_governor" || exit 1
case "$cpu_governor" in
    interactive|ondemand) ;;
    *) exit 1 ;;
esac

# Use actual OPPs without exceeding the original boost target for each mode.
read -r frequencies <"$cpu/scaling_available_frequencies" || exit 1
cpu_display=0
cpu_touch=0
cpu_scan=0
set -f
for freq in $frequencies; do
    case "$freq" in *[!0-9]*|???????????*) exit 1;; esac
    if [ "$freq" -le 816000 ] && [ "$freq" -gt "$cpu_display" ]; then cpu_display=$freq; fi
    if [ "$freq" -le 1200000 ] && [ "$freq" -gt "$cpu_touch" ]; then cpu_touch=$freq; fi
    if [ "$freq" -le 1296000 ] && [ "$freq" -gt "$cpu_scan" ]; then cpu_scan=$freq; fi
done

available "$gpu/available_frequencies" 400000000 520000000 || exit 1
matches "$thermal"0/type soc-thermal && matches "$thermal"1/type gpu-thermal &&
    matches "$thermal"2/type battery || exit 1
number "$cmin" && [ "$n" -gt 0 ] && [ "$n" -lt "$cpu_display" ] || exit 1
base_c=$n
number "$gmin" && [ "$n" -lt 400000000 ] || exit 1
base_g=$n
last_c=$base_c
last_g=$base_g

# Recheck ownership before each write, including rollback. Leave a newer
# governor/tool's value alone if it changed either limit behind our back.
restore() {
    if [ "$last_c" != "$base_c" ] && matches "$cmin" "$last_c"; then
        printf '%s\n' "$base_c" >"$cmin"
    fi
    if [ "$last_g" != "$base_g" ] && matches "$gmin" "$last_g"; then
        printf '%s\n' "$base_g" >"$gmin"
    fi
}
trap restore EXIT
trap 'exit 1' HUP INT TERM PIPE
apply() {
    matches "$cmin" "$last_c" && matches "$gmin" "$last_g" || return 1
    if [ "$1" != "$last_c" ]; then
        printf '%s\n' "$1" >"$cmin" || return 1
        last_c=$1
        matches "$cmin" "$last_c" || return 1
    fi
    if [ "$2" != "$last_g" ]; then
        matches "$gmin" "$last_g" && printf '%s\n' "$2" >"$gmin" || return 1
        last_g=$2
        matches "$gmin" "$last_g" || return 1
    fi
}

hot=0
low=0
check_power() {
    number "$thermal"0/temp && [ "$n" -gt 0 ] || return 1
    peak=$n
    number "$thermal"1/temp && [ "$n" -gt 0 ] || return 1
    if [ "$n" -gt "$peak" ]; then peak=$n; fi
    number "$thermal"2/temp && [ "$n" -gt 0 ] || return 1
    if [ "$peak" -ge 61000 ] || [ "$n" -ge 42000 ]; then hot=1
    elif [ "$peak" -lt 55000 ] && [ "$n" -lt 39000 ]; then hot=0; fi
    number /sys/class/power_supply/battery/capacity && [ "$n" -le 100 ] || return 1
    if [ "$n" -le 12 ]; then low=1
    elif [ "$n" -ge 16 ]; then low=0; fi
}

previous=
while :; do
    if [ "$previous" = sleep ]; then
        read -r mode || exit 0
    elif ! read -r -t 3 mode; then
        # A blocked UI stops renewing the boost. EOF also takes this path,
        # but the second read then returns immediately.
        apply "$base_c" "$base_g" || exit 1
        read -r mode || exit 0
    fi
    state=ready
    case "$mode" in
        sleep) state=sleep ;;
        display) c=$cpu_display; g=400000000 ;;
        touch)   c=$cpu_touch;   g=520000000 ;;
        scan)    c=$cpu_scan;    g=400000000 ;;
        *) exit 1 ;;
    esac
    if [ "$mode" != sleep ]; then
        matches "$cpu/scaling_governor" "$cpu_governor" && matches "$gpu/governor" simple_ondemand || exit 1
        check_power || exit 1
        if [ -e /tmp/screen_status ] || ! matches /sys/class/drm/card0-DPI-1/dpms On; then state=dark
        elif [ "$hot" = 1 ]; then state=hot
        elif [ "$low" = 1 ]; then state=low
        else
            number "$cpu/scaling_max_freq" || exit 1
            if [ "$n" -lt "$c" ]; then state=limited; fi
            number "$gpu/max_freq" || exit 1
            if [ "$n" -gt 0 ] && [ "$n" -lt "$g" ]; then state=limited; fi
        fi
    fi
    if [ "$state" != ready ]; then c=$base_c; g=$base_g; fi
    apply "$c" "$g" || exit 1
    if [ "$state" != "$previous" ]; then
        printf '%s\n' "$state"
        previous=$state
    fi
done
)SH";

} // namespace

PerformanceMode::PerformanceMode() : mSupported(supportedDevice()) {
    mHeartbeat.setInterval(1000);
    mTouch.setSingleShot(true);
    mScan.setSingleShot(true);
    for (auto* timer : {&mHeartbeat, &mTouch, &mScan})
        connect(timer, &QTimer::timeout, this, &PerformanceMode::sendMode);

    connect(&mWorker, &QProcess::started, this, &PerformanceMode::sendMode);
    connect(&mWorker, &QProcess::readyReadStandardOutput, this, [this] {
        while (mWorker.canReadLine()) {
            const auto state = mWorker.readLine().trimmed();
            if (mStopping) continue;
            if (state == "hot") setNotice(QStringLiteral("温度较高，降温后自动恢复。"));
            else if (state == "low") setNotice(QStringLiteral("电量过低，充至 16% 后自动恢复。"));
            else if (state == "limited") setNotice(QStringLiteral("系统正在限频，已暂停提速。"));
            else setNotice({});
        }
    });
    connect(&mWorker, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) {
            mStopping = false;
            if (mEnabled) onFailure();
        }
    });
    connect(&mWorker, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this, [this](int code, auto) {
        const bool stopped = mStopping;
        mStopping          = false;
        if (!mEnabled) {
            if (code != 0) setNotice(QStringLiteral("调频状态已改变，请检查系统设置。"));
            return;
        }
        if (code != 0 || !stopped) onFailure();
        else start(); // enabled again while the previous child was restoring
    });
}

PerformanceMode::~PerformanceMode() {
    setEnabled(false);
    if (mWorker.state() != QProcess::NotRunning) mWorker.waitForFinished(1000);
}

void PerformanceMode::setNotice(const QString& notice) {
    if (mNotice == notice) return;
    mNotice = notice;
    emit noticeChanged();
}

void PerformanceMode::onFailure() {
    qWarning() << "PerformanceMode: worker stopped" << mWorker.readAllStandardError().trimmed();
    setEnabled(false);
    setNotice(QStringLiteral("调频不可用或已由其他程序接管，未启用。"));
    emit failed();
}

void PerformanceMode::setEnabled(bool enabled) {
    if (enabled == mEnabled || !mSupported) return;
    mEnabled = enabled;
    setNotice({});
    if (enabled) {
        if (!mStopping) start();
    } else {
        mHeartbeat.stop();
        mTouch.stop();
        mScan.stop();
        if (mWorker.state() != QProcess::NotRunning) {
            mStopping = true;
            mWorker.closeWriteChannel();
        }
    }
}

void PerformanceMode::start() {
    if (mScreenOn) mHeartbeat.start();
    mWorker.setEnvironment({QStringLiteral("PATH=/sbin:/bin:/usr/sbin:/usr/bin")});
    mWorker.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QString::fromLatin1(kWorker)});
}

void PerformanceMode::screenChanged(bool on) {
    mScreenOn = on;
    if (!mEnabled) return;
    if (on) mHeartbeat.start();
    else {
        mHeartbeat.stop();
        mTouch.stop();
        mScan.stop();
    }
    sendMode();
}

void PerformanceMode::interaction() {
    if (!mEnabled || !mScreenOn) return;
    const bool first = !mTouch.isActive();
    mTouch.start(720);
    if (first && !mScan.isActive()) sendMode();
}

void PerformanceMode::scanStarted() {
    if (!mEnabled || !mScreenOn) return;
    mScan.start(15000); // Some cancelled gestures never send ocrStopped.
    sendMode();
}

void PerformanceMode::scanStopped() {
    if (mScan.isActive()) mScan.start(350);
}

void PerformanceMode::sendMode() {
    if (mStopping || !mEnabled || mWorker.state() != QProcess::Running) return;
    mWorker.write(!mScreenOn ? "sleep\n" : mScan.isActive() ? "scan\n" : mTouch.isActive() ? "touch\n" : "display\n");
}

} // namespace mod
