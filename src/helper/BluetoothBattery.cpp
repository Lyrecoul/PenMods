// SPDX-License-Identifier: GPL-3.0-only
#include "helper/BluetoothBattery.h"
#include "helper/BluetoothActivity.h"
#include "helper/HfpBattery.h"

#include <QDateTime>
#include <QDBusArgument>
#include <QDBusMetaType>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QSaveFile>
#include <QStringList>
#include <QTimer>

#include <algorithm>

namespace mod {
namespace {
const QString kDevice         = QStringLiteral("org.bluez.Device1");
const QString kBattery        = QStringLiteral("org.bluez.Battery1");
const QString kService        = QStringLiteral("org.bluez.GattService1");
const QString kCharacteristic = QStringLiteral("org.bluez.GattCharacteristic1");
const QString kProperties     = QStringLiteral("org.freedesktop.DBus.Properties");
const QString kManager        = QStringLiteral("org.freedesktop.DBus.ObjectManager");
const QString kHfpUuid        = QStringLiteral("0000111e-0000-1000-8000-00805f9b34fb");

// 主动刷新间隔：Battery1 只在变化时发 PropertiesChanged，读型 BAS 没有通知，
// HFP 电量也只在耳机上报时更新。每分钟主动 Get 一次可以把“首次读取失败/通知丢失”
// 自愈，避免设置页一直显示“电量未知”。一次 GetAll/ReadValue 的 D-Bus 开销可以忽略。
constexpr int kRefreshIntervalMs = 60000;
// 请求悬挂清理：10s 没回复就丢掉请求标记，让 60s 周期刷新可以重新发起。
constexpr int kRequestTimeoutMs = 10000;
// GetAll 失败重试（M8）：2s / 5s / 15s，最多 3 次。
constexpr int kGetAllRetryDelays[] = {2000, 5000, 15000};
// reload/GetManagedObjects 失败重试（M8）：2s / 5s / 15s。
constexpr int kReloadRetryDelays[] = {2000, 5000, 15000};
// StartNotify 失败重试（M7）：5 分钟后重新发布，让 publish 再次尝试 StartNotify。
constexpr int kNotifyRetryMs = 300000;

// last-known 持久化（task-16/M11）：耳机通常只在电量变化时才发 AT+BIEV/AT+IPHONEACCEV，
// 首次连接/重连后可能长时间没有新值。这里按 MAC 记住最近一次有效电量与“测量时间”，
// 作为独立于 live 的数据供 QML 在 live 缺失时显示“上次 N%”。
constexpr int    kMaxKnownDevices   = 64;
constexpr int    kSaveDelayMs       = 5000;
constexpr qint64 kKnownMaxAgeMs     = 24LL * 3600 * 1000; // env 报告建议 24h TTL：超期显示未知，不显示几天前的旧值
constexpr qint64 kMaxLastKnownBytes = 64 * 1024;

bool isMacAddress(const QString& address) {
    if (address.size() != 17) return false;
    for (int i = 0; i < 17; ++i) {
        const QChar c = address.at(i);
        if (i % 3 == 2) {
            if (c != QLatin1Char(':')) return false;
        } else if (!c.isDigit() && !(c.toUpper() >= QLatin1Char('A') && c.toUpper() <= QLatin1Char('F'))) {
            return false;
        }
    }
    return true;
}

bool uuidIs(const QVariant& value, const char* shortUuid) {
    return value.toString().compare(
               QString::fromLatin1(shortUuid) + QStringLiteral("-0000-1000-8000-00805f9b34fb"),
               Qt::CaseInsensitive
           )
        == 0;
}

int percentage(const QVariant& value) {
    bool      ok     = false;
    const int result = value.toInt(&ok);
    return ok && result >= 0 && result <= 100 ? result : -1;
}

int bytePercentage(const QByteArray& bytes) {
    if (bytes.size() != 1) return -1;
    const int level = static_cast<unsigned char>(bytes.at(0));
    return level <= 100 ? level : -1;
}

QDBusMessage call(const QString& path, const QString& interface, const QString& method) {
    return QDBusMessage::createMethodCall(QStringLiteral("org.bluez"), path, interface, method);
}
} // namespace

BluetoothBattery::BluetoothBattery() = default;
BluetoothBattery::~BluetoothBattery() {
    // 退出前把尚未落盘的 last-known 写掉（最多一批，5s 节流内的改动）。
    if (mSaveTimer.isActive()) saveLastKnown();
    // mHfp 声明在 mHfpLevels/mHfpAt 之前，按成员逆序析构会在两个 map 之后才销毁它；
    // HfpBattery 析构会同步发 batteryChanged(-1)，届时 lambda 访问已销毁的 map 就是 UB。
    // 先断开信号并显式销毁 mHfp，保证所有上报都发生在 map 生命周期内。
    if (mHfp) {
        QObject::disconnect(mHfp.get(), nullptr, this, nullptr);
        mHfp.reset();
    }
}

void BluetoothBattery::start(const QDBusConnection& bus) {
    if (mBus) return;
    qDBusRegisterMetaType<BluetoothInterfaces>();
    qDBusRegisterMetaType<BluetoothObjects>();
    mBus = std::make_unique<QDBusConnection>(bus);
    mHfp = std::make_unique<HfpBattery>(bus);
    connect(mHfp.get(), &HfpBattery::batteryChanged, this, [this](const QString& path, int level) {
        const int previous = mHfpLevels.value(path, -1);
        if (level >= 0) {
            // 不要求 connected(path)==true：断开与本上报竞争时不要把最后一次有效值丢掉
            // （真正的断开由 HfpBattery 的 -1 与 sync() 清理）。
            mHfpLevels.insert(path, level);
            mHfpAt.insert(path, QDateTime::currentMSecsSinceEpoch());
        } else {
            mHfpLevels.remove(path);
            mHfpAt.remove(path);
        }
        if (level >= 0 && level != previous) {
            const QString address = mObjects.value(path).value(kDevice).value(QStringLiteral("Address")).toString().toUpper();
            if (!address.isEmpty())
                qInfo("[BT电量] %s 电量 %d%%（来源 HFP 上报）", address.toUtf8().constData(), level);
        }
        if (!mLoading) publish();
    });
    mBus->connect(
        QStringLiteral("org.bluez"),
        QStringLiteral("/"),
        kManager,
        QStringLiteral("InterfacesAdded"),
        this,
        SLOT(onBluezSignal(QDBusMessage))
    );
    mBus->connect(
        QStringLiteral("org.bluez"),
        QStringLiteral("/"),
        kManager,
        QStringLiteral("InterfacesRemoved"),
        this,
        SLOT(onBluezSignal(QDBusMessage))
    );
    mBus->connect(
        QStringLiteral("org.bluez"),
        QString(),
        kProperties,
        QStringLiteral("PropertiesChanged"),
        this,
        SLOT(onBluezSignal(QDBusMessage))
    );
    mBus->connect(
        QStringLiteral("org.freedesktop.DBus"),
        QStringLiteral("/org/freedesktop/DBus"),
        QStringLiteral("org.freedesktop.DBus"),
        QStringLiteral("NameOwnerChanged"),
        this,
        SLOT(onBluezSignal(QDBusMessage))
    );
    loadLastKnown();
    mSaveTimer.setSingleShot(true);
    connect(&mSaveTimer, &QTimer::timeout, this, [this]() { saveLastKnown(); });
    reload();
    mRefreshTimer.setInterval(kRefreshIntervalMs);
    connect(&mRefreshTimer, &QTimer::timeout, this, [this]() { periodicRefresh(); });
    mRefreshTimer.start();
}

void BluetoothBattery::reload() {
    const quint64 epoch = ++mEpoch;
    mLoading            = true;
    mHfpLevels.clear();
    mHfpAt.clear();
    mBattery1At.clear();
    mGattAt.clear();
    mHfp->reset();
    mObjects.clear();
    mRequests.clear();
    mRequestAt.clear();
    mRequestRetries.clear();
    mReadAttempted.clear();
    mNotifyAttempted.clear();
    mQueuedSignals.clear();
    mLastHfpConnectable.clear();
    mLastHfpKnown.clear();
    if (!mPercentages.isEmpty()) {
        mPercentages.clear();
        emit percentagesChanged();
    }
    if (!mNames.isEmpty()) {
        mNames.clear();
        emit namesChanged();
    }
    auto* watcher = new QDBusPendingCallWatcher(
        mBus->asyncCall(call(QStringLiteral("/"), kManager, QStringLiteral("GetManagedObjects"))),
        this
    );
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, epoch](QDBusPendingCallWatcher* pending) {
        QDBusPendingReply<BluetoothObjects> reply = *pending;
        pending->deleteLater();
        if (epoch != mEpoch) return;
        mLoading = false;
        if (reply.isError()) {
            // M8：GetManagedObjects 失败要重试（2/5/15s），否则已连接设备可能长期不在 map 里。
            if (mReloadRetries < 3) {
                const int delay = bluetooth::btScaled(kReloadRetryDelays[mReloadRetries]);
                ++mReloadRetries;
                qInfo(
                    "[BT电量] 读取 BlueZ 对象失败（%s），%d ms 后重试",
                    reply.error().message().toUtf8().constData(),
                    delay
                );
                QTimer::singleShot(delay, this, [this, epoch]() {
                    // 期间已有新的 reload（org.bluez 重新出现）：旧的失败重试必须作废，
                    // 否则它会再清一遍 mQueuedSignals，丢掉“重连/断开”等已排队信号。
                    if (epoch != mEpoch) return;
                    reload();
                });
            } else {
                qInfo("[BT电量] 读取 BlueZ 对象连续失败，等待 org.bluez 变化：%s", reply.error().message().toUtf8().constData());
            }
            return;
        }
        mReloadRetries       = 0;
        const qint64 now     = QDateTime::currentMSecsSinceEpoch();
        const auto   objects = reply.value();
        for (auto it = objects.cbegin(); it != objects.cend(); ++it) {
            const QString path = it.key().path();
            mObjects.insert(path, it.value());
            // 快照里的值视为“刚收到”，给来源时间戳，否则新鲜度比较会把它们当作最旧。
            const auto interfaces = it.value();
            if (interfaces.contains(kBattery) && percentage(interfaces.value(kBattery).value(QStringLiteral("Percentage"))) >= 0)
                mBattery1At.insert(path, now);
            if (interfaces.contains(kCharacteristic) && bytePercentage(interfaces.value(kCharacteristic).value(QStringLiteral("Value")).toByteArray()) >= 0)
                mGattAt.insert(path, now);
        }
        const auto queued = std::move(mQueuedSignals);
        mQueuedSignals.clear();
        for (const auto& message : queued) consumeSignal(message);
        publish();
    });
}

