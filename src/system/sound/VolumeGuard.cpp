// SPDX-License-Identifier: GPL-3.0-only
#include "system/sound/VolumeGuard.h"

#include "base/Hook.h"
#include "base/YPointer.h"
#include "common/Event.h"
#include "mod/Config.h"
#include "system/input/ScreenManager.h"
#include <QFile>
#include <QProcess>
#include <QQmlContext>
#include <QRegularExpression>
#include <QTimer>
#include <algorithm>
#include <chrono>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/stat.h>

namespace mod {
namespace {
constexpr const char* kKeys[]                = {"speaker", "analog_headphone", "usb_headphone", "bluetooth"};
constexpr const char* kVolumeKeys[]          = {"spk-volume", "hp-volume", "dig_hp_volume", "bt-volume"};
constexpr int         kPollIntervalMs        = 5000;
constexpr qint64      kMeasurementFreshMs    = 7500;

qint64 monotonicMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

bool sysfsDirExists(const char* path) {
    struct stat st{};
    return ::stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

bool readGpio63Low(bool& readable) {
    std::ifstream in("/sys/kernel/debug/gpio");
    if (!in.good()) {
        readable = false;
        return false;
    }
    readable = true;
    std::string line;
    while (std::getline(in, line)) {
        if (line.find("gpio-63 ") == std::string::npos) continue;
        std::istringstream iss(line);
        std::string        tok;
        for (int i = 1; i <= 6 && (iss >> tok); ++i) {
            if (i == 6) return tok == "lo";
        }
        return false;
    }
    return false;
}

bool readBleClientMode(bool& readable) {
    std::ifstream in("/data/cfg/sys_config.conf");
    if (!in.good()) {
        readable = false;
        return false;
    }
    readable = true;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line == "ble=client") return true;
    }
    return false;
}

int mixerPercent(int output, const QString& text) {
    int minimum = 0;
    int maximum = 127;
    if (output == 3) {
        static const QRegularExpression channel(QStringLiteral("(?:Front (?:Left|Right)|Mono): Playback (\\d+)"));
        auto                            matches = channel.globalMatch(text);
        int                             loudest = -1;
        while (matches.hasNext()) loudest = std::max(loudest, matches.next().captured(1).toInt());
        if (loudest < 0 || loudest > maximum) return -1;
        return (loudest * 100 + maximum / 2) / maximum;
    }
    static const QRegularExpression rangeRe(QStringLiteral("min=(-?\\d+),max=(-?\\d+)"));
    static const QRegularExpression channelsRe(QStringLiteral(": values=([0-9, -]+)"));
    const auto                      range    = rangeRe.match(text);
    const auto                      channels = channelsRe.match(text);
    if (!range.hasMatch() || !channels.hasMatch()) return -1;
    minimum = range.captured(1).toInt();
    maximum = range.captured(2).toInt();
    if (maximum <= minimum) return -1;
    int loudest = minimum;
    for (const auto& channel : channels.captured(1).split(',')) {
        bool      ok    = false;
        const int value = channel.trimmed().toInt(&ok);
        if (!ok || value < minimum || value > maximum) return -1;
        loudest = std::max(loudest, value);
    }
    return static_cast<int>((qint64(loudest - minimum) * 100 + (maximum - minimum) / 2) / (maximum - minimum));
}
} // namespace

