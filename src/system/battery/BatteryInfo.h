// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include "common/Utils.h"

#include "mod/Config.h"
#include "system/battery/PerformanceMode.h"

#include <QMap>
#include <QStringList>
#include <QTimer>
#include <QVector>

namespace mod {

class BatteryInfo : public QObject, public Singleton<BatteryInfo> {
    Q_OBJECT

    Q_PROPERTY(QString status READ getStatus NOTIFY statusChanged);
    Q_PROPERTY(QString voltage READ getVoltage NOTIFY voltageChanged);
    Q_PROPERTY(QString temperature READ getTemperature NOTIFY temperatureChanged);
    Q_PROPERTY(QString health READ getHealth NOTIFY healthChanged);
    Q_PROPERTY(QString prediction READ getPrediction NOTIFY predictionChanged);
    Q_PROPERTY(QString current READ getCurrent NOTIFY currentChanged);
    Q_PROPERTY(bool performanceSupported READ performanceSupported CONSTANT);
    Q_PROPERTY(bool performanceMode READ performanceMode WRITE setPerformanceMode NOTIFY performanceModeChanged);
    Q_PROPERTY(QString performanceNotice READ performanceNotice NOTIFY performanceNoticeChanged);

    // 返工需求 10：交叉校验后的充电判定。vendor 的 `batteryManager.charging` 只认
    // battery/status；实测双 C 线充电时 status=Discharging、所有 power_supply 的 online
    // 都是 0，但 current_now 是正电流（+335/+399mA）且电量在涨，只看 status/online 永远
    // 判不出充电。这里综合 status / 供电节点 / 电流符号（自校准）/ charge_counter /
    // 电压趋势 / capacity 趋势做判定并去抖，QML 用它驱动充电图标。
    Q_PROPERTY(bool charging READ getCharging NOTIFY chargingChanged);
    // 原厂 status 原文（未加工），只写 applog / 不再上设置页。
    Q_PROPERTY(QString rawStatus READ getRawStatus NOTIFY rawStatusChanged);
    // 判定依据（写 applog；设置页不再显示，避免长文本压坏两列布局）。
    Q_PROPERTY(QString chargeEvidence READ getChargeEvidence NOTIFY chargeEvidenceChanged);
    // 当前 online=1 的供电节点名（usb / ac / dc / …），"无" 表示没有外部供电。
    Q_PROPERTY(QString externalPower READ getExternalPower NOTIFY externalPowerChanged);

    Q_PROPERTY(QString autoSuspendDuration READ getAutoSuspendDurationStr WRITE setAutoSuspendDurationStr NOTIFY
                   autoSuspendDurationChanged);

public:
    Q_INVOKABLE void update();

    bool    performanceSupported() const { return mPerformance.supported(); }
    bool    performanceMode() const { return mPerformance.enabled(); }
    QString performanceNotice() const { return mPerformance.notice(); }
    void    setPerformanceMode(bool enabled);

    bool    getCharging() const { return mCharging; }
    QString getRawStatus() const { return mRawStatus; }
    QString getChargeEvidence() const { return mChargeEvidence; }
    QString getExternalPower() const { return mExternalPower; }

    /// 设备验证用：打印所有相关 sysfs 节点的原始值（含实际存在的 power_supply 目录）。
    Q_INVOKABLE QString powerSupplySnapshot() const;

    uint32 getAutoSuspendDuration() const;

    QString getStatus() const;

    QString getVoltage() const;

    QString getTemperature() const;

    QString getHealth() const;

    QString getPrediction() const;

    QString getCurrent() const;

    // 只读诊断（供 InputDaemon/ScreenManager 日志使用）。
    //
    // 本机 ac 的 online 与 status 会自相矛盾（实测 Exam_V0：usb online=1、ac online=0，
    // 但 ac status 仍报 Charging，battery status=Full），所以"外部供电"必须按节点逐个看。
    // 只用于记录证据，不参与任何休眠/灭屏决策（不能靠“充电时禁用休眠”规避问题）。
    bool isOnExternalPower() const;
    bool isCharging() const;

    QString getAutoSuspendDurationStr() const;

    void setStatus(const QString&);

    void setVoltage(const QString&);

    void setTemperature(const QString&);

    void setHealth(const QString&, const QString&);

    void setPrediction(const QString&, const QString&);

    void setCurrent(const QString&);

    // auto str -> uint32 typed.
    void setAutoSuspendDurationStr(const QString&);

signals:

    void statusChanged();

    void voltageChanged();

    void temperatureChanged();

    void healthChanged();

    void predictionChanged();

    void validChanged();

    void currentChanged();

    void autoSuspendDurationChanged();
    void performanceModeChanged();
    void performanceNoticeChanged();

    void chargingChanged();

    void rawStatusChanged();

    void chargeEvidenceChanged();

    void externalPowerChanged();

private:
    friend Singleton<BatteryInfo>;
    explicit BatteryInfo();

    /// /sys/class/power_supply 下的一个供电节点（battery 自己除外）。
    /// 全量扫描：不只找 online，还记录 type / status / present 是否存在，供判定与日志使用。
    struct SupplyNode {
        QString name;
        QString base; // /sys/class/power_supply/<name>
        QString type; // 启动时缓存的 type（USB / Mains / Dc / Battery / …）
        bool    hasOnline{false};
        bool    hasStatus{false};
        bool    hasPresent{false};
    };