void BluetoothBattery::onBluezSignal(const QDBusMessage& message) {
    const auto args = message.arguments();
    if (message.member() == QStringLiteral("NameOwnerChanged")) {
        if (args.size() == 3 && args.at(0).toString() == QStringLiteral("org.bluez")) {
            mReloadRetries = 0;
            reload();
        }
        return;
    }
    if (mLoading) {
        mQueuedSignals.append(message);
        return;
    }
    consumeSignal(message);
    publish();
}

bool BluetoothBattery::connected(const QString& device) const {
    return mObjects.value(device).value(kDevice).value(QStringLiteral("Connected")).toBool();
}

QString BluetoothBattery::batteryDevice(const QString& characteristic) const {
    const auto props = mObjects.value(characteristic).value(kCharacteristic);
    if (!uuidIs(props.value(QStringLiteral("UUID")), "00002a19")) return {};
    const QString service      = qvariant_cast<QDBusObjectPath>(props.value(QStringLiteral("Service"))).path();
    const auto    serviceProps = mObjects.value(service).value(kService);
    if (!uuidIs(serviceProps.value(QStringLiteral("UUID")), "0000180f")) return {};
    const QString device = qvariant_cast<QDBusObjectPath>(serviceProps.value(QStringLiteral("Device"))).path();
    // Follow both explicit parent references, not an address guessed from a characteristic name.
    if (!service.startsWith(device + QLatin1Char('/')) || !characteristic.startsWith(service + QLatin1Char('/'))
        || !mObjects.value(device).contains(kDevice))
        return {};
    return device;
}