VolumeGuard::VolumeGuard() {
    const auto cfg = Config::getInstance().read("volume_guard");
    if (cfg.is_object()) {
        if (cfg.contains("enabled") && cfg["enabled"].is_boolean()) mEnabled = cfg["enabled"].get<bool>();
        for (int i = 0; i < 4; ++i) {
            if (cfg.contains(kKeys[i]) && cfg[kKeys[i]].is_number_integer())
                mLimits[i] = std::clamp(cfg[kKeys[i]].get<int>(), 0, 100);
        }
    }
    mRefreshTimer.setSingleShot(true);
    connect(&mRefreshTimer, &QTimer::timeout, this, &VolumeGuard::refresh);
    connect(&Event::getInstance(), &Event::beforeUiInitialization, this, [this](QQuickView&, QQmlContext* context) {
        context->setContextProperty("volumeGuard", this);
        connect(
            &ScreenManager::getInstance(),
            &ScreenManager::screenStatusChanged,
            this,
            [this](bool on) {
                mScreenOn = on;
                if (on && mReady) {
                    refreshBtConnectionAsync();
                    scheduleRefresh(100);
                } else {
                    mRefreshTimer.stop();
                }
            },
            Qt::UniqueConnection
        );
    });
    connect(&Event::getInstance(), &Event::uiCompleted, this, [this]() {
        mReady    = true;
        mScreenOn = ScreenManager::getInstance().isScreenOn();
        refreshBtConnectionAsync();
        refresh();
    });
}

int VolumeGuard::detectRoute() const {
    if (sysfsDirExists("/sys/class/sound/card1")) return 2;
    bool       gpioReadable = false;
    const bool hpLow        = readGpio63Low(gpioReadable);
    if (hpLow) return 1;
    bool       cfgReadable = false;
    const bool bleClient   = readBleClientMode(cfgReadable);
    if (bleClient && mBtAudioConnected.load(std::memory_order_acquire)) return 3;
    if (gpioReadable && cfgReadable) return 0;
    return -1;
}

void VolumeGuard::setBtAudioConnected(bool connected) {
    if (mBtAudioConnected.exchange(connected, std::memory_order_acq_rel) != connected && mReady) {
        scheduleRefresh(50);
    }
}

void VolumeGuard::refreshBtConnectionAsync() {
    bool cfgReadable = false;
    if (!readBleClientMode(cfgReadable)) {
        mBtAudioConnected.store(false, std::memory_order_release);
        return;
    }
    auto* proc = new QProcess(this);
    connect(
        proc,
        QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
        this,
        [this, proc](int code, QProcess::ExitStatus status) {
            const bool connected = (code == 0 && status == QProcess::NormalExit)
                                && proc->readAllStandardOutput().contains("ACL");
            mBtAudioConnected.store(connected, std::memory_order_release);
            proc->deleteLater();
        }
    );
    connect(proc, &QProcess::errorOccurred, this, [proc](QProcess::ProcessError err) {
        if (err == QProcess::FailedToStart) proc->deleteLater();
    });
    proc->start(QStringLiteral("hcitool"), {QStringLiteral("con")});
}

void VolumeGuard::scheduleRefresh(int delayMs) {
    if (!mReady || !mScreenOn) return;
    if (mRefreshTimer.isActive() && mRefreshTimer.remainingTime() <= delayMs) return;
    mRefreshTimer.start(delayMs);
}

int VolumeGuard::parseOutput(const QString& output) {
    const auto name = output.trimmed();
    if (name == "spk") return 0;
    if (name == "hp") return 1;
    if (name == "dig_hp") return 2;
    if (name == "bt") return 3;
    return -1;
}

int VolumeGuard::limit(int output) const {
    if (output >= 0 && output < 4) return mLimits[output].load();
    // Unknown routes use the strictest configured limit until detection succeeds.
    int result = 100;
    for (const auto& value : mLimits) result = std::min(result, value.load());
    return result;
}
int VolumeGuard::currentLimit() const { return enabled() ? limit(currentOutput()) : 100; }
int VolumeGuard::clamp(int value, int output) const { return std::clamp(value, 0, enabled() ? limit(output) : 100); }
QString VolumeGuard::outputName() const {
    const QStringList names{"内置扬声器", "Type-C 模拟耳机", "USB / Type-C 数字耳机", "蓝牙音频"};
    const int         output = currentOutput();
    return output >= 0 && output < 4 ? names[output] : QStringLiteral("检测中 / 未知输出");
}
void VolumeGuard::save() {
    json cfg = {
        {"enabled", enabled()}
    };
    for (int i = 0; i < 4; ++i) cfg[kKeys[i]] = limit(i);
    Config::getInstance().write("volume_guard", cfg);
    emit settingsChanged();
    emit outputChanged();
    enforce();
}
void VolumeGuard::setEnabled(bool value) {
    if (mEnabled.exchange(value) != value) save();
}
void VolumeGuard::setLimit(int output, int value) {
    if (output < 0 || output >= 4) return;
    value = std::clamp(value, 0, 100);
    if (mLimits[output].exchange(value) != value) save();
}

