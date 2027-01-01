// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "system/battery/BatteryInfo.h"
#include "system/input/InputDaemon.h"
#include "system/input/ScreenManager.h"

#include "base/Hook.h"
#include "common/Event.h"

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QQmlContext>

#include <algorithm>
#include <cstdlib>

#if PL_BUILD_YDP02X
constexpr auto DESIGN_BATTERY_FULL = 1000.0;
#else
constexpr auto DESIGN_BATTERY_FULL = 1000.0;
#endif

namespace mod {

namespace {

// ── 返工需求 10：充电判定的 sysfs 节点与节奏 ──
//
// 实测（用户设备，双 C 线充电中）：battery/status=Discharging、所有 power_supply 的
// online=0，但 battery/current_now=+335/+399mA、电量百分比在涨。也就是说这类场景里
// status 与 online 全是错的，唯一能用的快速信号是电流符号（以及更细的 charge_counter）。
constexpr auto kPowerSupplyDir       = "/sys/class/power_supply";
constexpr auto kBatteryBase          = "/sys/class/power_supply/battery";
constexpr auto kBatteryStatus        = "/sys/class/power_supply/battery/status";
constexpr auto kBatteryCapacity      = "/sys/class/power_supply/battery/capacity";
constexpr auto kBatteryCurrent       = "/sys/class/power_supply/battery/current_now";
constexpr auto kBatteryVoltage       = "/sys/class/power_supply/battery/voltage_now";
constexpr auto kBatteryChargeCounter = "/sys/class/power_supply/battery/charge_counter";
constexpr auto kBatteryChargeNow     = "/sys/class/power_supply/battery/charge_now";
constexpr auto kBatteryPowerNow      = "/sys/class/power_supply/battery/power_now";
constexpr auto kBatteryChargeFull    = "/sys/class/power_supply/battery/charge_full";

/// 轮询周期：2s → 1s。原厂充电状态读取只是一次内核/驱动调用，缩短周期让图标跟手。
constexpr int kPollIntervalMs = 1000;
/// 去抖：充电方向 2s → 1s（强证据直接生效），不充电方向 8s → 3s（拔线 3~5s 内必须熄灭）。
constexpr qint64 kOnDebounceMs  = 1000;
constexpr qint64 kOffDebounceMs = 3000;
/// capacity 趋势证据的保鲜期（capacity 只有 1% 分辨率，慢）。
constexpr qint64 kCapacityHoldMs = 240 * 1000;
/// 充电"保持"窗口：最近一次充电证据之后这么久内，没有明确放电证据就不熄灭图标，
/// 避免双 C 线电流采样偶尔跌破阈值时图标闪。窗口远小于拔线后放电证据出现的时间。
constexpr qint64 kEvidenceHoldMs = 45000;
/// 电流检测门限（mA）：|current_now| 低于它视为静默/毛刺，不参与方向判定。
/// 部分固件在 offline=0、status=Discharging 时只剩 +80mA 量级的真实充电电流，
/// 若沿用 100mA 会漏判；50mA 覆盖该场景，同时把 ±十几 mA 的采样噪声挡在外面。
constexpr long kCurrentDetectMa = 50;
/// 放电方向的"明确"门限（mA）：低于它的负向采样不单独当作拔线证据（避免噪声误灭）。
/// 充电方向不受它限制：+50~99mA 的有效充电电流也要在单个轮询周期内点亮。
constexpr long kCurrentStrongMa = 100;
/// 符号自校准门限（mA）：必须有明显电流，current_now 的正负约定才有区分度。
/// 与检测门限独立：检测可以接受小电流，校准不能被小电流噪声带反。
constexpr long kCurrentCalibrationMa = 150;
/// 连续同号采样数（3 × 2s ≈ 6s）—— 满足时作为"稳定"证据（也用于保持/翻转换向）。
constexpr int kStableSamples = 3;
/// 采样保留窗口（趋势计算用）。
constexpr qint64 kSampleKeepMs = 60 * 1000;
/// 心跳日志周期：设备上 grep applog 能看到当前判定与原始节点。
constexpr qint64 kHeartbeatMs = 60 * 1000;

QString readNode(const char* path) { return QString::fromStdString(readFileNoLast(path)).trimmed(); }

/// 设备原生的充电状态接口（RKSDK 的 get_battery_info）。返回 true 表示拿到了原生判定。
/// 这是主依据；双 C 线等原厂接口不更新的固件才回落到 sysfs 电流符号。
bool readNativeCharging(bool& charging) {
    using GetBatteryInfo = int64_t (*)(int&, bool&);
    static const auto fn  = reinterpret_cast<GetBatteryInfo>(PEN_SYM("get_battery_info"));
    if (!fn) return false;
    int        capacity = 0;
    bool       value    = false;
    if (fn(capacity, value) != 0) return false;
    charging = value;
    return true;
}

/// 读一个 sysfs 数值节点；文件不存在 / 内容非法时返回 false（不覆盖 out）。
bool readLong(const char* path, long& out) {
    const auto raw = readNode(path);
    if (raw.isEmpty()) return false;
    bool ok = false;
    long v  = raw.toLong(&ok);
    if (!ok) return false;
    out = v;
    return true;
}

bool readInt(const char* path, int& out) {
    const auto raw = readNode(path);
    if (raw.isEmpty()) return false;
    bool ok = false;
    int  v  = raw.toInt(&ok);
    if (!ok) return false;
    out = v;
    return true;
}

/// 从按时间递增的采样里取"年龄落在 [minAgeMs, maxAgeMs] 内最旧"的那一条，用于算趋势。
/// 从新到旧遍历：太新的跳过，太旧（比窗口上限还旧）之后的都更旧，直接结束。
template <typename T>
const T* oldestSampleInWindow(const QVector<T>& samples, qint64 now, qint64 minAgeMs, qint64 maxAgeMs) {
    const T* best = nullptr;
    for (int i = samples.size() - 1; i >= 0; --i) {
        const qint64 age = now - samples.at(i).ms;
        if (age < minAgeMs) continue;
        if (age > maxAgeMs) break;
        best = &samples.at(i);
    }
    return best;
}

} // namespace

BatteryInfo::BatteryInfo() {

    mCfg = Config::getInstance().read(mClassName);

    mAutoSuspendDuration = mCfg["suspend_duration"];

    // 电池能力探测（启动时一次）：决定用哪个 counter 节点、日志里打印哪些节点存在。
    mHasStatus     = QFileInfo::exists(kBatteryStatus);
    mHasCapacity   = QFileInfo::exists(kBatteryCapacity);
    mHasCurrent    = QFileInfo::exists(kBatteryCurrent);
    mHasVoltage    = QFileInfo::exists(kBatteryVoltage);
    mHasPower      = QFileInfo::exists(kBatteryPowerNow);
    mHasChargeFull = QFileInfo::exists(kBatteryChargeFull);
    mCounterPath   = QFileInfo::exists(kBatteryChargeCounter)
                       ? QString(kBatteryChargeCounter)
                       : (QFileInfo::exists(kBatteryChargeNow) ? QString(kBatteryChargeNow) : QString());
    mHasCounter    = !mCounterPath.isEmpty();
    if (mHasChargeFull) {
        long full = 0;
        if (readLong(kBatteryChargeFull, full) && full > 0) mChargeFullUah = full;
    }

    _discoverSupplies();
    mChargeTimer.setInterval(kPollIntervalMs);
    connect(&mChargeTimer, &QTimer::timeout, this, &BatteryInfo::_refreshCharging);

    connect(&mPerformance, &PerformanceMode::noticeChanged, this, &BatteryInfo::performanceNoticeChanged);
    connect(&mPerformance, &PerformanceMode::failed, this, [this] { setPerformanceMode(false); });
    connect(&Event::getInstance(), &Event::uiCompleted, this, [this] {
        if (!performanceSupported()) return;
        auto& screen = ScreenManager::getInstance();
        connect(&screen, &ScreenManager::screenStatusChanged, &mPerformance, &PerformanceMode::screenChanged);
        connect(&screen, &ScreenManager::userInteraction, &mPerformance, &PerformanceMode::interaction);
        connect(&Event::getInstance(), &Event::ocrStarted, &mPerformance, &PerformanceMode::scanStarted);
        connect(&Event::getInstance(), &Event::ocrStopped, &mPerformance, &PerformanceMode::scanStopped);
        mPerformance.screenChanged(screen.isScreenOn());
        if (mCfg["performance_mode"] == 1) {
            mPerformance.setEnabled(true);
            emit performanceModeChanged();
        }
    });

    connect(&Event::getInstance(), &Event::beforeUiInitialization, [this](QQuickView& view, QQmlContext* context) {
        context->setContextProperty("batteryInfo", this);
        // 返工需求 10：UI 初始化前先算一次判定（QCoreApplication 此时已存在），QML 首帧读到的
        // 就是正确图标状态；随后开始 2s 轮询。
        _refreshCharging();
        mChargeTimer.start();
    });
    connect(&Event::getInstance(), &Event::beforeUiInitialization, this, [this](QQuickView&, QQmlContext*) {
        connect(
            &ScreenManager::getInstance(),
            &ScreenManager::screenStatusChanged,
            this,
            [this](bool on) {
                if (on) {
                    _refreshCharging();
                    if (!mChargeTimer.isActive()) mChargeTimer.start();
                } else {
                    mChargeTimer.stop();
                }
            },
            Qt::UniqueConnection
        );
    });
}

void BatteryInfo::setPerformanceMode(bool enabled) {
    if (!performanceSupported()) return;
    auto next                = mCfg;
    next["performance_mode"] = enabled ? 1 : 0;
    if (!Config::getInstance().write(mClassName, next)) {
        showToast("性能模式保存失败", "#E9900C");
        emit performanceModeChanged();
        return;
    }
    mCfg = std::move(next);
    mPerformance.setEnabled(enabled);
    emit performanceModeChanged();
}

void BatteryInfo::_discoverSupplies() {
    mSupplies.clear();
    QDir dir(kPowerSupplyDir);
    if (dir.exists()) {
        const auto entries = dir.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
        for (const auto& name : entries) {
            if (name == "battery") continue;
            SupplyNode node;
            node.name       = name;
            node.base       = QString("%1/%2").arg(kPowerSupplyDir, name);
            node.type       = readNode((node.base + "/type").toUtf8().constData());
            node.hasOnline  = QFileInfo::exists(node.base + "/online");
            node.hasStatus  = QFileInfo::exists(node.base + "/status");
            node.hasPresent = QFileInfo::exists(node.base + "/present");
            // 即使三个节点都不存在也保留在清单里：启动日志要能反映真实目录布局
            // （有的固件供电节点只有 type/uevent，面板上什么也读不到）。
            mSupplies.append(node);
        }
    }

    // 启动时把节点清单写 applog：设备上 `grep "充电节点清单"` 就能看到实际布局，
    // 不用反复让用户手打 cat（也避免"猜节点名"）。
    QStringList supplyDesc;
    for (const auto& node : mSupplies) {
        supplyDesc << QString("[%1 type=%2 online=%3 status=%4 present=%5]")
                          .arg(
                              node.name,
                              node.type.isEmpty() ? "?" : node.type,
                              node.hasOnline ? readNode((node.base + "/online").toUtf8().constData()) : "无节点",
                              node.hasStatus ? readNode((node.base + "/status").toUtf8().constData()) : "无节点",
                              node.hasPresent ? readNode((node.base + "/present").toUtf8().constData()) : "无节点"
                          );
    }
    QStringList batteryDesc;
    batteryDesc << QString("status=%1").arg(mHasStatus ? "有" : "无");
    batteryDesc << QString("current_now=%1").arg(mHasCurrent ? "有" : "无");
    batteryDesc << QString("charge_counter=%1").arg(mHasCounter ? mCounterPath : QStringLiteral("无"));
    batteryDesc << QString("power_now=%1").arg(mHasPower ? "有" : "无");
    batteryDesc << QString("voltage_now=%1").arg(mHasVoltage ? "有" : "无");
    batteryDesc << QString("capacity=%1").arg(mHasCapacity ? "有" : "无");
    batteryDesc << QString("charge_full=%1").arg(mHasChargeFull ? "有" : "无");
    spdlog::info(
        "充电节点清单: battery({}) | 供电节点 {} 个: {}",
        batteryDesc.join(",").toStdString(),
        mSupplies.size(),
        supplyDesc.isEmpty() ? std::string("无") : supplyDesc.join(" ").toStdString()
    );
}

BatteryInfo::Sample BatteryInfo::_takeSample(qint64 now) const {
    Sample s;
    s.ms = now;

    long v = 0;
    if (mHasCurrent && readLong(kBatteryCurrent, v)) {
        s.currentMa    = v / 1000; // µA → mA（正负号原样保留）
        s.currentValid = true;
    } else if (mHasPower && readLong(kBatteryPowerNow, v)) {
        s.powerMw    = v / 1000; // µW → mW
        s.powerValid = true;
    }

    if (mHasCounter && readLong(mCounterPath.toUtf8().constData(), v)) {
        s.counter      = v;
        s.counterValid = true;
    }

    if (mHasVoltage && readLong(kBatteryVoltage, v)) {
        s.voltageMv    = v / 1000; // µV → mV
        s.voltageValid = true;
    }

    int cap = 0;
    if (mHasCapacity && readInt(kBatteryCapacity, cap)) {
        s.capacity      = cap;
        s.capacityValid = true;
    }
    return s;
}

void BatteryInfo::_pushSample(const Sample& sample) {
    mSamples.append(sample);
    const qint64 cutoff = sample.ms - kSampleKeepMs;
    while (!mSamples.isEmpty() && mSamples.first().ms < cutoff) mSamples.removeFirst();
    // 兜底上限：频率被外部调用抬高（设置页 update）时也不让向量无限增长。
    while (mSamples.size() > 64) mSamples.removeFirst();
}

void BatteryInfo::_updateTrends() {
    if (mSamples.size() < 2) return;
    const auto&  newest = mSamples.last();
    const qint64 now    = newest.ms;

    // 1) capacity：1% 分辨率，只作为慢证据（保留上升窗口）。
    if (newest.capacityValid) {
        if (!mHasCapacitySample) {
            mHasCapacitySample = true;
            mLastCapacity      = newest.capacity;
        } else if (newest.capacity > mLastCapacity) {
            mCapacityRising = true;
            mLastRiseMs     = now;
            mLastCapacity   = newest.capacity;
        } else if (newest.capacity < mLastCapacity) {
            mCapacityRising = false;
            mLastCapacity   = newest.capacity;
        }
    }
    if (mCapacityRising && (now - mLastRiseMs > kCapacityHoldMs)) mCapacityRising = false;

    // 2) charge_counter（µAh，比 1% 容量细得多）：比较 8~30s 窗口内的增量。
    //    期望增量按 |I|·Δt 估算；实际增量不足期望 30%（或 800µAh）时不算趋势。
    mCounterRising  = false;
    mCounterFalling = false;
    if (newest.counterValid) {
        if (const auto* older = oldestSampleInWindow(mSamples, now, 8000, 30000)) {
            if (older->counterValid) {
                const qint64 dtMs   = now - older->ms;
                const long   delta  = newest.counter - older->counter;
                long         expect = 0;
                if (newest.currentValid) expect = std::labs(newest.currentMa) * dtMs / 3600; // mA·ms/3600 = µAh
                const long thr = std::max<long>(800, expect * 3 / 10);
                // counter 复位/清零会产生巨大跳变：超过 charge_full 的 1/4 直接忽略。
                const bool resetArtifact = mChargeFullUah > 0 && std::labs(delta) > mChargeFullUah / 4;
                if (!resetArtifact) {
                    mCounterRising  = delta >= thr;
                    mCounterFalling = delta <= -thr;
                }
            }
        }
    }

    // 3) 电压趋势（20s 内变化 >= 15mV）：充电时电压缓慢抬升，只作为弱证据/心跳日志。
    mVoltageRising = false;
    if (newest.voltageValid) {
        if (const auto* older = oldestSampleInWindow(mSamples, now, 20000, 45000)) {
            if (older->voltageValid) mVoltageRising = (newest.voltageMv - older->voltageMv) >= 15;
        }
    }
}

void BatteryInfo::_updateCurrentConvention() {
    // 自校准：用"确凿的充/放状态"反推 current_now 的符号约定，结果只存内存并写日志。
    //
    // 两条路径：
    //  1) 快：原厂明确报 Charging 时，直接用最近 3 个有效电流采样的中位数定符号
    //     （status=Charging 本身是可靠地面真值）；
    //  2) 慢：用 charge_counter 的"长窗口"（25~45s）增量做地面真值。必须用长窗口 ——
    //     短窗口在拔线瞬间会跨越充电/放电边界，增量仍为正，会把符号约定带反（实测模拟过）。
    if (mSamples.isEmpty()) return;
    const qint64 now = mSamples.last().ms;

    auto medianCurrent = [this](qint64 fromMs) -> long {
        QVector<long> values;
        for (const auto& s : mSamples) {
            if (s.ms < fromMs || !s.currentValid) continue;
            values.append(s.currentMa);
        }
        if (values.isEmpty()) return 0;
        std::sort(values.begin(), values.end());
        return values.at(values.size() / 2);
    };

    // 1) 原厂 status=Charging：直接校准（最可靠、也最快）。
    if (mRawStatus == "Charging") {
        const long median = medianCurrent(now - 6000);
        if (std::labs(median) >= kCurrentCalibrationMa) {
            const bool positiveMeansCharging = median > 0;
            if (!mConventionCalibrated || mCurrentPositiveMeansCharging != positiveMeansCharging) {
                mCurrentPositiveMeansCharging = positiveMeansCharging;
                mConventionCalibrated         = true;
                mConventionSource             = "原厂status=Charging";
                spdlog::info(
                    "电流符号自校准: current_now {} = 充电（依据 {}，样本中位数 {}mA）",
                    mCurrentPositiveMeansCharging ? "正" : "负",
                    mConventionSource.toStdString(),
                    median
                );
            }
        }
        return;
    }

    // 2) 长窗口 coulomb counter 增量。
    if (!mSamples.last().counterValid) return;
    const auto* older = oldestSampleInWindow(mSamples, now, 25000, 45000);
    if (!older || !older->counterValid) return;
    const qint64 dtMs  = now - older->ms;
    const long   delta = mSamples.last().counter - older->counter;
    if (dtMs < 25000) return;
    const long median = medianCurrent(older->ms);
    if (std::labs(median) < kCurrentCalibrationMa) return; // 电流太小：符号没有区分度
    const long expect = std::labs(median) * dtMs / 3600; // µAh
    const long thr    = std::max<long>(1500, expect * 4 / 10);
    if (std::labs(delta) < thr) return; // 增量太小/正负抵消：这一轮不下结论
    // charge_full 的 1/4 以上视为 counter 复位，不能当趋势
    if (mChargeFullUah > 0 && std::labs(delta) > mChargeFullUah / 4) return;

    const bool groundTruthCharging   = delta > 0;
    const bool positiveMeansCharging = groundTruthCharging ? (median > 0) : (median < 0);
    const bool changed               = !mConventionCalibrated || mCurrentPositiveMeansCharging != positiveMeansCharging;
    if (changed) {
        mCurrentPositiveMeansCharging = positiveMeansCharging;
        mConventionCalibrated         = true;
        mConventionSource = groundTruthCharging ? "charge_counter长窗口上升" : "charge_counter长窗口下降";
        spdlog::info(
            "电流符号自校准: current_now {} = 充电（依据 {}，窗口 {:.1f}s，Δcounter={}µAh，中位电流 {}mA）",
            mCurrentPositiveMeansCharging ? "正" : "负",
            mConventionSource.toStdString(),
            dtMs / 1000.0,
            delta,
            median
        );
    }
}

void BatteryInfo::_refreshCharging() {
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    bool         nativeChargingKnown = false;
    bool         nativeCharging      = false;
    nativeChargingKnown              = readNativeCharging(nativeCharging);

    // Fast path: when authoritative native charging state is unchanged and heartbeat
    // is not due, skip polling 4-5 battery sysfs nodes and every supply directory.
    if (nativeChargingKnown && nativeCharging == mCharging && mCandidateCharging == mCharging
        && mLastHeartbeatMs > 0 && (now - mLastHeartbeatMs < kHeartbeatMs)) {
        mLastRefreshMs = now;
        return;
    }

    // 1) 采样 + 趋势 + 自校准
    const Sample sample = _takeSample(now);
    _pushSample(sample);
    _updateTrends();

    // 2) 原厂 status（双 C 线时可能一直是 Discharging）
    if (mHasStatus) {
        const QString rawStatus = readNode(kBatteryStatus);
        if (rawStatus != mRawStatus) {
            mRawStatus = rawStatus;
            emit rawStatusChanged();
        }
    }

    // 3) 全量供电节点：online / status / present 一起看。
    //    - online=1 → 外部供电；
    //    - status=Charging/Full → 外部供电的另一种证据（有些固件 online 不亮但 status 亮）；
    //    - present=1 → 至少能证明"接了线/有供电设备"，双 C 线时常常只有它可读。
    QStringList onlineNames;
    QStringList supplyChargingNames;
    bool        cablePresent = false;
    for (const auto& node : mSupplies) {
        if (node.hasOnline && readNode((node.base + "/online").toUtf8().constData()) == "1") {
            onlineNames << node.name;
        }
        if (node.hasStatus) {
            const QString st = readNode((node.base + "/status").toUtf8().constData());
            if (st == "Charging" || st == "Full") supplyChargingNames << QString("%1:%2").arg(node.name, st);
        }
        if (node.hasPresent && readNode((node.base + "/present").toUtf8().constData()) == "1") cablePresent = true;
    }
    const bool lowerFallback = mSupplies.isEmpty();
    if (lowerFallback) {
        // 兜底：power_supply 目录不可枚举时退回原来的两个节点。
        if (readNode("/sys/class/power_supply/usb/online") == "1") onlineNames << "usb";
        if (readNode("/sys/class/power_supply/ac/online") == "1") onlineNames << "ac";
    }
    const bool    externalOnline = !onlineNames.isEmpty();
    const QString externalText   = externalOnline ? onlineNames.join("+") : QStringLiteral("无");
    const QString supplyText = supplyChargingNames.isEmpty() ? QStringLiteral("无") : supplyChargingNames.join("+");
    if (externalText != mExternalPower) {
        mExternalPower = externalText;
        emit externalPowerChanged();
    }
    mSupplyCharging = supplyText;
    mCablePresent   = cablePresent;

    // 4) 电流符号自校准 + 连续采样计数
    _updateCurrentConvention();

    bool currentChargingNow    = false;
    bool currentDischargingNow = false;
    long currentForLog         = 0;
    bool currentForLogValid    = false;
    if (sample.currentValid) {
        currentForLog      = sample.currentMa;
        currentForLogValid = true;
        if (std::labs(sample.currentMa) >= kCurrentDetectMa) {
            // 充电方向：检测门限即可作为单采样强证据。lying firmware（offline=0、
            // status=Discharging）可能只剩 +80mA 的真实充电电流，必须在 2s 轮询内点亮。
            // 放电方向：仍要求 >=100mA 才算“明确放电”，避免把低幅值噪声当成拔线。
            if ((sample.currentMa > 0) == mCurrentPositiveMeansCharging) {
                ++mCurrentChargingStreak;
                mCurrentDischargingStreak = 0;
                mLastCurrentChargingMs    = now;
                currentChargingNow        = true;
            } else if (std::labs(sample.currentMa) >= kCurrentStrongMa) {
                ++mCurrentDischargingStreak;
                mCurrentChargingStreak    = 0;
                mLastCurrentDischargingMs = now;
                currentDischargingNow     = true;
            }
        }
    } else if (sample.powerValid && std::labs(sample.powerMw) >= 300) {
        // current_now 缺失时用 power_now 兜底（同符号约定，阈值按 mW≈mA 粗用）。
        currentForLog      = sample.powerMw;
        currentForLogValid = true;
        if ((sample.powerMw > 0) == mCurrentPositiveMeansCharging) {
            ++mCurrentChargingStreak;
            mCurrentDischargingStreak = 0;
            mLastCurrentChargingMs    = now;
            currentChargingNow        = true;
        } else {
            ++mCurrentDischargingStreak;
            mCurrentChargingStreak    = 0;
            mLastCurrentDischargingMs = now;
            currentDischargingNow     = true;
        }
    }
    // streak 必须"新鲜"：电流回落到阈值以下后，旧的连续计数不能一直当作稳定证据
    // （否则拔线后电流接近 0 时，启动充电时攒下的 streak 会让图标反复点亮）。
    const bool currentStableCharging =
        mCurrentChargingStreak >= kStableSamples && (now - mLastCurrentChargingMs <= 5000);
    const bool currentStableDischarging =
        mCurrentDischargingStreak >= kStableSamples && (now - mLastCurrentDischargingMs <= 5000);

    // 5) 证据与判定
    const bool statusCharging = mRawStatus == "Charging";
    const bool supplyCharging = !supplyChargingNames.isEmpty();
    // capacity 只有 1% 分辨率：120s 内算"新鲜"，30s 内算"刚刚跳过"（拔线后不允许它压住电流证据）。
    const bool capacityFresh     = mCapacityRising && (now - mLastRiseMs <= 120 * 1000);
    const bool capacityVeryFresh = mCapacityRising && (now - mLastRiseMs <= 30 * 1000);
    const bool cableEvidence     = mCablePresent;

    // 强充电证据（可以跳过去抖立即点亮）：
    //   - 原厂/供电节点明确说在充；
    //   - 接了外部供电且原厂没报放电；
    //   - charge_counter 明确上升；
    //   - 电流符号（已按自校准约定解释）指向充电 —— 双 C 线的唯一快速证据；
    //   - present=1 且有电流/趋势佐证（有些固件 online 不亮）。
    //   注意：charge_counter 是 8~30s 窗口趋势，拔线瞬间会滞后，不能当作"立即点亮"的强证据，
    //   只作为弱证据（需要去抖），且刚被强反证熄灭后的 20s 内不单独把图标重新点亮。
    // 原生接口可用时以它为准：能立即反映插上/拔下，不等电流自校准和趋势；
    // 只有接口缺失/调用失败时才用电流符号、容量趋势等兜底。
    const bool hardCharging = nativeChargingKnown
        ? nativeCharging
        : (statusCharging || supplyCharging || (externalOnline && mRawStatus != "Discharging")
           || currentStableCharging || currentChargingNow || (cableEvidence && (mVoltageRising || capacityFresh)));

    // 最近两个有效电流采样都不再显示充电方向：双 C 线拔线后 current_now 会迅速归零/变负，
    // 这是"拔线"最快的可观测信号（没有 online/status 可依赖）。
    bool noRecentCurrentEvidence = false;
    {
        int  checked     = 0;
        bool anyCharging = false;
        for (int i = mSamples.size() - 1; i >= 0 && checked < 2; --i) {
            const auto& s = mSamples.at(i);
            if (!s.currentValid) continue;
            ++checked;
            if (std::labs(s.currentMa) >= kCurrentDetectMa && ((s.currentMa > 0) == mCurrentPositiveMeansCharging)) {
                anyCharging = true;
            }
        }
        noRecentCurrentEvidence = checked >= 2 && !anyCharging;
    }

    // 反向证据（拔线跟手，且不能把放电误判成充电）：
    //   - 连续 3 个采样明确放电（≈6s）—— 用于兜住"正电流但其实是放电"的异常约定；
    //   - charge_counter 明确下降（物理层面就是没在充）；
    //   - 没插电、原厂报放电、当前采样也是放电、且没有任何上升趋势/present 证据；
    //   - 没有任何外部供电/status/present/counter 证据，且最近两个电流采样不再指向充电
    //     （双 C 线拔线后只有电流会立刻变化）。
    //   注意：拔线判定不能被 capacity 的 1% 趋势压住 —— 那是分钟级信号，只能用"刚刚跳过"
    //   （30s 内）挡住电流采样的单次毛刺。
    //   拔线判定不看 mCounterRising：coulomb counter 是 8~10s 窗口趋势，拔线后还会滞后一小段；
    //   电流反号/归零是秒级信号，不能被趋势窗口压住（否则图标要 10s 才灭）。
    const bool hardDischarging = nativeChargingKnown
        ? !nativeCharging
        : (currentStableDischarging || (mCounterFalling && !currentChargingNow)
           || (!externalOnline && !statusCharging && mRawStatus == "Discharging"
               && mCurrentDischargingStreak >= 2 && !cableEvidence)
           || (mCharging && !externalOnline && !statusCharging && !mCablePresent && noRecentCurrentEvidence
               && !capacityVeryFresh));

    const bool recentlyHardOff = mLastHardOffMs > 0 && (now - mLastHardOffMs <= 20000);

    bool want;
    if (hardDischarging) {
        want = false;
    } else if (hardCharging) {
        want = true;
    } else if ((mCounterRising || capacityFresh) && !recentlyHardOff) {
        // 弱证据：需要去抖（1s）才落地；刚因为拔线熄灭时不允许滞后的 counter 趋势把它重新点亮。
        want = true;
    } else if (mVoltageRising && externalOnline) {
        want = true;
    } else {
        // 保持：最近 45s 内出现过充电证据，且当前没有明确放电/下降趋势时不熄灭，
        // 避免双 C 线电流采样偶尔跌破 100mA 时图标闪烁。
        want = mCharging && (now - mLastChargingEvidenceMs <= kEvidenceHoldMs) && !currentDischargingNow
            && !mCounterFalling;
    }

    if (want && (hardCharging || capacityFresh)) mLastChargingEvidenceMs = now;

    // 诊断文本（只写 applog / 属性，不上设置页）
    QStringList ev;
    ev << QString("native=%1").arg(
        nativeChargingKnown ? (nativeCharging ? QStringLiteral("充电") : QStringLiteral("未充电")) : QStringLiteral("不可用")
    );
    ev << QString("status=%1").arg(mRawStatus.isEmpty() ? "?" : mRawStatus);
    ev << QString("online=%1").arg(externalText);
    ev << QString("supply=%1").arg(supplyText);
    ev << QString("present=%1").arg(mCablePresent ? "1" : "0");
    if (currentForLogValid) {
        ev << QString("%1=%2%3%4(sym:%5)")
                  .arg(sample.currentValid ? "I" : "P")
                  .arg(currentForLog > 0 ? "+" : "")
                  .arg(currentForLog)
                  .arg(sample.currentValid ? "mA" : "mW")
                  .arg(mCurrentPositiveMeansCharging ? "正=充" : "正=放");
    }
    ev << QString("counter=%1%2")
              .arg(mCounterRising ? "↑" : (mCounterFalling ? "↓" : "-"))
              .arg(sample.counterValid ? QString::number(sample.counter) : "?");
    ev << QString("cap=%1%2")
              .arg(sample.capacityValid ? QString::number(sample.capacity) : "?")
              .arg(mCapacityRising ? "↑" : "");
    ev << QString("V=%1mV%2")
              .arg(sample.voltageValid ? QString::number(sample.voltageMv) : "?")
              .arg(mVoltageRising ? "↑" : "");
    ev << QString("streak=+%1/-%2").arg(mCurrentChargingStreak).arg(mCurrentDischargingStreak);
    ev << QString("noRecentI=%1").arg(noRecentCurrentEvidence ? "1" : "0");
    const QString evidenceCore = ev.join(" ");
    const QString evidence = evidenceCore + QString(" holding=%1s").arg((now - mLastChargingEvidenceMs) / 1000);

    mLastRefreshMs = now;

    // 6) 去抖与落地
    const bool strongOn  = hardCharging;
    const bool strongOff = hardDischarging;
    if (want != mCandidateCharging) {
        mCandidateCharging = want;
        mCandidateSinceMs  = now;
        if (want && strongOn) {
            _applyCharging(true, evidence);
            return;
        }
        if (!want && strongOff) {
            _applyCharging(false, evidence);
            return;
        }
    }
    if (want != mCharging && mCandidateSinceMs > 0) {
        const qint64 held = now - mCandidateSinceMs;
        if (want && held >= kOnDebounceMs) {
            _applyCharging(true, evidence);
            return;
        }
        if (!want && held >= kOffDebounceMs) {
            _applyCharging(false, evidence);
            return;
        }
    }

    static QString lastCore;
    if (evidenceCore != lastCore) {
        lastCore        = evidenceCore;
        mChargeEvidence = evidence;
        emit chargeEvidenceChanged();
    }
    setStatus(_effectiveStatusText());
    if (now - mLastHeartbeatMs >= kHeartbeatMs) {
        mLastHeartbeatMs = now;
        _logChargingState("heartbeat");
    }
}

void BatteryInfo::_applyCharging(bool charging, const QString& evidence) {
    const bool changed = mCharging != charging;
    mCharging          = charging;
    mCandidateSinceMs  = 0;
    if (!charging) {
        mLastHardOffMs         = QDateTime::currentMSecsSinceEpoch();
        mCurrentChargingStreak = 0; // 熄灭后旧的"连续充电采样"作废
    }
    const int     holdIdx      = evidence.indexOf(QLatin1String(" holding="));
    const QString evidenceCore = holdIdx >= 0 ? evidence.left(holdIdx) : evidence;
    static QString lastCore;
    if (evidenceCore != lastCore) {
        lastCore        = evidenceCore;
        mChargeEvidence = evidence;
        emit chargeEvidenceChanged();
    }
    setStatus(_effectiveStatusText());
    if (changed) {
        spdlog::info("充电判定: {} | {}", charging ? "充电中" : "未充电", evidence.toStdString());
        emit chargingChanged();
    }
}

void BatteryInfo::_logChargingState(const char* reason) const {
    spdlog::info("充电状态[{}]: charging={} | {}", reason, mCharging ? "true" : "false", mChargeEvidence.toStdString());
}

QString BatteryInfo::_effectiveStatusText() const {
    const auto raw = mRawStatus;
    // 判定为充电、但原厂 status 还停在 Discharging/Unknown（双 C 线常见）时，
    // 设置页文字跟着判定走，否则会出现"图标充电、文字放电"的自相矛盾。
    if (mCharging && (raw == "Discharging" || raw == "Not charging" || raw == "Unknown" || raw.isEmpty())) {
        return "正在充电";
    }
    // 双 C 线充满后原厂 status 可能仍停在 Discharging（电流只剩涓流），此时显示"已充满"。
    if (raw == "Discharging" && !mSamples.isEmpty() && mSamples.last().capacityValid
        && mSamples.last().capacity >= 100) {
        return "已充满";
    }
    if (raw == "Charging") return "正在充电";
    if (raw == "Discharging") return "正在放电";
    if (raw == "Not charging") return "未在充电";
    if (raw == "Full") return "已充满";
    return "未知";
}

QString BatteryInfo::powerSupplySnapshot() const {
    QStringList lines;
    lines << "== /sys/class/power_supply 全量 ==";
    QDir       dir(kPowerSupplyDir);
    const auto entries = dir.exists() ? dir.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name) : QStringList();
    for (const auto& name : entries) {
        const QString base = QString("%1/%2").arg(kPowerSupplyDir, name);
        QDir          sub(base);
        QStringList   pairs;
        for (const auto& file : sub.entryList(QDir::Files | QDir::System, QDir::Name)) {
            pairs << QString("%1=%2").arg(file, readNode((base + "/" + file).toUtf8().constData()));
        }
        lines << QString("[%1] %2").arg(name, pairs.join(" "));
    }
    lines << "== 判定 ==";
    lines << QString("charging=%1 rawStatus=%2 online=%3 supply=%4 cablePresent=%5")
                 .arg(mCharging)
                 .arg(mRawStatus, mExternalPower, mSupplyCharging, mCablePresent ? "1" : "0");
    lines << QString("currentConvention: %1 (calibrated=%2, source=%3)")
                 .arg(mCurrentPositiveMeansCharging ? "正=充电" : "正=放电")
                 .arg(mConventionCalibrated ? "yes" : "no", mConventionSource);
    lines << "counterPath=" + (mCounterPath.isEmpty() ? QStringLiteral("无") : mCounterPath);
    lines << "evidence=" + mChargeEvidence;
    return lines.join("\n");
}