// M4/M9：只清 Battery1 的 Percentage，不动 HFP/GATT。
void BluetoothBattery::clearBattery1(const QString& path) {
    auto object = mObjects.find(path);
    if (object != mObjects.end() && object->contains(kBattery)) (*object)[kBattery].remove(QStringLiteral("Percentage"));
    mBattery1At.remove(path);
}

// M4/M9：只在设备断开或该特征本身被移除时清 GATT Value。
void BluetoothBattery::clearGattValues(const QString& path) {
    for (auto it = mObjects.begin(); it != mObjects.end(); ++it) {
        if (it.key() != path && !it.key().startsWith(path + QLatin1Char('/'))) continue;
        if (!it.value().contains(kCharacteristic)) continue;
        it.value()[kCharacteristic].remove(QStringLiteral("Value"));
        mGattAt.remove(it.key());
        mReadAttempted.remove(it.key());
        mNotifyAttempted.remove(it.key());
        const QString key = it.key() + QStringLiteral("|read");
        mRequests.remove(key);
        mRequestAt.remove(key);
        mRequestRetries.remove(key);
    }
}

void BluetoothBattery::clearDeviceCache(const QString& path) {
    clearBattery1(path);
    clearGattValues(path);
    // HFP 值不在这里清：M4 要求只由 HfpBattery 的 batteryChanged(-1) 清。
    // 设备断开时 sync() 会关闭 HFP 通道并发出 -1。
}

void BluetoothBattery::consumeSignal(const QDBusMessage& message) {
    const auto args = message.arguments();
    if (message.member() == QStringLiteral("InterfacesAdded") && args.size() == 2) {
        const QString path       = qvariant_cast<QDBusObjectPath>(args.at(0)).path();
        const auto    interfaces = qdbus_cast<BluetoothInterfaces>(args.at(1));
        for (auto it = interfaces.cbegin(); it != interfaces.cend(); ++it) mObjects[path].insert(it.key(), it.value());
        const qint64 now   = QDateTime::currentMSecsSinceEpoch();
        const auto   props = mObjects.value(path);
        if (interfaces.contains(kBattery)) {
            const int level = percentage(mObjects.value(path).value(kBattery).value(QStringLiteral("Percentage")));
            if (level >= 0) mBattery1At.insert(path, now);
            else mBattery1At.remove(path);
        }
        if (interfaces.contains(kCharacteristic)) {
            const auto bytes = mObjects.value(path).value(kCharacteristic).value(QStringLiteral("Value")).toByteArray();
            if (bytePercentage(bytes) >= 0) mGattAt.insert(path, now);
            else mGattAt.remove(path);
        }
        // BlueZ 的发布顺序不固定：Device1 与 Battery1 可能分两次到达，迟到的 Battery1 不会触发
        // Connected 的 PropertiesChanged。这里两种顺序都补一次 GetAll，避免电量停在“未知”。
        if (props.contains(kDevice) && connected(path) && props.contains(kBattery)
            && !props.value(kBattery).contains(QStringLiteral("Percentage")))
            getProperties(path, kBattery);
    } else if (message.member() == QStringLiteral("InterfacesRemoved") && args.size() == 2) {
        const QString path       = qvariant_cast<QDBusObjectPath>(args.at(0)).path();
        const auto    interfaces = args.at(1).toStringList();
        // M4/M9：按接口类型分别清理，不再“任何一个接口消失就把 HFP/GATT 全清掉”。
        if (interfaces.contains(kDevice)) {
            clearDeviceCache(path);
        } else if (interfaces.contains(kBattery)) {
            clearBattery1(path);
        }
        if (interfaces.contains(kCharacteristic)) {
            mGattAt.remove(path);
            mReadAttempted.remove(path);
            mNotifyAttempted.remove(path);
            const QString key = path + QStringLiteral("|read");
            mRequests.remove(key);
            mRequestAt.remove(key);
            mRequestRetries.remove(key);
        }
        for (const auto& interface : interfaces) mObjects[path].remove(interface);
        if (mObjects.value(path).isEmpty()) mObjects.remove(path);
    } else if (message.member() == QStringLiteral("PropertiesChanged") && args.size() == 3) {
        const QString path      = message.path();
        const QString interface = args.at(0).toString();
        if (!mObjects.value(path).contains(interface)) return;
        const auto changed        = qdbus_cast<QVariantMap>(args.at(1));
        const auto invalidated    = args.at(2).toStringList();
        const QString requestKey  = path + QLatin1Char('|') + interface;
        const bool refreshPending = mRequests.remove(requestKey) > 0;
        mRequestAt.remove(requestKey);
        mRequestRetries.remove(requestKey);
        auto& props = mObjects[path][interface];
        for (auto it = changed.cbegin(); it != changed.cend(); ++it) {
            // M5：畸形的 GATT Value（长度≠1 或 >100）不写入缓存，保留上一次有效值；
            // invalidated 的 Value 同样保留，等 ReadValue 重读成功后覆盖。
            if (interface == kCharacteristic && it.key() == QStringLiteral("Value")
                && bytePercentage(it.value().toByteArray()) < 0)
                continue;
            props.insert(it.key(), it.value());
        }
        for (const auto& name : invalidated) {
            if (interface == kCharacteristic && name == QStringLiteral("Value")) continue;
            props.remove(name);
        }
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        if (interface == kDevice) {
            const bool connectionChanged =
                changed.contains(QStringLiteral("Connected")) || invalidated.contains(QStringLiteral("Connected"));
            if (connectionChanged) {
                if (!connected(path)) {
                    // 真断开：清 Battery1/GATT 缓存；HFP 值等 HfpBattery 的 -1。
                    clearDeviceCache(path);
                } else if (mObjects.value(path).contains(kBattery)) {
                    getProperties(path, kBattery);
                }
            }
            // A20/M8：Connected 失效或已有被延迟的刷新时重取 Device1 属性（token 防迟到覆盖）。
            if (invalidated.contains(QStringLiteral("Connected")) || refreshPending) getProperties(path, kDevice);
        } else if (interface == kBattery) {
            if (props.contains(QStringLiteral("Percentage")) && percentage(props.value(QStringLiteral("Percentage"))) >= 0)
                mBattery1At.insert(path, now);
            else
                mBattery1At.remove(path);
            if (refreshPending || !invalidated.isEmpty()) getProperties(path, kBattery);
        } else if (interface == kCharacteristic) {
            const int readKey = 0;
            Q_UNUSED(readKey);
            mRequests.remove(path + QStringLiteral("|read"));
            mRequestAt.remove(path + QStringLiteral("|read"));
            mRequestRetries.remove(path + QStringLiteral("|read"));
            if (changed.contains(QStringLiteral("Value")) || invalidated.contains(QStringLiteral("Value"))) {
                const auto bytes = props.value(QStringLiteral("Value")).toByteArray();
                if (!invalidated.contains(QStringLiteral("Value")) && bytePercentage(bytes) >= 0) mGattAt.insert(path, now);
                // M5：invalidated 时保留旧值，并立即重读（读型特征）。
                if (invalidated.contains(QStringLiteral("Value"))) {
                    const auto flags = props.value(QStringLiteral("Flags")).toStringList();
                    if (flags.contains(QStringLiteral("read")) && connected(batteryDevice(path))) {
                        mReadAttempted.remove(path);
                        readGatt(path);
                    }
                }
            }
            if (refreshPending || !invalidated.isEmpty()) getProperties(path, interface);
        } else if (refreshPending || !invalidated.isEmpty()) {
            getProperties(path, interface);
        }
    }
}

