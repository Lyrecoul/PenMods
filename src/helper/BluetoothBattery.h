// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

#include "common/service/Singleton.h"

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QMap>
#include <QObject>
#include <QSet>
#include <QTimer>
#include <QVariantMap>

namespace mod {
class HfpBattery;

using BluetoothInterfaces = QMap<QString, QVariantMap>;
using BluetoothObjects    = QMap<QDBusObjectPath, BluetoothInterfaces>;

// Only connected devices with a measured value appear in percentages (address -> 0..100).
// Missing entries mean unknown, never zero. D-Bus is started after QCoreApplication exists.
//
// 来源与新鲜度（审计 M10）：每个来源各自记时间戳，publish 选“最新的一次测量”；
// 旧 Battery1 不再永久压住新的 HFP/GATT。last-known 是独立数据（M11），不混进 percentages。
class BluetoothBattery : public QObject, public Singleton<BluetoothBattery> {
    Q_OBJECT
    Q_PROPERTY(QVariantMap percentages READ percentages NOTIFY percentagesChanged)
    Q_PROPERTY(QVariantMap names READ names NOTIFY namesChanged)
    /// MAC -> 电量来源（battery1/hfp/gatt）。QML 可据此做提示；live 值缺失时看 lastKnown。
    Q_PROPERTY(QVariantMap sources READ sources NOTIFY percentagesChanged)
    /// MAC -> 上次有效电量（独立于 live；仅当 percentages 里没有该 MAC 时由 QML 显示“上次 N%”）。
    Q_PROPERTY(QVariantMap lastKnown READ lastKnown NOTIFY lastKnownChanged)
    /// MAC -> last-known 的年龄（毫秒）；QML 可选显示“X 分钟前”。
    Q_PROPERTY(QVariantMap lastKnownAges READ lastKnownAges NOTIFY lastKnownChanged)

public:
    void               start(const QDBusConnection& bus);
    /// 立即主动刷新一次电量（设置页打开、手动连接成功后由 QML 调用）。
    Q_INVOKABLE void   refreshNow();
    /// 诊断：每设备各来源（Battery1/GATT/HFP/last-known）与最近失败原因（纯文本，可直接 console.log）。
    Q_INVOKABLE QString batteryDiagnostics();
    /// 测试/诊断用：某 MAC 的 last-known 时间戳（epoch ms；无记录返回 0）。
    Q_INVOKABLE qint64  lastKnownTime(const QString& address) const;
    const QVariantMap& percentages() const { return mPercentages; }
    const QVariantMap& names() const { return mNames; }
    QVariantMap        sources() const;
    QVariantMap        lastKnown() const;
    QVariantMap        lastKnownAges() const;
    ~BluetoothBattery() override;

signals:
    void percentagesChanged();
    void namesChanged();
    void lastKnownChanged();

private slots:
    void onBluezSignal(const QDBusMessage& message);

private:
    friend Singleton<BluetoothBattery>;
    BluetoothBattery();

    /// 一次电量候选（来源 + 测量时间 + 优先级）。
    struct Choice {
        int     level    = -1;
        QString source;
        qint64  at       = 0;
        int     priority = 0;
    };

    void    reload();
    void    consumeSignal(const QDBusMessage& message);
    void    publish();
    Choice  chooseSource(const QString& path) const;
    void    clearBattery1(const QString& path);
    void    clearGattValues(const QString& path);
    void    clearDeviceCache(const QString& path);
    void    getProperties(const QString& path, const QString& interface);
    void    refreshMeasurements(bool userInitiated);
    void    periodicRefresh();
    void    cleanupStaleRequests();
    void    readGatt(const QString& path);
    void    notifyGatt(const QString& path);
    QString batteryDevice(const QString& characteristic) const;
    bool    connected(const QString& device) const;
    bool    currentRequest(const QString& key, quint64 token, quint64 epoch) const;
    // last-known 持久化：/userdata/PenMods/bt-battery.json（MAC -> {value, ts}）。
    void        loadLastKnown();
    void        saveLastKnown();
    void        scheduleSaveLastKnown();
    void        rememberFresh(const QString& address, int level, qint64 measuredAt);
    QString     lastKnownFilePath() const;

    std::unique_ptr<QDBusConnection>   mBus;
    std::unique_ptr<HfpBattery>        mHfp;
    QMap<QString, int>                 mHfpLevels;   ///< path -> HFP 上报值
    QMap<QString, qint64>              mHfpAt;       ///< path -> HFP 最近上报时间
    QMap<QString, qint64>              mBattery1At;  ///< path -> Battery1 最近一次有效 Percentage 时间
    QMap<QString, qint64>              mGattAt;      ///< characteristic -> 最近一次有效 GATT 值时间
    QMap<QString, BluetoothInterfaces> mObjects;
    QMap<QString, quint64>             mRequests;
    QMap<QString, qint64>              mRequestAt;   ///< request key -> 发起时间（超时清理用）
    QMap<QString, int>                 mRequestRetries; ///< request key -> 已重试次数（GetAll 失败 2/5/15s 重试）
    QSet<QString>                      mReadAttempted;
    QSet<QString>                      mNotifyAttempted;
    QVariantMap                        mPercentages;
    QVariantMap                        mNames;
    QMap<QString, QString>             mPublishedSource; ///< MAC -> 上次发布来源（日志/诊断）
    QList<QDBusMessage>                mQueuedSignals;
    QSet<QString>                      mLastHfpConnectable; ///< 上次 sync 给 HFP 的“可发起”集合
    QSet<QString>                      mLastHfpKnown;       ///< 上次 sync 给 HFP 的“已知配对/已连接”集合
    QTimer                             mRefreshTimer;
    QTimer                             mSaveTimer;
    QMap<QString, int>                 mKnownLevel;    ///< MAC -> 最近一次有效电量（last-known）
    QMap<QString, qint64>              mKnownTime;     ///< MAC -> 该电量的测量时间（只在真正新测量时更新）
    QSet<QString>                      mKnownPersisted;///< 已写入磁盘的 MAC（诊断用）
    quint64                            mEpoch           = 0;
    quint64                            mNextRequest     = 0;
    int                                mReloadRetries   = 0;
    bool                               mLoading         = false;
};

} // namespace mod

Q_DECLARE_METATYPE(mod::BluetoothInterfaces)
Q_DECLARE_METATYPE(mod::BluetoothObjects)