void BatteryInfo::update() {
    // 设置页 1s 刷新电压/温度/电流等显示项；充电判定由 2s 轮询维护
    // （这里不再调用 _refreshCharging()，避免设置页打开时采样频率翻倍打乱趋势窗口）。

    // Voltage
    auto u = strtod(readFileNoLast(kBatteryVoltage).c_str(), nullptr);
    setVoltage(QString::number(u / 1000000.0, 'f', 2));

    // Temperature
    auto t = strtol(readFileNoLast("/sys/class/power_supply/battery/temp").c_str(), nullptr, 10) / 10;
    setTemperature(QString::number(t));

    // Health
    QString healthStatus;
    switch (H(readFileNoLast("/sys/class/power_supply/battery/health").c_str())) {
    case H("Good"):
        healthStatus = "良好";
        break;
    case H("Dead"):
        healthStatus = "已损坏";
        break;
    case H("Cold"):
    case H("Cool"):
        healthStatus = "过冷";
        break;
    case H("Warm"):
    case H("Hot"):
    case H("Overheat"):
        healthStatus = "过热";
        break;
    case H("Safety timer expire"):
        healthStatus = "安全期已过";
        break;
    case H("Over voltage"):
        healthStatus = "过电压";
        break;
    case H("Over current"):
        healthStatus = "过电流";
        break;
    case H("Calibration required"):
        healthStatus = "需要校准";
        break;
    case H("Unspecified failure"):
    case H("Watchdog timer expire"):
    case H("No battery"):
    case H("Unknown"):
    default:
        healthStatus = "错误";
        break;
    }

    auto fullCapacity = strtod(readFileNoLast("/sys/class/power_supply/battery/charge_full").c_str(), nullptr) / 1000.0;
    auto validRate    = fullCapacity / DESIGN_BATTERY_FULL;
    setHealth(healthStatus, QString::number(validRate * 100.0, 'f', 1));

    // Current
    auto mA = strtol(readFileNoLast(kBatteryCurrent).c_str(), nullptr, 10) / 1000;
    setCurrent(QString::fromStdString((mA >= 0 ? "+" : "") + std::to_string(mA) + "mA"));

    // Prediction
    auto remaining = strtod(readFileNoLast(kBatteryCapacity).c_str(), nullptr) / 100.0;
    // 使用交叉校验后的判定：双 C 线时 ac/status 不可信，原来只看它会出现"充电中却显示预计可用"。
    bool    charging = mCharging && remaining < 1;
    QString type     = charging ? "距离充满" : "预计可用";
    QString duration;

    if (mA == 0 || (mA < 0 && charging) || (mA > 0 && !charging)) {
        duration = QString("∞ ");
    } else {
        if (charging) { // predict distance to full.
            duration = QString::number((fullCapacity * (1.0 - remaining) / (double)mA) * 60.0, 'f', 1);
        } else { // predict usage.
            duration = QString::number((fullCapacity * remaining / (double)abs(mA)) * 60.0, 'f', 1);
        }
    }
    setPrediction(type, duration);
}