bool BluetoothBattery::currentRequest(const QString& key, quint64 token, quint64 epoch) const {
    return epoch == mEpoch && mRequests.value(key) == token;
}

void BluetoothBattery::getProperties(const QString& path, const QString& interface) {
    const QString key   = path + QLatin1Char('|') + interface;
    const quint64 token = ++mNextRequest, epoch = mEpoch;
    const qint64  now   = QDateTime::currentMSecsSinceEpoch();
    mRequests.insert(key, token);
    mRequestAt.insert(key, now);
    auto request = call(path, kProperties, QStringLiteral("GetAll"));
    request << interface;
    auto* watcher = new QDBusPendingCallWatcher(mBus->asyncCall(request), this);
    connect(
        watcher,
        &QDBusPendingCallWatcher::finished,
        this,
        [this, path, interface, key, token, epoch](QDBusPendingCallWatcher* pending) {
            QDBusPendingReply<QVariantMap> reply = *pending;
            pending->deleteLater();
            // 迟到的回复不能清掉“更新的那次请求”的记录，否则后续回复会被当成过期而丢弃。
            if (!currentRequest(key, token, epoch)) return;
            mRequests.remove(key);
            mRequestAt.remove(key);
            if (reply.isError() || !mObjects.value(path).contains(interface)) {
                // M8：GetAll 失败按 2/5/15s 重试（仍然存在且已连接时才重试）。
                if (reply.isError()) {
                    const int attempt = mRequestRetries.value(key);
                    if (attempt < 3 && mObjects.value(path).contains(interface)
                        && (interface != kDevice || connected(path))) {
                        const int delay = bluetooth::btScaled(kGetAllRetryDelays[attempt]);
                        mRequestRetries.insert(key, attempt + 1);
                        qInfo(
                            "[BT电量] GetAll(%s) 失败（%s），%d ms 后重试（%d/3）",
                            interface.toUtf8().constData(),
                            reply.error().message().toUtf8().constData(),
                            delay,
                            attempt + 1
                        );
                        QTimer::singleShot(delay, this, [this, path, interface]() { getProperties(path, interface); });
                    }
                }
                return;
            }
            mRequestRetries.remove(key);
            const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
            if (interface == kDevice) {
                mObjects[path][interface] = reply.value();
                if (!connected(path)) clearDeviceCache(path);
                else if (mObjects.value(path).contains(kBattery)) getProperties(path, kBattery);
            } else if (interface == kBattery) {
                // M4/A5：GetAll 若没有 Percentage，保留旧值（并让时间戳变旧），而不是直接抹掉。
                auto merged = reply.value();
                const int own = percentage(merged.value(QStringLiteral("Percentage")));
                if (own >= 0) {
                    mBattery1At.insert(path, nowMs);
                } else if (mObjects.value(path).value(kBattery).contains(QStringLiteral("Percentage"))) {
                    merged.insert(QStringLiteral("Percentage"), mObjects.value(path).value(kBattery).value(QStringLiteral("Percentage")));
                }
                mObjects[path][interface] = merged;
            } else if (interface == kCharacteristic) {
                mObjects[path][interface] = reply.value();
                if (bytePercentage(mObjects.value(path).value(kCharacteristic).value(QStringLiteral("Value")).toByteArray()) >= 0)
                    mGattAt.insert(path, nowMs);
            } else {
                mObjects[path][interface] = reply.value();
            }
            publish();
        }
    );
}