void VolumeGuard::refresh() {
    if (mRefreshInFlight || !mReady) return;
    const qint64 started = monotonicMs();
    const int    output  = detectRoute();
    if (mOutput.exchange(output) != output) {
        mMeasured = -1;
        if (output != 2) mDigHpControl.clear();
        emit outputChanged();
        if (output >= 0) emit routeChanged();
        spdlog::info("VolumeGuard: output={}, limit={}", output, currentLimit());
    }
    if (output < 0) {
        if (mScreenOn) scheduleRefresh(kPollIntervalMs);
        return;
    }

    QStringList args;
    if (output == 3) {
        args << QStringLiteral("-Dbluealsa") << QStringLiteral("scontents");
    } else if (output == 1) {
        args << QStringLiteral("cget") << QStringLiteral("name=MasterAHP Volume");
    } else if (output == 0) {
        args << QStringLiteral("cget") << QStringLiteral("name=Master Playback Volume");
    } else if (output == 2) {
        if (mDigHpControl.isEmpty()) {
            mRefreshInFlight = true;
            auto* ctrlProc   = new QProcess(this);
            auto* timeout    = new QTimer(ctrlProc);
            timeout->setSingleShot(true);
            connect(timeout, &QTimer::timeout, ctrlProc, &QProcess::kill);
            connect(
                ctrlProc,
                QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
                this,
                [this, ctrlProc](int code, QProcess::ExitStatus status) {
                    mRefreshInFlight = false;
                    if (code == 0 && status == QProcess::NormalExit) {
                        for (const auto& line : QString::fromUtf8(ctrlProc->readAllStandardOutput()).split('\n')) {
                            if (line.contains(QLatin1String("Playback Volume"))) {
                                mDigHpControl = line.section(',', 0, 0).trimmed();
                                break;
                            }
                        }
                    }
                    ctrlProc->deleteLater();
                    if (!mDigHpControl.isEmpty()) {
                        refresh();
                    } else if (mScreenOn) {
                        scheduleRefresh(kPollIntervalMs);
                    }
                }
            );
            connect(ctrlProc, &QProcess::errorOccurred, this, [this, ctrlProc](QProcess::ProcessError err) {
                if (err == QProcess::FailedToStart) {
                    mRefreshInFlight = false;
                    ctrlProc->deleteLater();
                    if (mScreenOn) scheduleRefresh(kPollIntervalMs);
                }
            });
            ctrlProc->start(QStringLiteral("amixer"), {QStringLiteral("-c1"), QStringLiteral("controls")});
            timeout->start(2000);
            return;
        }
        args << QStringLiteral("-c1") << QStringLiteral("cget") << mDigHpControl;
    }

    mRefreshInFlight = true;
    auto* process    = new QProcess(this);
    auto* timeout    = new QTimer(process);
    timeout->setSingleShot(true);
    connect(timeout, &QTimer::timeout, process, &QProcess::kill);
    const auto finish = [this, process]() {
        mRefreshInFlight = false;
        process->deleteLater();
        if (mScreenOn) scheduleRefresh(kPollIntervalMs);
    };
    connect(
        process,
        QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
        this,
        [this, process, finish, started, output](int code, QProcess::ExitStatus status) {
            if (code == 0 && status == QProcess::NormalExit && started > mLastWrite.load()
                && monotonicMs() - mLastWrite.load() > 700) {
                const auto text = QString::fromUtf8(process->readAllStandardOutput());
                synchronize(mixerPercent(output, text));
                enforce();
            }
            finish();
        }
    );
    connect(process, &QProcess::errorOccurred, this, [finish](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) finish();
    });
    process->start(QStringLiteral("amixer"), args);
    timeout->start(2000);
}