uint32 BatteryInfo::getAutoSuspendDuration() const { return mAutoSuspendDuration; }

bool BatteryInfo::isOnExternalPower() const {
    // 轮询启动后直接用缓存结果（online 全量扫描 + status=Charging/Full 的供电节点）；
    // 轮询启动前退回原来的 usb/ac 两节点。
    if (mLastRefreshMs > 0) return mExternalPower != "无" || mSupplyCharging != "无";
    return readFileNoLast("/sys/class/power_supply/usb/online") == "1"
        || readFileNoLast("/sys/class/power_supply/ac/online") == "1";
}

bool BatteryInfo::isCharging() const {
    // 返回交叉校验后的判定。注意这个结果只用于日志/诊断（见头文件注释），
    // 不参与任何休眠/灭屏决策。
    if (mLastRefreshMs > 0) return mCharging;

    // 极早的调用（UI 就绪前还没有轮询）：保持原来的原始节点判断。
    const auto status = readFileNoLast(kBatteryStatus);
    if (status == "Charging") return true;
    return isOnExternalPower() && status != "Discharging";
}

QString BatteryInfo::getAutoSuspendDurationStr() const {
    if (mAutoSuspendDuration == 0) {
        return "永不";
    }
    return QString::fromStdString(std::to_string(mAutoSuspendDuration / 60) + "分钟");
}