void BluetoothBattery::refreshNow() {
    refreshMeasurements(true);
    // 用户打开设置页/手动连接成功时把诊断打到 applog（[BT电量] 前缀），
    // 便于用户只把日志贴回来就能看到每台设备各来源与最近失败原因。
    qInfo("[BT电量] 诊断（用户刷新）:\n%s", batteryDiagnostics().toUtf8().constData());
}

void BluetoothBattery::refreshMeasurements(bool userInitiated) {
    if (!mBus) return;
    // 1) Battery1：接口存在时主动 GetAll 一次（缺失的 Percentage 会被补上/保留旧值）。
    for (auto it = mObjects.cbegin(); it != mObjects.cend(); ++it) {
        if (!it.value().contains(kDevice) || !connected(it.key())) continue;
        if (!it.value().contains(kBattery)) continue;
        const QString key = it.key() + QLatin1Char('|') + kBattery;
        if (!mRequests.contains(key)) getProperties(it.key(), kBattery);
    }
    // 2) GATT 电池服务：只有 read 属性的特征（常见于厂商固件）必须主动读，StartNotify 不可用。
    for (auto it = mObjects.cbegin(); it != mObjects.cend(); ++it) {
        if (!it.value().contains(kCharacteristic)) continue;
        const QString device = batteryDevice(it.key());
        if (device.isEmpty() || !connected(device)) continue;
        const auto flags = it.value().value(kCharacteristic).value(QStringLiteral("Flags")).toStringList();
        if (!flags.contains(QStringLiteral("read"))) continue;
        if (mRequests.contains(it.key() + QStringLiteral("|read"))) continue;
        readGatt(it.key());
    }
    // 3) HFP：只在用户明确刷新时立即重试；周期刷新不主动触发 ConnectProfile。
    if (userInitiated) mHfp->refreshNow();
}

void BluetoothBattery::periodicRefresh() {
    cleanupStaleRequests();
    if (bluetooth::activity().adapterOff) return;
    bool anyConnected = false;
    for (auto it = mObjects.cbegin(); it != mObjects.cend(); ++it) {
        if (it.value().contains(kDevice) && connected(it.key())) {
            anyConnected = true;
            break;
        }
    }
    if (!anyConnected) return;
    refreshMeasurements(false);
}

// M8/A23：请求悬挂 10s 后清掉标记，下一轮刷新可以重新发起。
void BluetoothBattery::cleanupStaleRequests() {
    const qint64 now     = QDateTime::currentMSecsSinceEpoch();
    const qint64 timeout = bluetooth::btScaled(kRequestTimeoutMs);
    for (auto it = mRequestAt.begin(); it != mRequestAt.end();) {
        if (now - it.value() < timeout) {
            ++it;
            continue;
        }
        qInfo("[BT电量] D-Bus 请求超时清理: %s", it.key().toUtf8().constData());
        mRequests.remove(it.key());
        mRequestRetries.remove(it.key());
        it = mRequestAt.erase(it);
    }
}

// M5：先校验、合格才替换；畸形读保留旧值并记日志。
void BluetoothBattery::readGatt(const QString& path) {
    mReadAttempted.insert(path);
    const QString key   = path + QStringLiteral("|read");
    const quint64 token = ++mNextRequest, epoch = mEpoch;
    mRequests.insert(key, token);
    mRequestAt.insert(key, QDateTime::currentMSecsSinceEpoch());
    auto request = call(path, kCharacteristic, QStringLiteral("ReadValue"));
    request << QVariantMap{};
    auto* watcher = new QDBusPendingCallWatcher(mBus->asyncCall(request), this);
    connect(
        watcher,
        &QDBusPendingCallWatcher::finished,
        this,
        [this, path, key, token, epoch](QDBusPendingCallWatcher* pending) {
            QDBusPendingReply<QByteArray> reply = *pending;
            pending->deleteLater();
            if (!currentRequest(key, token, epoch)) return;
            mRequests.remove(key);
            mRequestAt.remove(key);
            if (reply.isError()) {
                qInfo("[BT电量] GATT ReadValue 失败（%s），保留旧值", reply.error().message().toUtf8().constData());
                return;
            }
            const auto bytes = reply.value();
            const int  level = bytePercentage(bytes);
            if (level < 0) {
                qInfo(
                    "[BT电量] GATT 电量值畸型（len=%d），保留旧值: %s",
                    bytes.size(),
                    path.toUtf8().constData()
                );
            } else if (connected(batteryDevice(path))) {
                mObjects[path][kCharacteristic].insert(QStringLiteral("Value"), bytes);
                mGattAt.insert(path, QDateTime::currentMSecsSinceEpoch());
            }
            publish();
        }
    );
}

// M7：StartNotify 失败要能重试（notify-only 设备唯一的电量来源）。
void BluetoothBattery::notifyGatt(const QString& path) {
    mNotifyAttempted.insert(path);
    // BlueZ owns notification sessions per D-Bus client; this never stops another client's session.
    auto* watcher =
        new QDBusPendingCallWatcher(mBus->asyncCall(call(path, kCharacteristic, QStringLiteral("StartNotify"))), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, path](QDBusPendingCallWatcher* pending) {
        QDBusPendingReply<> reply = *pending;
        pending->deleteLater();
        if (!reply.isError()) return;
        // 失败后允许 publish 再次尝试；5 分钟后再触发一次 publish（不会形成风暴）。
        mNotifyAttempted.remove(path);
        if (!connected(batteryDevice(path)) || !mObjects.value(path).contains(kCharacteristic)) return;
        qInfo(
            "[BT电量] StartNotify 失败（%s），%d ms 后重试: %s",
            reply.error().message().toUtf8().constData(),
            bluetooth::btScaled(kNotifyRetryMs),
            path.toUtf8().constData()
        );
        QTimer::singleShot(bluetooth::btScaled(kNotifyRetryMs), this, [this, path]() {
            if (connected(batteryDevice(path)) && mObjects.value(path).contains(kCharacteristic)) publish();
        });
    });
}