    /// 每 2s 一个采样。保留最近一段时间用于趋势（电流符号自校准、charge_counter、电压）。
    struct Sample {
        qint64 ms{0};
        long   currentMa{0}; // battery/current_now（mA）
        bool   currentValid{false};
        long   counter{0}; // charge_counter / charge_now（µAh）
        bool   counterValid{false};
        long   powerMw{0}; // battery/power_now（mW）
        bool   powerValid{false};
        long   voltageMv{0}; // battery/voltage_now（mV）
        bool   voltageValid{false};
        int    capacity{-1};
        bool   capacityValid{false};
    };

    /// 枚举 /sys/class/power_supply 全部节点（含 type/status/present），缓存路径；
    /// 启动时把节点清单写 applog（`充电节点清单: ...`）。
    void _discoverSupplies();
    /// 2s 轮询：采样 → 趋势/自校准 → 判定 → 去抖 → 落地。
    void _refreshCharging();
    /// 采样各 sysfs 节点并压入 mSamples（保留最近 60s）。
    Sample _takeSample(qint64 now) const;
    void   _pushSample(const Sample& sample);
    /// 更新 capacity / charge_counter / voltage 的趋势标志（供判定与自校准使用）。
    void _updateTrends();
    /// 电流符号自校准：用"确凿的充/放状态"反推 current_now 正负含义，结果只存内存 + 日志。
    void _updateCurrentConvention();
    /// 判定变化（或第一次确定）时落地：发信号 + 日志 + 同步状态文案。
    void _applyCharging(bool charging, const QString& evidence);
    /// 原厂 status -> 中文；判定为充电但原厂报 Discharging/Unknown 时显示"正在充电"。
    QString _effectiveStatusText() const;
    /// 写一行可 grep 的判定日志（翻转时以及每 60s 心跳）。
    void _logChargingState(const char* reason) const;

    QVector<SupplyNode> mSupplies;
    QVector<Sample>     mSamples;

    std::string mClassName = "battery";
    json        mCfg;

    QString mStatus;
    QString mVoltage;
    QString mTemperature;
    QString mCurrent;

    struct Health {
        QString status;
        QString valid;
    } mHealth;

    struct Prediction {
        QString type;
        QString duration;
    } mPrediction;

    uint32 mAutoSuspendDuration;
    PerformanceMode mPerformance;

    // ── 返工需求 10：充电判定状态 ──
    QTimer mChargeTimer;               // 2s 轮询，UI 初始化前先算一次
    bool   mCharging{false};           // 交叉校验后的最终判定（图标/诊断用）
    bool   mCandidateCharging{false};  // 当前候选判定（去抖前）
    qint64 mCandidateSinceMs{0};       // 候选判定从何时起保持（去抖计时）
    qint64 mLastRefreshMs{0};          // 最近一次 _refreshCharging 的时刻，0 = 还没跑过
    qint64 mLastHeartbeatMs{0};        // 最近一次写心跳日志的时刻
    qint64 mLastChargingEvidenceMs{0}; // 最近一次出现"充电证据"的时刻（保持判定用）
    qint64 mLastHardOffMs{0}; // 最近一次因强反证熄灭的时刻（抑制滞后趋势马上重新点亮）

    QString mRawStatus;           // battery/status 原文
    QString mChargeEvidence;      // 判定依据
    QString mExternalPower;       // online=1 的供电节点名，"无" 表示没有外部供电
    QString mSupplyCharging;      // status=Charging/Full 的供电节点名（外部供电的另一种证据）
    bool    mCablePresent{false}; // 任一供电节点 present=1（双 C 线时可能只有它和电流可读）

    // 趋势（每次 _refreshCharging 更新）
    bool   mCapacityRising{false}; // capacity 最近在上升
    bool   mCounterRising{false};  // charge_counter 最近在上升（比 1% 容量细）
    bool   mCounterFalling{false}; // charge_counter 最近在下降
    bool   mVoltageRising{false};  // voltage_now 最近在上升（弱证据）
    bool   mHasCapacitySample{false};
    int    mLastCapacity{-1};
    qint64 mLastRiseMs{0};

    // 电流符号自校准。默认 current_now>0 = 充电（本机实测双 C 线充电 +335/+399mA）；
    // 一旦从 charge_counter / capacity 趋势/厂商 status 得到确凿的充放电状态且与默认相反，
    // 就翻转到正确约定并写日志。只在内存里，不需要配置项。
    bool    mCurrentPositiveMeansCharging{true};
    bool    mConventionCalibrated{false};
    QString mConventionSource;

    // 电流连续采样计数（3 采样同号才算"稳定"，用于保持/翻转，防止单个毛刺决定图标）。
    int    mCurrentChargingStreak{0};
    int    mCurrentDischargingStreak{0};
    qint64 mLastCurrentChargingMs{0};    // 最近一次"电流指向充电"的采样时刻（防陈旧 streak 残留）
    qint64 mLastCurrentDischargingMs{0}; // 最近一次"电流指向放电"的采样时刻

    QString mCounterPath;      // charge_counter 不存在时退回 charge_now（µAh）
    long    mChargeFullUah{0}; // charge_full（µAh），用于过滤 counter 复位造成的假趋势

    // 电池能力（启动时探测一次，避免每个周期都 stat）
    bool mHasCurrent{false};
    bool mHasCounter{false};
    bool mHasPower{false};
    bool mHasVoltage{false};
    bool mHasCapacity{false};
    bool mHasStatus{false};
    bool mHasChargeFull{false};
};

} // namespace mod