void BatteryInfo::setAutoSuspendDurationStr(const QString& str) {
    uint32 val = 600;
    if (str == "永不") {
        val = 0;
    } else if (str.contains("分")) {
        val = strtol(str.mid(0, str.indexOf("分")).toStdString().c_str(), nullptr, 10) * 60;
    }
    if (mAutoSuspendDuration != val) {
        mCfg["suspend_duration"] = val;
        mAutoSuspendDuration     = val;
        InputDaemon::getInstance().setSystemSuspend(val);
        WRITE_CFG;
        emit autoSuspendDurationChanged();
    }
}

QString BatteryInfo::getVoltage() const { return mVoltage + "V"; }

void BatteryInfo::setVoltage(const QString& mVoltage_) {
    if (mVoltage != mVoltage_) {
        mVoltage = mVoltage_;
        emit voltageChanged();
    }
}

QString BatteryInfo::getPrediction() const { return QString("%1: %2分钟").arg(mPrediction.type, mPrediction.duration); }

void BatteryInfo::setPrediction(const QString& type, const QString& duration) {
    if (type != mPrediction.type || duration != mPrediction.duration) {
        mPrediction.type     = type;
        mPrediction.duration = duration;
        emit predictionChanged();
    }
}

QString BatteryInfo::getHealth() const { return QString("%1 (%2%)").arg(mHealth.status, mHealth.valid); }

void BatteryInfo::setHealth(const QString& status, const QString& valid) {
    if (mHealth.status != status || mHealth.valid != valid) {
        mHealth.status = status;
        mHealth.valid  = valid;
        emit healthChanged();
    }
}

QString BatteryInfo::getCurrent() const { return mCurrent; }

void BatteryInfo::setCurrent(const QString& mCurrent_) {
    if (mCurrent != mCurrent_) {
        mCurrent = mCurrent_;
        emit currentChanged();
    }
}

QString BatteryInfo::getTemperature() const { return mTemperature + "°C"; }

void BatteryInfo::setTemperature(const QString& mTemperature_) {
    if (mTemperature != mTemperature_) {
        mTemperature = mTemperature_;
        emit temperatureChanged();
    }
}

QString BatteryInfo::getStatus() const { return mStatus; }

void BatteryInfo::setStatus(const QString& mStatus_) {
    if (mStatus != mStatus_) {
        mStatus = mStatus_;
        emit statusChanged();
    }
}

} // namespace mod