BluetoothBattery::Choice BluetoothBattery::chooseSource(const QString& path) const {
    Choice best;
    const auto take = [&best](int level, const QString& source, qint64 at, int priority) {
        if (level < 0) return;
        if (best.level < 0 || at > best.at || (at == best.at && priority > best.priority))
            best = Choice{level, source, at, priority};
    };
    const auto interfaces = mObjects.value(path);
    take(percentage(interfaces.value(kBattery).value(QStringLiteral("Percentage"))),
         QStringLiteral("battery1"),
         mBattery1At.value(path),
         30);
    take(mHfpLevels.value(path, -1), QStringLiteral("hfp"), mHfpAt.value(path), 20);
    // GATT：同一设备可能有多条 2a19（左右耳/充电盒）；这里取“最近更新”的一条（M14 聚合留待真机）。
    for (auto it = mObjects.cbegin(); it != mObjects.cend(); ++it) {
        if (!it.value().contains(kCharacteristic)) continue;
        if (batteryDevice(it.key()) != path) continue;
        const int level = bytePercentage(it.value().value(kCharacteristic).value(QStringLiteral("Value")).toByteArray());
        if (level < 0) continue;
        take(level, QStringLiteral("gatt"), mGattAt.value(it.key()), 10);
    }
    return best;
}

void BluetoothBattery::publish() {
    QVariantMap values;
    QVariantMap names;
    for (auto it = mObjects.cbegin(); it != mObjects.cend(); ++it) {
        if (!it.value().contains(kDevice)) continue;
        const auto    props       = it.value().value(kDevice);
        const QString address     = props.value(QStringLiteral("Address")).toString().toUpper();
        const QString remoteName  = props.value(QStringLiteral("Name")).toString();
        QString       displayName = props.value(QStringLiteral("Alias")).toString();
        const QString adapter     = qvariant_cast<QDBusObjectPath>(props.value(QStringLiteral("Adapter"))).path();
        const auto    local       = mObjects.value(adapter).value(QStringLiteral("org.bluez.Adapter1"));
        // Vendor bt_set_device_name can copy the adapter alias onto remote devices.
        // Preserve deliberate remote aliases; do not rewrite pairing data to repair presentation.
        if (displayName.isEmpty()
            || (!remoteName.isEmpty()
                && (displayName == local.value(QStringLiteral("Alias")).toString()
                    || displayName == local.value(QStringLiteral("Name")).toString())))
            displayName = remoteName;
        if (!address.isEmpty() && !displayName.isEmpty()) names.insert(address, displayName);
    }
    if (names != mNames) {
        mNames = names;
        emit namesChanged();
    }

    QVariantMap            values2;
    QMap<QString, QString> sources;
    QSet<QString>          connectable, known;
    const qint64           now = QDateTime::currentMSecsSinceEpoch();
    for (auto it = mObjects.cbegin(); it != mObjects.cend(); ++it) {
        if (!it.value().contains(kDevice) || !connected(it.key())) continue;
        const auto    props   = it.value().value(kDevice);
        const QString address = props.value(QStringLiteral("Address")).toString().toUpper();
        const bool    paired  = props.value(QStringLiteral("Paired")).toBool();
        const bool    hasHfp  = props.value(QStringLiteral("UUIDs")).toStringList().contains(kHfpUuid);
        if (paired && hasHfp) {
            known.insert(it.key());
            // ServicesResolved 只决定“我们是否主动发起 ConnectProfile”；不再决定是否接受
            // 耳机主动建立的 HFP（M6，见 HfpBattery::NewConnection）。
            const bool servicesResolved = !props.contains(QStringLiteral("ServicesResolved"))
                                       || props.value(QStringLiteral("ServicesResolved")).toBool();
            if (servicesResolved) connectable.insert(it.key());
        }
        if (address.isEmpty()) continue;
        const Choice chosen = chooseSource(it.key());
        if (chosen.level < 0) continue;
        values2.insert(address, chosen.level);
        sources.insert(address, chosen.source);
        const qint64 measuredAt = chosen.at > 0 ? chosen.at : now;
        if (measuredAt > mKnownTime.value(address, -1)) rememberFresh(address, chosen.level, measuredAt);
        const QString previousSource = mPublishedSource.value(address);
        const int     previousLevel  = mPercentages.value(address, -1).toInt();
        if (previousSource != chosen.source || previousLevel != chosen.level) {
            qInfo(
                "[BT电量] %s 电量 %d%%（来源 %s）",
                address.toUtf8().constData(),
                chosen.level,
                chosen.source.toUtf8().constData()
            );
        }
    }

    QStringList reads, notifications;
    for (auto it = mObjects.cbegin(); it != mObjects.cend(); ++it) {
        if (!it.value().contains(kCharacteristic)) continue;
        const QString device = batteryDevice(it.key());
        if (device.isEmpty() || !connected(device)) continue;
        const auto flags = it.value().value(kCharacteristic).value(QStringLiteral("Flags")).toStringList();
        if (!mReadAttempted.contains(it.key()) && flags.contains(QStringLiteral("read"))) reads.append(it.key());
        if (!mNotifyAttempted.contains(it.key())
            && (flags.contains(QStringLiteral("notify")) || flags.contains(QStringLiteral("indicate"))))
            notifications.append(it.key());
    }

    // M2：只有“已连接 HFP 设备集合”或“已知配对集合”变化时才驱动 HFP，
    // 不再让每次 publish（RSSI/Discovering/GetAll 回复…）绕过 HFP 自己的退避节奏。
    if (connectable != mLastHfpConnectable || known != mLastHfpKnown) {
        mLastHfpConnectable = connectable;
        mLastHfpKnown       = known;
        mHfp->sync(connectable, known);
    }

    if (values2 != mPercentages) {
        mPercentages = values2;
        emit percentagesChanged();
    } else {
        mPercentages = values2;
    }
    mPublishedSource = sources;
    for (const auto& path : reads) readGatt(path);
    for (const auto& path : notifications) notifyGatt(path);
}

