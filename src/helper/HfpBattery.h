// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <QDBusConnection>
#include <QDBusContext>
#include <QDBusObjectPath>
#include <QDBusUnixFileDescriptor>
#include <QMap>
#include <QObject>
#include <QSet>
#include <QStringList>
#include <QTimer>
#include <QVariantMap>

namespace mod {

/**
 * @brief 自行实现 HFP AG（org.bluez.Profile1）并通过 HF Indicators(BIEV/IPHONEACCEV/XEVENT) 读耳机电池。
 *
 * 为什么需要它：本固件的厂商 bluetoothd 禁用了 battery 插件，Battery1 通常不存在；经典耳机唯一
 * 可靠的电量来源是 HFP AG 侧的 HF Indicators 上报。BlueZ 5.50 没有内置 AG，必须由外部 Profile1
 * 客户端注册（与 PulseAudio 同架构）。
 *
 * 连接策略（env 报告 §7.2 / HFP 报告 P0）：
 *  - 默认等耳机（HF）主动发起 SLC，NewConnection 是“通道已建立”的唯一可信信号；
 *  - ConnectProfile(111e) 仅作兜底：已连接稳定 >=10s、ServicesResolved、30s 无入站时才发起；
 *    每个 ACL 会话最多 2 次、间隔 >=60s，之后只等新 ACL / 用户刷新 / 耳机事件；
 *  - 每次尝试最多等 30s NewConnection（看门狗），成功回复 ≠ SLC 建立；
 *  - 自己关闭 RFCOMM 后补一次 DisconnectProfile(111e)，清掉 BlueZ 侧残留 conn，
 *    否则后续 ConnectProfile 会 EALREADY“成功”而永远等不到 NewConnection（电量永久未知死锁）；
 *  - 全局同时只允许 1 个无线电动作（activity().radioBusy）。
 */
class HfpBattery : public QObject, protected QDBusContext {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.bluez.Profile1")

public:
    explicit HfpBattery(const QDBusConnection& bus, QObject* parent = nullptr);
    ~HfpBattery() override;

    /// BlueZ owner 变化/启动时重载：关闭所有通道、重新注册 profile（1 次/owner）。
    void reset();
    /// connectable = 可主动发起 ConnectProfile 的设备（Paired && Connected && ServicesResolved）；
    /// known = 已配对/已连接的 HFP 设备（接受耳机主动建立的 HFP，不看 ServicesResolved）。
    void sync(const QSet<QString>& connectable, const QSet<QString>& known);
    /// 用户明确刷新（打开设置页/手动连接成功）：重置该 ACL 会话的尝试预算并立即尝试一次。
    void refreshNow();

    bool    registered() const { return mRegistered; }
    bool    hasLink() const { return !mConnections.isEmpty(); }
    QString diagnosticsSummary() const;
    QString diagnosticsFor(const QString& device) const;

public slots:
    void Release();
    void NewConnection(
        const QDBusObjectPath&        device,
        const QDBusUnixFileDescriptor& descriptor,
        const QVariantMap&            properties
    );
    void RequestDisconnection(const QDBusObjectPath& device);

signals:
    void batteryChanged(const QString& device, int level);

private:
    /// 一次 ACL 会话内的主动建链预算（env 报告 §4.5：≤2 次、间隔 >=60s、稳定 >=10s）。
    struct Session {
        qint64 startedAt     = 0;
        int    attempts      = 0;
        qint64 lastAttemptAt = 0;
        qint64 lastInboundAt = 0;
    };

    void registerProfile();
    void scheduleRegister(int delayMs);
    void connectDevice(const QString& device);
    void requestDisconnectProfile(const QString& device);
    void startDisconnectProfile(const QString& device);
    void pumpRadio();
    void closeDevice(const QString& device, bool deviceGone);
    void armTimer();
    void onRetryTimer();
    void idleScan();
    void scheduleNextAttemptIfAllowed(const QString& device, const char* reason);
    bool attemptAllowed(const QString& device, qint64* waitMs) const;

    QDBusConnection                      mBus;
    QString                              mOwner;
    bool                                 mRegistered      = false;
    bool                                 mRegisterPending = false;
    int                                  mRegisterFailures = 0;
    qint64                               mRegisterDue      = 0; ///< 0 = 无排程
    quint64                              mEpoch            = 0;
    QMap<QString, class HfpBatteryConnection*> mConnections;
    QSet<QString>                        mDevices;    ///< 可主动发起 ConnectProfile 的设备
    QSet<QString>                        mKnown;      ///< 已配对/已连接的 HFP 设备（接受入站）
    QSet<QString>                        mAttempted;  ///< 已尝试、等待 NewConnection/看门狗
    QSet<QString>                        mPending;    ///< ConnectProfile 在途
    QSet<QString>                        mPendingDisconnects; ///< radioBusy 时排队、优先补发的 DisconnectProfile
    QMap<QString, Session>               mSessions;
    QMap<QString, int>                   mFailures;
    QMap<QString, QString>               mLastError;
    QMap<QString, qint64>                mDue;
    // M3：每次尝试带 token，30s 看门狗只处理“仍是本次尝试且仍没通道”的超时。
    QMap<QString, quint64>               mAttemptTokens;
    quint64                              mNextAttemptToken = 0;
    QTimer                               mRetryTimer;
    QTimer                               mIdleTimer;
    QTimer                               mRegisterTimer;
    QTimer                               mDisconnectTimer; ///< 单飞槽被其它模块占用时，稍后重试排队中的断开
    bool                                 mRadioInFlight = false; ///< 本对象当前持有 activity().radioBusy
    // 诊断计数（供 [BT电量] 诊断与现场判断“是没建链还是没上报”）。
    int                                  mProfileAttempts = 0;
    int                                  mNewConnections  = 0;
    int                                  mRejects         = 0;
    bool                                 mExported        = false;
};

} // namespace mod
