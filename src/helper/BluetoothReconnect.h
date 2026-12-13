// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include "common/service/Logger.h"

#include <QDBusConnection>
#include <QDBusMessage>
#include <QMap>
#include <QObject>
#include <QTimer>
#include <QVariantMap>
#include <memory>

namespace mod {

/**
 * @brief 已配对蓝牙耳机的主动重连（用户需求 8，第二轮收紧）。
 *
 * 背景：BlueZ 5.50 对经典 BR/EDR 耳机不会由主机侧发起连接（src/device.c:1510
 * device_set_auto_connect() 只对 LE 生效；5.50 Device1 也没有 AutoConnect 属性），
 * 所以耳机能否回连取决于它自己最后连过哪台主机。PenMods 需要显式调 Device1.Connect()。
 *
 * 第二轮验收反馈：设备蓝牙会“自动关闭”，尤其是耳机主动连接设备时。本模块**没有任何**
 * Adapter1.Powered / Trusted 写操作（只在快照/PropertiesChanged 里读 Powered），所以关闭
 * 适配器的不是本模块；但第一版的重连节奏过于积极（失败后 10s 起无限退避、最长每 5 分钟一次，
 * 且 HFP 电池重试叠加），会持续扰动厂商蓝牙栈/厂商 BlueToothManager。第二轮按“尽量不打扰”
 * 重写：
 *  - 只在 Adapter1.Powered == true 且已稳定 >= 5s 时动作；**绝不**写 Powered/Trusted，
 *    绝不重启 bluetoothd；
 *  - 观察到 Powered=false / org.bluez 消失 → 立即逻辑取消在途 Connect、清空所有排程并写日志，
 *    不再做任何主动操作，直到适配器重新上电；
 *  - 同一时刻最多一个 Device1.Connect（在途时其它设备等待；45s 无回复按超时逻辑取消）；
 *  - UI 完成后 25s 才做首轮（给厂商栈/UI 初始化留时间），多设备串行间隔 5s；
 *  - 每个设备每轮最多 3 次失败：失败后 30s / 120s 再试，第 3 次失败即停止本轮，直到
 *    该设备从 BlueZ 消失后重新出现、适配器重新上电、或设备真正连上（Connected=true 会重置）；
 *  - InProgress（另一端正在连）不计为失败，30s 后再看，最多 2 次；
 *  - 只在没有任何音频设备已连接时动作，避免多耳机互相拉扯；
 *  - 与 HfpBattery 通过 helper/BluetoothActivity.h 互斥：重连在途时 HFP 不发起 ConnectProfile。
 *
 * 设备端日志 tag：BluetoothReconnect
 * （`grep -E "BluetoothReconnect|主动连接" /userdata/applog/DictPen_*.log`）。
 */
class BluetoothReconnect : public QObject, private Logger {
    Q_OBJECT

public:
    /// UI 初始化阶段调用一次；QCoreApplication 必须已存在（QtDBus 依赖事件循环）。
    static void startOnce(const QDBusConnection& bus);

    ~BluetoothReconnect() override;

private slots:
    void onBluezSignal(const QDBusMessage& message);

private:
    struct Device {
        QVariantMap props;               ///< 最近一次合并后的 org.bluez.Device1 属性
        QString     address;             ///< 设备地址（大写），用于日志
        QString     name;                ///< Alias 优先，其次 Name，用于日志
        bool        paired    = false;
        bool        connected = false;
        bool        blocked   = false;
        bool        audio     = false;   ///< UUID 含 A2DP/HFP/HSP/AVRCP 端点
        bool        inFlight  = false;   ///< 正在等待本设备 Connect() 返回
        int         attempts  = 0;       ///< 本轮失败次数（>= kMaxFailuresPerRound 即停）
        int         softRetries = 0;     ///< InProgress 等“不是失败”的重试次数
        qint64      nextAttempt = 0;     ///< 下次尝试时间（epoch ms），0=未安排
        qint64      connectedAt = 0;     ///< 本次 Connected 起始时间（epoch ms）
    };

    explicit BluetoothReconnect(const QDBusConnection& bus);

    void reload();
    void consumeSignal(const QDBusMessage& message);
    void addDevice(const QString& path, const QVariantMap& props);
    void mergeDevice(const QString& path, const QVariantMap& changed, const QStringList& invalidated);
    void removeDevice(const QString& path);
    void addAdapter(const QString& path, const QVariantMap& props);
    void mergeAdapter(const QString& path, const QVariantMap& changed, const QStringList& invalidated);
    void clearObjects(const char* reason);

    void scheduleStartupRound(int delayMs);
    void scheduleCandidate(Device& device, int delayMs);
    void arm();
    void fire();
    void attempt(const QString& path);
    void abortAttempt(const char* reason, bool countAsFailure);
    void onAdapterOffline(const char* reason);
    void onAdapterOnline(const char* reason, bool firstKnowledge);

    bool candidate(const Device& device) const;
    bool anyAudioConnected() const;
    bool anyInFlight() const;
    bool adapterPowered() const;
    bool adapterStable() const;
    static bool audioDevice(const QVariant& uuids);
    static int  backoffMs(int failures);

    std::unique_ptr<QDBusConnection> mBus;
    QMap<QString, Device>            mDevices;
    QMap<QString, QVariantMap>       mAdapters;
    QMap<QString, int>               mPowerCycleConnects; ///< 每设备每上电周期 Connect 次数（≤3）
    QList<QDBusMessage>              mQueuedSignals;
    QTimer                           mTimer;
    QTimer                           mIdleTimer;      ///< 低频兜底：消费用户刷新事件/补排程，不访问 D-Bus
    QString                          mInFlightPath;      ///< 同一时刻只允许一个 Connect
    quint64                          mAttemptEpoch  = 0; ///< 逻辑取消在途 Connect 的代号
    quint64                          mRadioOwner    = 0; ///< 当前持有 activity().radioBusy 的尝试代号
    quint64                          mEpoch         = 0;
    qint64                           mPoweredSince  = 0; ///< Powered=true 的起始时间
    qint64                           mArmedTargetMs    = 0; ///< 当前单次定时器的绝对目标时间
    int                              mSnapshotTries = 0;
    bool                             mLoading       = false;
    bool                             mStarted       = false;
    bool                             mAutoReconnect = true;
    bool                             mAdapterOnline = false; ///< 最近一次已知 Powered
};

} // namespace mod