QString BluetoothBattery::lastKnownFilePath() const {
    const QByteArray override = qgetenv("PENMODS_BT_BATTERY_FILE");
    if (!override.isEmpty()) return QString::fromLocal8Bit(override);
    return QStringLiteral("/userdata/PenMods/bt-battery.json");
}

QVariantMap BluetoothBattery::sources() const {
    QVariantMap map;
    for (auto it = mPublishedSource.cbegin(); it != mPublishedSource.cend(); ++it) map.insert(it.key(), it.value());
    return map;
}

QVariantMap BluetoothBattery::lastKnown() const {
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    QVariantMap  map;
    for (auto it = mKnownLevel.cbegin(); it != mKnownLevel.cend(); ++it) {
        // 24h TTL：过期历史不再冒充“上次电量”，由 QML 回落到“电量未知”。
        if (now - mKnownTime.value(it.key()) > kKnownMaxAgeMs) continue;
        map.insert(it.key(), it.value());
    }
    return map;
}

QVariantMap BluetoothBattery::lastKnownAges() const {
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    QVariantMap  map;
    for (auto it = mKnownTime.cbegin(); it != mKnownTime.cend(); ++it)
        map.insert(it.key(), static_cast<qlonglong>(std::max<qint64>(0, now - it.value())));
    return map;
}

qint64 BluetoothBattery::lastKnownTime(const QString& address) const {
    return mKnownTime.value(address.trimmed().toUpper(), 0);
}

void BluetoothBattery::loadLastKnown() {
    const QString path = lastKnownFilePath();
    QFile         file(path);
    if (!file.exists()) return;
    if (file.size() > kMaxLastKnownBytes) {
        qInfo("[BT电量] 上次电量文件过大，忽略: %s", path.toUtf8().constData());
        return;
    }
    if (!file.open(QIODevice::ReadOnly)) {
        qInfo("[BT电量] 读取上次电量失败: %s", path.toUtf8().constData());
        return;
    }
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll());
    file.close();
    if (!doc.isObject()) {
        qInfo("[BT电量] 上次电量文件格式无法识别，忽略: %s", path.toUtf8().constData());
        return;
    }
    const auto object = doc.object();
    int        loaded = 0;
    const qint64 now  = QDateTime::currentMSecsSinceEpoch();
    for (auto it = object.constBegin(); it != object.constEnd(); ++it) {
        const QString address = it.key().trimmed().toUpper();
        if (!isMacAddress(address)) continue;
        int    level = -1;
        qint64 ts    = 0;
        if (it.value().isObject()) {
            const auto entry = it.value().toObject();
            level            = entry.value(QStringLiteral("value")).toInt(-1);
            ts               = static_cast<qint64>(entry.value(QStringLiteral("ts")).toDouble(0));
        } else if (it.value().isDouble()) {
            level = it.value().toInt(-1); // 兼容最简格式 {"MAC": 80}
        }
        if (level < 0 || level > 100) continue;
        if (ts <= 0 || now - ts > kKnownMaxAgeMs) continue; // M11/P14：过期历史不加载
        mKnownLevel[address] = level;
        mKnownTime[address]  = ts;
        mKnownPersisted.insert(address);
        ++loaded;
    }
    if (loaded > 0) {
        qInfo("[BT电量] 已加载 %d 台设备的上次电量记录", loaded);
        emit lastKnownChanged();
    }
}

void BluetoothBattery::saveLastKnown() {
    mSaveTimer.stop();
    if (mKnownLevel.isEmpty()) return;
    const QString   path = lastKnownFilePath();
    const QFileInfo info(path);
    if (!info.dir().exists()) {
        // 宿主回归/非设备环境：不主动创建 /userdata，保持测试环境干净。
        qInfo("[BT电量] 上次电量保存跳过（目录不存在）: %s", info.dir().absolutePath().toUtf8().constData());
        return;
    }
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    QStringList  addresses;
    addresses.reserve(mKnownLevel.size());
    for (auto it = mKnownLevel.cbegin(); it != mKnownLevel.cend(); ++it) {
        if (now - mKnownTime.value(it.key()) > kKnownMaxAgeMs) continue; // P14：30 天清理
        addresses.append(it.key());
    }
    if (addresses.isEmpty()) return;
    std::sort(addresses.begin(), addresses.end(), [this](const QString& a, const QString& b) {
        return mKnownTime.value(a) > mKnownTime.value(b);
    });
    QJsonObject object;
    int         saved = 0;
    for (const auto& address : addresses) {
        if (saved >= kMaxKnownDevices) break;
        QJsonObject entry;
        entry.insert(QStringLiteral("value"), mKnownLevel.value(address));
        entry.insert(QStringLiteral("ts"), static_cast<double>(mKnownTime.value(address)));
        object.insert(address, entry);
        ++saved;
    }
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        qInfo("[BT电量] 上次电量保存失败（open）: %s", path.toUtf8().constData());
        return;
    }
    file.setPermissions(QFile::ReadOwner | QFile::WriteOwner); // P14: 0600
    file.write(QJsonDocument(object).toJson(QJsonDocument::Compact));
    if (!file.commit()) {
        qInfo("[BT电量] 上次电量保存失败（commit）: %s", path.toUtf8().constData());
        return;
    }
    for (auto it = object.constBegin(); it != object.constEnd(); ++it) {
        mKnownPersisted.insert(it.key());
        mKnownLevel[it.key()] = it.value().toObject().value(QStringLiteral("value")).toInt();
        mKnownTime[it.key()]  = static_cast<qint64>(it.value().toObject().value(QStringLiteral("ts")).toDouble());
    }
    qInfo("[BT电量] 已保存 %d 台设备的上次电量", saved);
}