void VolumeGuard::noteVolumeWrite() {
    mLastWrite = monotonicMs();
    mMeasured  = -1;
}

int VolumeGuard::measuredVolume() const {
    return monotonicMs() - mLastMeasurement.load() < kMeasurementFreshMs ? mMeasured.load() : -1;
}

void VolumeGuard::synchronize(int measured) {
    if (measured < 0) {
        mMeasured = -1;
        return;
    }
    mMeasured        = measured;
    mLastMeasurement = monotonicMs();
    if (measured > currentLimit()) return; // enforce() must lower the mixer first.
    auto* setting = YPointer<YSettingManager>::getInstance();
    if (!setting) return;
    const int displayed = PEN_CALL(int, "_ZN15YSettingManager9spkVolumeEv", void*)(setting);
    // Refresh through the host's read/notify API: no setter, mixer write, or
    // flash write. The get_spk_volume hook supplies this measured value.
    if (displayed != measured) PEN_CALL(void, "_ZN15YSettingManager18updateVolumeAndLcdEv", void*)(setting);
}

void VolumeGuard::enforce() {
    const int output = currentOutput();
    if (!mReady || !enabled() || output < 0) return;
    int volume = measuredVolume();
    // Fall back to the vendor's saved value only when the mixer is unavailable.
    if (volume < 0) {
        QFile file("/data/cfg/sys_config.conf");
        if (!file.open(QIODevice::ReadOnly)) return;
        for (const auto& line : file.readAll().split('\n')) {
            const auto parts = line.trimmed().split('=');
            if (parts.size() != 2 || parts[0] != kVolumeKeys[output]) continue;
            bool      ok    = false;
            const int saved = parts[1].toInt(&ok);
            if (ok && saved >= 0 && saved <= 100) volume = saved;
            break;
        }
    }
    const int cap = currentLimit();
    if (volume <= cap) return;
    auto* setting = YPointer<YSettingManager>::getInstance();
    if (!setting) return;
    PEN_CALL(void, "_ZN15YSettingManager12setSpkVolumeEi", void*, int)(setting, cap);
    // The setting setter returns early if its cached value already equals cap.
    PEN_CALL(void, "_ZN14YDeviceManager12setSpkVolumeEi", void*, int)
    (PEN_CALL(void*, "_ZN10YSingletonI14YDeviceManagerE8instanceEv")(), cap);
    spdlog::info("VolumeGuard: reduced output={} volume={} to {}", output, volume, cap);
}
} // namespace mod

PEN_HOOK(void, _ZN15YSettingManager12setSpkVolumeEi, void* self, int value) {
    auto& guard = mod::VolumeGuard::getInstance();
    guard.noteVolumeWrite();
    origin(self, guard.clamp(value, guard.currentOutput()));
}

// YDeviceManager applies volume on a worker. Detect again at the final write so a
// queued request cannot carry a speaker limit into headphones after a hotplug.
PEN_HOOK(int, set_spk_volume, int value) {
    auto&     guard  = mod::VolumeGuard::getInstance();
    const int output = guard.detectRoute();
    guard.noteVolumeWrite();
    const int result = origin(guard.clamp(value, output));
    guard.noteVolumeWrite();
    return result;
}

PEN_HOOK(int, get_spk_volume, int* value) {
    const int measured = mod::VolumeGuard::getInstance().measuredVolume();
    if (value && measured >= 0) {
        *value = measured;
        return 0;
    }
    return origin(value);
}