void BluetoothBattery::scheduleSaveLastKnown() {
    if (mSaveTimer.isActive()) return;
    mSaveTimer.start(kSaveDelayMs);
}

// M11：只有“真正更新的测量”才更新时间戳；publish() 反复调用不会把时间戳刷新成 now。
void BluetoothBattery::rememberFresh(const QString& address, int level, qint64 measuredAt) {
    if (!isMacAddress(address) || level < 0 || level > 100) return;
    if (measuredAt <= mKnownTime.value(address, -1)) return;
    const bool changed = !mKnownLevel.contains(address) || mKnownLevel.value(address) != level;
    mKnownLevel[address] = level;
    mKnownTime[address]  = measuredAt;
    if (changed) {
        scheduleSaveLastKnown();
        emit lastKnownChanged();
    }
}

QString BluetoothBattery::batteryDiagnostics() {
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    QStringList  lines;
    int          devices = 0, paired = 0, connectedCount = 0;
    for (auto it = mObjects.cbegin(); it != mObjects.cend(); ++it) {
        if (!it.value().contains(kDevice)) continue;
        ++devices;
        if (it.value().value(kDevice).value(QStringLiteral("Paired")).toBool()) ++paired;
        if (connected(it.key())) ++connectedCount;
    }
    lines << QStringLiteral("BluetoothBattery: devices=%1 paired=%2 connected=%3 known=%4 persisted=%5")
                 .arg(devices)
                 .arg(paired)
                 .arg(connectedCount)
                 .arg(mKnownLevel.size())
                 .arg(mKnownPersisted.size());
    lines << QStringLiteral("  activity: adapterOff=%1 reconnectBusy=%2")
                 .arg(bluetooth::activity().adapterOff.load() ? 1 : 0)
                 .arg(bluetooth::activity().reconnectBusy.load() ? 1 : 0);
    lines << QStringLiteral("  %1").arg(mHfp->diagnosticsSummary().trimmed());
    for (auto it = mObjects.cbegin(); it != mObjects.cend(); ++it) {
        if (!it.value().contains(kDevice)) continue;
        const auto    props   = it.value().value(kDevice);
        const QString address = props.value(QStringLiteral("Address")).toString().toUpper();
        QString       name    = props.value(QStringLiteral("Alias")).toString();
        if (name.isEmpty()) name = props.value(QStringLiteral("Name")).toString();
        const int published = mPercentages.value(address, -1).toInt();
        lines << QStringLiteral("dev %1 \"%2\" paired=%3 connected=%4 published=%5 source=%6")
                     .arg(address, name)
                     .arg(props.value(QStringLiteral("Paired")).toBool() ? 1 : 0)
                     .arg(connected(it.key()) ? 1 : 0)
                     .arg(published >= 0 ? QStringLiteral("%1%").arg(published) : QStringLiteral("--"))
                     .arg(mPublishedSource.value(address, QStringLiteral("-")));
        const int battery1 = percentage(it.value().value(kBattery).value(QStringLiteral("Percentage")));
        lines << QStringLiteral("  battery1=%1%2")
                     .arg(battery1 >= 0 ? QStringLiteral("%1%").arg(battery1) : QStringLiteral("--"))
                     .arg(mBattery1At.contains(it.key()) ? QStringLiteral(" age=%1s").arg((now - mBattery1At.value(it.key())) / 1000)
                                                         : QString());
        QStringList gatt;
        for (auto c = mObjects.cbegin(); c != mObjects.cend(); ++c) {
            if (!c.value().contains(kCharacteristic) || batteryDevice(c.key()) != it.key()) continue;
            const auto bytes = c.value().value(kCharacteristic).value(QStringLiteral("Value")).toByteArray();
            const int  level = bytePercentage(bytes);
            const auto flags = c.value().value(kCharacteristic).value(QStringLiteral("Flags")).toStringList();
            gatt << QStringLiteral("%1=%2%3%4")
                        .arg(c.key().section(QLatin1Char('/'), -1))
                        .arg(level >= 0 ? QStringLiteral("%1%").arg(level) : QStringLiteral("--"))
                        .arg(flags.contains(QStringLiteral("notify")) ? QStringLiteral("/notify")
                                                                      : (flags.contains(QStringLiteral("read"))
                                                                             ? QStringLiteral("/read")
                                                                             : QString()))
                        .arg(mGattAt.contains(c.key()) ? QStringLiteral(" age=%1s").arg((now - mGattAt.value(c.key())) / 1000)
                                                       : QString());
        }
        if (!gatt.isEmpty()) lines << QStringLiteral("  gatt=%1").arg(gatt.join(QStringLiteral(", ")));
        const int hfp = mHfpLevels.value(it.key(), -1);
        lines << QStringLiteral("  hfp=%1%2")
                     .arg(hfp >= 0 ? QStringLiteral("%1%").arg(hfp) : QStringLiteral("--"))
                     .arg(mHfpAt.contains(it.key()) ? QStringLiteral(" age=%1s").arg((now - mHfpAt.value(it.key())) / 1000)
                                                    : QString());
        if (mKnownLevel.contains(address)) {
            const qint64 ts = mKnownTime.value(address);
            lines << QStringLiteral("  lastKnown=%1 at %2 age=%3s persisted=%4")
                         .arg(QStringLiteral("%1%").arg(mKnownLevel.value(address)))
                         .arg(QDateTime::fromMSecsSinceEpoch(ts).toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")))
                         .arg((now - ts) / 1000)
                         .arg(mKnownPersisted.contains(address) ? 1 : 0);
        }
        lines << mHfp->diagnosticsFor(it.key()).trimmed();
    }
    return lines.join(QLatin1Char('\n'));
}

} // namespace mod
