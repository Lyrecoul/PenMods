// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "helper/BluetoothReconnect.h"

#include "common/service/Singleton.h" // Event.h 依赖 Singleton（正常由 PCH Base.h 提供）

#include "common/Event.h"
#include "helper/BluetoothActivity.h"
#include "helper/BluetoothBattery.h" // 复用 BlueZ 对象快照的 D-Bus 元类型（只读，不触碰电量逻辑）
#include "mod/Config.h"

#include <QDateTime>
#include <QDBusArgument>
#include <QDBusMetaType>
#include <QDBusObjectPath>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>

#include <algorithm>

namespace mod {
namespace {

const QString kBluez      = QStringLiteral("org.bluez");
const QString kDevice     = QStringLiteral("org.bluez.Device1");
const QString kAdapter    = QStringLiteral("org.bluez.Adapter1");
const QString kProperties = QStringLiteral("org.freedesktop.DBus.Properties");
const QString kManager    = QStringLiteral("org.freedesktop.DBus.ObjectManager");

// 只处理音频类已配对设备；其它配对设备（手写笔、键盘、厂商私有 SPP）不主动连。
// 参考 BlueZ 分配的短 UUID：A2DP Sink/Source、HSP HS/AG、HFP HF/AG、AVRCP Target/Controller。
const char* const kAudioUuids[] = {
    "0000110b", "0000110a", "00001108", "00001112", "0000111e", "0000111f", "0000110c", "0000110e",
};

// 第二轮收敛后的节奏：宁可慢，也不要持续扰动厂商蓝牙栈。
// UI 完成后先等厂商栈/UI 稳定，再取快照；取到 Powered=true 后还要再等 25s 才第一次 Connect。
constexpr int kSnapshotDelayMs    = 5000;  // uiCompleted -> 首次快照
constexpr int kStartupDelayMs     = 25000; // 快照确认上电后 -> 首轮主动重连
constexpr int kPowerOnDelayMs     = 5000;  // 用户重新打开蓝牙（Powered false->true）-> 首轮
constexpr int kStartupStaggerMs   = 5000;  // 多设备之间错开
constexpr int kPowerStableMs      = 5000;  // Powered=true 至少稳定 5s 才动作
constexpr int kLinkLossDelayMs    = 30000; // 稳定连接断开/设备重新出现后的首次重连（>=30s）
constexpr int kStableConnectionMs = 60000; // M12：连接 >=60s 才算“稳定”，否则算 flap，计入本轮失败
constexpr int kInProgressDelayMs  = 30000; // 另一端正在连接（InProgress）：不打扰，30s 后再看
constexpr int kUserRefreshDelayMs = 10000; // 用户打开设置页/手动连接成功后，允许新一轮（10s 后开始）
constexpr int kIdleTickMs         = 30000; // 低频兜底：只检查进程内标志，不访问 D-Bus
constexpr int kAttemptTimeoutMs   = 45000; // Connect() 悬挂超时；逻辑取消，不再等待
constexpr int kMaxSoftRetries     = 2;     // InProgress 软重试上限，超过计一次失败
constexpr int kMaxFailuresPerRound = 3;    // 每设备每轮最多 3 次失败，之后本轮停止
constexpr int kMaxConnectsPerPowerCycle = 3; // env 报告 §4.5：每设备每上电周期最多 3 次 Device1.Connect
constexpr int kRadioBusyDeferMs        = 15000; // 全局已有无线电动作在途时顺延
constexpr int kMinArmDelayMs      = 100;
constexpr int kMaxArmDelayMs      = 60000; // 单次定时器最长 60s（到点再按需续排）
constexpr int kMaxSnapshotRetries = 3;

// 失败次数 -> 下次延迟：30s / 120s（第 3 次失败直接结束本轮）。
// “封顶 10min”只在需要时作为硬上限使用，避免将来放宽次数后出现高频重试。
constexpr int kRetryBackoffMs[] = {30000, 120000, 600000};

qint64 nowMs() { return QDateTime::currentMSecsSinceEpoch(); }

QDBusMessage bluezCall(const QString& path, const QString& interface, const QString& method) {
    return QDBusMessage::createMethodCall(kBluez, path, interface, method);
}

QString deviceLabel(const QString& name, const QString& address) {
    return name.isEmpty() ? address : QStringLiteral("%1(%2)").arg(name, address);
}

} // namespace

BluetoothReconnect::BluetoothReconnect(const QDBusConnection& bus)
    : Logger("BluetoothReconnect"), mBus(std::make_unique<QDBusConnection>(bus)) {
    mTimer.setSingleShot(true);
    connect(&mTimer, &QTimer::timeout, this, [this]() { fire(); });
    // 低频兜底：已被“失败 3 次”停止的设备，若之后没有 D-Bus 信号可依赖，
    // 靠这个进程内定时器做一次轻量复核（arm() 只排已有 nextAttempt 的设备，不重开轮次）。
    // 注意：打开蓝牙设置页不再重开重连轮次（M12），只有设备重新出现/适配器重新上电才会。
    mIdleTimer.setInterval(kIdleTickMs);
    connect(&mIdleTimer, &QTimer::timeout, this, [this]() {
        if (bluetooth::activity().adapterOff || mDevices.isEmpty()) return;
        // 已有排程在等待时不要 arm()：否则低频兜底会不断重启单次定时器，导致它永远不到期。
        if (!mTimer.isActive()) arm();
    });
    mIdleTimer.start();
    // Lead 统一在 Config.cpp 里补的默认值；这里读不到该节时保持默认开启（不硬依赖新 key）。
    try {
        const json section = Config::getInstance().read("bt");
        if (section.is_object()) mAutoReconnect = section.value("auto_reconnect", true);
    } catch (...) {
        mAutoReconnect = true;
    }
}

BluetoothReconnect::~BluetoothReconnect() {
    // 对象销毁后 Connect 的完成回调不会再跑；若仍持有单飞槽，必须在这里归还。
    if (mRadioOwner != 0) bluetooth::activity().radioBusy = false;
}

void BluetoothReconnect::startOnce(const QDBusConnection& bus) {
    static BluetoothReconnect* instance = nullptr;
    if (instance) return;
    qDBusRegisterMetaType<BluetoothInterfaces>();
    qDBusRegisterMetaType<BluetoothObjects>();
    instance           = new BluetoothReconnect(bus);
    instance->mStarted = true;

    // org.bluez 重启/退出时对象路径与连接状态都可能变化，必须重新快照。
    instance->mBus->connect(
        kBluez,
        QStringLiteral("/"),
        kManager,
        QStringLiteral("InterfacesAdded"),
        instance,
        SLOT(onBluezSignal(QDBusMessage))
    );
    instance->mBus->connect(
        kBluez,
        QStringLiteral("/"),
        kManager,
        QStringLiteral("InterfacesRemoved"),
        instance,
        SLOT(onBluezSignal(QDBusMessage))
    );
    instance->mBus->connect(
        kBluez,
        QString(),
        kProperties,
        QStringLiteral("PropertiesChanged"),
        instance,
        SLOT(onBluezSignal(QDBusMessage))
    );
    instance->mBus->connect(
        QStringLiteral("org.freedesktop.DBus"),
        QStringLiteral("/org/freedesktop/DBus"),
        QStringLiteral("org.freedesktop.DBus"),
        QStringLiteral("NameOwnerChanged"),
        instance,
        SLOT(onBluezSignal(QDBusMessage))
    );

    instance->info("主动重连已启动（bt.auto_reconnect={}，保守模式：仅适配器上电稳定后动作）", instance->mAutoReconnect);
    // 首次快照放在 UI 完成之后，并多等 5s：那时厂商蓝牙栈和应用自身初始化都已落定。
    BluetoothReconnect* manager = instance;
    connect(&Event::getInstance(), &Event::uiCompleted, manager, [manager]() {
        QTimer::singleShot(kSnapshotDelayMs, manager, [manager]() { manager->reload(); });
    });
}

void BluetoothReconnect::reload() {
    if (!mStarted) return;
    const quint64 epoch = ++mEpoch;
    mLoading            = true;
    mQueuedSignals.clear();
    auto* watcher = new QDBusPendingCallWatcher(
        mBus->asyncCall(bluezCall(QStringLiteral("/"), kManager, QStringLiteral("GetManagedObjects"))),
        this
    );
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, epoch](QDBusPendingCallWatcher* pending) {
        QDBusPendingReply<BluetoothObjects> reply = *pending;
        pending->deleteLater();
        if (epoch != mEpoch) return;
        if (reply.isError()) {
            mLoading = false;
            // bluetoothd 还没起来（或正在重启）：等 NameOwnerChanged 或少量重试，不做忙轮询。
            if (++mSnapshotTries <= kMaxSnapshotRetries)
                QTimer::singleShot(2000, this, [this]() { reload(); });
            else
                debug("读取 BlueZ 对象失败，等待 org.bluez 变化：{}", reply.error().message().toStdString());
            return;
        }
        mSnapshotTries = 0;
        mDevices.clear();
        mAdapters.clear();
        const auto objects = reply.value();
        for (auto it = objects.cbegin(); it != objects.cend(); ++it) {
            const QString path       = it.key().path();
            const auto&   interfaces = it.value();
            if (interfaces.contains(kAdapter)) addAdapter(path, interfaces.value(kAdapter));
            if (interfaces.contains(kDevice)) addDevice(path, interfaces.value(kDevice));
        }
        const auto queued = std::move(mQueuedSignals);
        mQueuedSignals.clear();
        // 重放期间保持 mLoading=true：consumeSignal 里的“适配器上电/设备重新出现”分支只在
        // 初始化完成后才允许调度，避免和本轮首轮安排叠加。
        for (const auto& message : queued) consumeSignal(message);
        mLoading = false;
        // 快照/重放结束后以最终电源状态为准
        if (adapterPowered()) {
            if (!mAdapterOnline) onAdapterOnline("快照", true);
        } else {
            onAdapterOffline("快照/Powered=false");
        }
    });
}

void BluetoothReconnect::onBluezSignal(const QDBusMessage& message) {
    if (message.member() == QStringLiteral("NameOwnerChanged")) {
        const auto args = message.arguments();
        if (args.size() != 3 || args.at(0).toString() != kBluez) return;
        const bool appeared = !args.at(2).toString().isEmpty();
        if (!appeared) {
            // bluetoothd 消失（崩溃/重启）：立即停止一切主动操作并留证据。
            info("org.bluez 守护进程消失，停止主动重连（若适配器随后未自动上电，说明是外部关闭/崩溃）");
            clearObjects("daemon gone");
            onAdapterOffline("org.bluez 消失");
            return;
        }
        info("org.bluez 重新出现，重新读取适配器状态");
        QTimer::singleShot(1000, this, [this]() { reload(); });
        return;
    }
    if (mLoading) {
        // 快照期间到达的信号排队重放，避免旧快照覆盖新状态（与 BluetoothBattery 相同策略）。
        mQueuedSignals.append(message);
        return;
    }
    consumeSignal(message);
}

void BluetoothReconnect::consumeSignal(const QDBusMessage& message) {
    const auto args = message.arguments();
    if (message.member() == QStringLiteral("InterfacesAdded") && args.size() == 2) {
        const QString path       = qvariant_cast<QDBusObjectPath>(args.at(0)).path();
        const auto    interfaces = qdbus_cast<BluetoothInterfaces>(args.at(1));
        const bool    adapterAdded = interfaces.contains(kAdapter);
        if (adapterAdded) addAdapter(path, interfaces.value(kAdapter));
        if (interfaces.contains(kDevice)) {
            addDevice(path, interfaces.value(kDevice));
            // 设备重新出现（例如耳机重新配对/BlueZ 重新加载）：允许新一轮，但同样从 30s 后开始。
            auto it = mDevices.find(path);
            if (it != mDevices.end() && mAutoReconnect && adapterStable() && !anyAudioConnected()
                && candidate(it.value()) && it->nextAttempt <= 0) {
                it->attempts    = 0;
                it->softRetries = 0;
                scheduleCandidate(it.value(), kLinkLossDelayMs);
            }
        }
        if (!mLoading && adapterAdded && !mAdapterOnline && adapterPowered()) onAdapterOnline("适配器出现", false);
        arm();
    } else if (message.member() == QStringLiteral("InterfacesRemoved") && args.size() == 2) {
        const QString path       = qvariant_cast<QDBusObjectPath>(args.at(0)).path();
        const auto    interfaces = args.at(1).toStringList();
        if (interfaces.contains(kAdapter) && mAdapters.contains(path)) {
            mAdapters.remove(path);
            if (!adapterPowered()) onAdapterOffline("适配器移除");
        }
        if (interfaces.contains(kDevice) && mDevices.contains(path)) removeDevice(path);
        arm();
    } else if (message.member() == QStringLiteral("PropertiesChanged") && args.size() == 3) {
        const QString path      = message.path();
        const QString interface = args.at(0).toString();
        if (interface == kDevice && mDevices.contains(path)) {
            mergeDevice(path, qdbus_cast<QVariantMap>(args.at(1)), args.at(2).toStringList());
            arm();
        } else if (interface == kAdapter && mAdapters.contains(path)) {
            mergeAdapter(path, qdbus_cast<QVariantMap>(args.at(1)), args.at(2).toStringList());
            arm();
        }
    }
}

void BluetoothReconnect::addDevice(const QString& path, const QVariantMap& props) {
    Device device;
    device.props = props;
    mDevices.insert(path, device);
    Device& inserted     = mDevices[path];
    inserted.connected   = props.value(QStringLiteral("Connected")).toBool();
    inserted.connectedAt = inserted.connected ? nowMs() : 0;
    inserted.paired      = props.value(QStringLiteral("Paired")).toBool();
    inserted.blocked     = props.value(QStringLiteral("Blocked")).toBool();
    inserted.audio       = audioDevice(props.value(QStringLiteral("UUIDs")));
    inserted.address     = props.value(QStringLiteral("Address")).toString().toUpper();
    inserted.name        = props.value(QStringLiteral("Alias")).toString();
    if (inserted.name.isEmpty()) inserted.name = props.value(QStringLiteral("Name")).toString();
    debug(
        "发现设备 {} paired={} connected={} audio={}",
        deviceLabel(inserted.name, inserted.address).toStdString(),
        inserted.paired,
        inserted.connected,
        inserted.audio
    );
}

void BluetoothReconnect::mergeDevice(const QString& path, const QVariantMap& changed, const QStringList& invalidated) {
    auto it = mDevices.find(path);
    if (it == mDevices.end()) return;
    Device& device = it.value();

    const bool wasConnected = device.connected;
    for (auto c = changed.cbegin(); c != changed.cend(); ++c) device.props.insert(c.key(), c.value());
    for (const auto& name : invalidated) device.props.remove(name);

    const QString address = device.props.value(QStringLiteral("Address")).toString().toUpper();
    if (!address.isEmpty()) device.address = address;
    const QString name = device.props.value(QStringLiteral("Alias")).toString();
    device.name        = name.isEmpty() ? device.props.value(QStringLiteral("Name")).toString() : name;
    device.paired      = device.props.value(QStringLiteral("Paired")).toBool();
    device.blocked     = device.props.value(QStringLiteral("Blocked")).toBool();
    device.audio       = audioDevice(device.props.value(QStringLiteral("UUIDs")));
    const bool connected = device.props.value(QStringLiteral("Connected")).toBool();

    if (connected && !wasConnected) {
        // 已被别人（耳机主动回连/用户手动连接）连上：取消在途 Connect，结束本轮。
        // M12：这里不再清零 attempts —— “连上几秒就掉”的耳机不能靠每次 Connected=true 洗掉失败计数。
        if (mInFlightPath == path) {
            ++mAttemptEpoch;
            mInFlightPath.clear();
            bluetooth::activity().reconnectBusy = false;
            device.inFlight                     = false;
        }
        device.connectedAt = nowMs();
        device.softRetries = 0;
        device.nextAttempt = 0;
        info("{} 已连接", deviceLabel(device.name, device.address).toStdString());
    } else if (!connected && wasConnected) {
        // M12 flap 保护：稳定连接（>=60s）断开视为真正断线，重新开始一轮；
        // 短连接抖动把本次算进本轮失败计数，达到 3 次就停，避免“连上 2s 就掉”无限重连。
        const qint64 stable = device.connectedAt > 0 ? nowMs() - device.connectedAt : 0;
        device.connectedAt  = 0;
        device.softRetries  = 0;
        if (stable >= kStableConnectionMs) {
            device.attempts = 1;
        } else if (device.attempts < kMaxFailuresPerRound + 1) {
            ++device.attempts;
        }
        if (device.paired && !device.blocked && device.audio && device.attempts < kMaxFailuresPerRound) {
            scheduleCandidate(device, kLinkLossDelayMs);
            info(
                "{} 断开（稳定 {}ms），{}ms 后再考虑重连（{}/{}）",
                deviceLabel(device.name, device.address).toStdString(),
                stable,
                kLinkLossDelayMs,
                device.attempts,
                kMaxFailuresPerRound
            );
        } else {
            device.nextAttempt = 0;
            warn(
                "{} 短时间反复断开且已达上限，本轮停止主动重连（等待设备重新出现/适配器重新上电）",
                deviceLabel(device.name, device.address).toStdString()
            );
        }
    } else if (connected) {
        device.connectedAt = device.connectedAt > 0 ? device.connectedAt : nowMs();
    }

    device.connected = connected;
    // 取消配对/拉黑后不再尝试。
    if (!device.paired || device.blocked) {
        device.nextAttempt = 0;
        device.attempts    = 0;
        device.softRetries = 0;
    }
}

void BluetoothReconnect::removeDevice(const QString& path) {
    const auto it = mDevices.constFind(path);
    if (it != mDevices.cend()) {
        debug("设备移除 {}", deviceLabel(it->name, it->address).toStdString());
        if (mInFlightPath == path) abortAttempt("设备移除", false);
    }
    mDevices.remove(path);
}

void BluetoothReconnect::addAdapter(const QString& path, const QVariantMap& props) { mAdapters.insert(path, props); }

void BluetoothReconnect::mergeAdapter(const QString& path, const QVariantMap& changed, const QStringList& invalidated) {
    auto it = mAdapters.find(path);
    if (it == mAdapters.end()) return;
    for (auto c = changed.cbegin(); c != changed.cend(); ++c) it->insert(c.key(), c.value());
    for (const auto& name : invalidated) it->remove(name);
    if (!changed.contains(QStringLiteral("Powered")) && !invalidated.contains(QStringLiteral("Powered"))
        && !changed.contains(QStringLiteral("Discovering")))
        return;
    // 初始化快照重放期间不触发调度，最终电源状态由 reload() 末尾统一处理。
    if (mLoading) return;
    if (!it->contains(QStringLiteral("Powered"))) {
        // Powered 被置为未知：按最保守处理，先停。
        onAdapterOffline("Powered 未知");
        return;
    }
    if (it->value(QStringLiteral("Powered")).toBool())
        onAdapterOnline("Powered=true", false);
    else
        onAdapterOffline("Powered=false");
}

void BluetoothReconnect::clearObjects(const char* reason) {
    ++mEpoch;
    mDevices.clear();
    mAdapters.clear();
    mQueuedSignals.clear();
    mTimer.stop();
    ++mAttemptEpoch;
    mInFlightPath = QString();
    bluetooth::activity().reconnectBusy = false;
    mAdapterOnline                     = false;
    mPoweredSince                      = 0;
    debug("清空蓝牙连接状态（{}）", reason);
}

void BluetoothReconnect::onAdapterOnline(const char* reason, bool firstKnowledge) {
    // 新上电周期：每设备 Connect 预算重新计数（env 报告 §4.5）。
    mPowerCycleConnects.clear();
    const bool wasOffline = !mAdapterOnline;
    bluetooth::activity().adapterOff = false;
    if (!mAdapterOnline) {
        mAdapterOnline = true;
        mPoweredSince  = nowMs();
    }
    if (!wasOffline && !firstKnowledge) return;
    const int delay = firstKnowledge ? kStartupDelayMs : kPowerOnDelayMs;
    info(
        "蓝牙适配器已上电（{}），{}ms 后开始新一轮主动重连（每设备最多 {} 次）",
        reason,
        delay,
        kMaxFailuresPerRound
    );
    // 新一轮：清零所有失败计数（已连接设备本来就不会被安排）
    for (auto it = mDevices.begin(); it != mDevices.end(); ++it) {
        it->attempts    = 0;
        it->softRetries = 0;
        it->nextAttempt = 0;
        it->inFlight    = false;
    }
    scheduleStartupRound(delay);
}

void BluetoothReconnect::onAdapterOffline(const char* reason) {
    const bool wasOnline = mAdapterOnline;
    mAdapterOnline       = false;
    mPoweredSince        = 0;
    bluetooth::activity().adapterOff = true;
    // 逻辑取消在途 Connect（Qt5 的 D-Bus 方法调用不能真正取消，但用 epoch 丢弃迟到的回复）。
    if (!mInFlightPath.isEmpty()) abortAttempt(reason, false);
    mTimer.stop();
    for (auto it = mDevices.begin(); it != mDevices.end(); ++it) {
        it->inFlight    = false;
        it->nextAttempt = 0;
        it->attempts    = 0;
        it->softRetries = 0;
    }
    bluetooth::activity().reconnectBusy = false;
    if (wasOnline)
        warn("检测到蓝牙适配器被外部关闭（{}）：已停止全部主动重连操作，等待适配器重新上电", reason);
    else
        debug("蓝牙适配器未上电（{}），不发起任何主动操作", reason);
}

void BluetoothReconnect::scheduleStartupRound(int delayMs) {
    if (!mStarted || !mAutoReconnect) return;
    int index = 0;
    for (auto it = mDevices.begin(); it != mDevices.end(); ++it) {
        Device& device = it.value();
        if (!candidate(device)) continue;
        device.nextAttempt = nowMs() + delayMs + index * kStartupStaggerMs;
        ++index;
    }
    debug("安排本轮主动重连：{} 个设备，首轮 {}ms 后", index, delayMs);
    arm();
}

void BluetoothReconnect::scheduleCandidate(Device& device, int delayMs) {
    if (!mAutoReconnect) return;
    device.nextAttempt = nowMs() + std::max(delayMs, kLinkLossDelayMs);
    arm();
}

void BluetoothReconnect::arm() {
    const auto stopTimer = [this]() {
        mTimer.stop();
        mArmedTargetMs = 0;
    };
    if (!mStarted || !mAutoReconnect) {
        stopTimer();
        return;
    }
    if (!mAdapterOnline || anyAudioConnected() || anyInFlight()) {
        stopTimer();
        return;
    }
    qint64 next = 0;
    for (const auto& device : mDevices) {
        if (!candidate(device) || device.nextAttempt <= 0) continue;
        if (next == 0 || device.nextAttempt < next) next = device.nextAttempt;
    }
    if (next <= 0) {
        stopTimer();
        return;
    }
    // 适配器刚上电时 nextAttempt 可能已经到期，但仍需等 Powered 稳定 kPowerStableMs；
    // 因此这里即使尚未稳定也要把定时器定在“稳定点/到期点”的较晚者上，而不是直接放弃排程。
    const qint64 stableAt = mPoweredSince + kPowerStableMs;
    const qint64 target   = std::max(next, stableAt);
    // 已有更早（或相同）的排程时保持不动：反复 stop/start 会让单次定时器永远不到期。
    if (mTimer.isActive() && mArmedTargetMs > 0 && mArmedTargetMs <= target) return;
    const qint64 delay = std::clamp<qint64>(target - nowMs(), kMinArmDelayMs, kMaxArmDelayMs);
    mTimer.start(static_cast<int>(delay));
    mArmedTargetMs = nowMs() + delay;
}

void BluetoothReconnect::fire() {
    mArmedTargetMs = 0;
    if (!mStarted || !mAutoReconnect || !adapterStable() || anyAudioConnected() || anyInFlight()) {
        arm();
        return;
    }
    const qint64 now = nowMs();
    for (auto it = mDevices.begin(); it != mDevices.end(); ++it) {
        Device& device = it.value();
        if (!candidate(device) || device.nextAttempt <= 0 || device.nextAttempt > now) continue;
        attempt(it.key());
        break; // 同一时刻只发起一个 Connect
    }
    arm();
}

void BluetoothReconnect::attempt(const QString& path) {
    auto it = mDevices.find(path);
    if (it == mDevices.end()) return;
    Device& device = it.value();
    if (!candidate(device) || !adapterStable() || anyAudioConnected() || !mInFlightPath.isEmpty()) return;
    if (mPowerCycleConnects.value(path) >= kMaxConnectsPerPowerCycle) {
        warn("{} 本上电周期 Connect 已达上限（{}），停止主动重连", deviceLabel(device.name, device.address).toStdString(), kMaxConnectsPerPowerCycle);
        device.nextAttempt = 0;
        return;
    }
    // 全局无线电动作单飞（env 报告 §4.5）：HFP 的 ConnectProfile/DisconnectProfile 在途时让路。
    if (bluetooth::activity().radioBusy) {
        device.nextAttempt = nowMs() + kRadioBusyDeferMs;
        arm();
        return;
    }

    ++mAttemptEpoch;
    const quint64 token      = mAttemptEpoch;
    const quint64 radioOwner = ++mRadioOwner;
    device.inFlight      = true;
    device.nextAttempt   = 0;
    mInFlightPath        = path;
    ++mPowerCycleConnects[path];
    bluetooth::activity().reconnectBusy        = true;
    bluetooth::activity().radioBusy            = true;
    bluetooth::activity().lastConnectAttemptMs = nowMs();
    info("主动连接 {}，第 {} 次尝试", deviceLabel(device.name, device.address).toStdString(), device.attempts + 1);

    QTimer::singleShot(kAttemptTimeoutMs, this, [this, token, path]() {
        if (token != mAttemptEpoch || mInFlightPath != path) return;
        abortAttempt("Connect 超时", true);
    });

    auto* watcher =
        new QDBusPendingCallWatcher(mBus->asyncCall(bluezCall(path, kDevice, QStringLiteral("Connect"))), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, path, token, radioOwner](QDBusPendingCallWatcher* pending) {
        QDBusPendingReply<> reply = *pending;
        pending->deleteLater();
        // 单飞槽必须由发起本次 Connect 的完成回调释放：逻辑取消后 token 已过期，
        // 若跟着提前 return 会让 radioBusy 永久卡住。owner 校验避免误清后来者的槽。
        if (radioOwner == mRadioOwner) {
            mRadioOwner                     = 0;
            bluetooth::activity().radioBusy = false;
        }
        // 已被逻辑取消（适配器关闭/设备移除/超时/连接成功/新一轮）：丢弃迟到回复。
        if (token != mAttemptEpoch || mInFlightPath != path) {
            arm();
            return;
        }
        mInFlightPath.clear();
        bluetooth::activity().reconnectBusy = false;
        auto found = mDevices.find(path);
        if (found == mDevices.end()) {
            arm();
            return;
        }
        Device& device  = found.value();
        device.inFlight = false;
        if (!reply.isError()) {
            // Connect() 已被受理：等 Connected 属性确认；不立即重试，30s 后做一次兜底复查。
            // 若连续被受理却一直连不上，同样按软重试计数，避免 30s 一次的无限循环。
            ++device.softRetries;
            if (device.softRetries > kMaxSoftRetries) {
                device.softRetries = 0;
                ++device.attempts;
            }
            device.nextAttempt = nowMs() + kInProgressDelayMs;
            debug("Connect({}) 已受理，等待 Connected 属性", device.address.toStdString());
            if (device.attempts >= kMaxFailuresPerRound) {
                device.nextAttempt = 0;
                warn(
                    "{} 连续 {} 次 Connect 已受理但未连上，本轮停止主动重连",
                    deviceLabel(device.name, device.address).toStdString(),
                    device.attempts
                );
            }
            arm();
            return;
        }
        const QString errorName = reply.error().name();
        if (errorName == QStringLiteral("org.bluez.Error.InProgress")) {
            // 另一端（耳机自己/厂商 UI）正在连接：我们不掺和，也不计为失败。
            ++device.softRetries;
            if (device.softRetries > kMaxSoftRetries) {
                device.softRetries = 0;
                ++device.attempts;
            }
            device.nextAttempt = nowMs() + kInProgressDelayMs;
            info("{} 正在被其它方连接（InProgress），{}ms 后再检查", device.address.toStdString(), kInProgressDelayMs);
        } else if (
            errorName == QStringLiteral("org.bluez.Error.NotReady")
            || errorName == QStringLiteral("org.freedesktop.DBus.Error.ServiceUnknown")
            || errorName == QStringLiteral("org.freedesktop.DBus.Error.UnknownObject")
            || errorName == QStringLiteral("org.freedesktop.DBus.Error.UnknownMethod")
        ) {
            // 适配器/设备/守护进程已经不在了：按“外部关闭”处理，立即停手。
            device.nextAttempt = 0;
            device.attempts    = 0;
            device.softRetries = 0;
            onAdapterOffline("Connect 返回 NotReady/对象消失");
            return;
        } else {
            ++device.attempts;
            if (device.attempts >= kMaxFailuresPerRound) {
                device.nextAttempt = 0;
                warn(
                    "{} 连续失败 {} 次，本轮停止主动重连（等待设备重新出现/适配器重新上电/耳机自己连上）",
                    deviceLabel(device.name, device.address).toStdString(),
                    device.attempts
                );
            } else {
                const int delay    = backoffMs(device.attempts);
                device.nextAttempt = nowMs() + delay;
                info(
                    "连接 {} 失败（{}），{}ms 后重试（{}/{}）",
                    deviceLabel(device.name, device.address).toStdString(),
                    reply.error().message().toStdString(),
                    delay,
                    device.attempts,
                    kMaxFailuresPerRound
                );
            }
        }
        arm();
    });
}

void BluetoothReconnect::abortAttempt(const char* reason, bool countAsFailure) {
    if (mInFlightPath.isEmpty()) return;
    const QString path = mInFlightPath;
    ++mAttemptEpoch; // 迟到的 Connect 回复一律忽略
    mInFlightPath.clear();
    bluetooth::activity().reconnectBusy = false;
    auto it = mDevices.find(path);
    if (it == mDevices.end()) {
        arm();
        return;
    }
    Device& device  = it.value();
    device.inFlight = false;
    if (countAsFailure) {
        ++device.attempts;
        if (device.attempts >= kMaxFailuresPerRound) {
            device.nextAttempt = 0;
            warn(
                "{} 连续失败 {} 次（{}），本轮停止主动重连",
                deviceLabel(device.name, device.address).toStdString(),
                device.attempts,
                reason
            );
        } else {
            const int delay    = backoffMs(device.attempts);
            device.nextAttempt = nowMs() + delay;
            info(
                "取消在途主动连接（{}），{}ms 后重试（{}/{}）",
                reason,
                delay,
                device.attempts,
                kMaxFailuresPerRound
            );
        }
    } else {
        debug("取消在途主动连接（{}）", reason);
    }
    arm();
}

bool BluetoothReconnect::candidate(const Device& device) const {
    return device.paired && !device.blocked && !device.connected && device.audio
        && device.attempts < kMaxFailuresPerRound;
}

bool BluetoothReconnect::anyAudioConnected() const {
    for (const auto& device : mDevices)
        if (device.audio && device.connected) return true;
    return false;
}

bool BluetoothReconnect::anyInFlight() const { return !mInFlightPath.isEmpty(); }

bool BluetoothReconnect::adapterPowered() const {
    for (const auto& adapter : mAdapters)
        if (adapter.value(QStringLiteral("Powered")).toBool()) return true;
    return false;
}

bool BluetoothReconnect::adapterStable() const {
    return mAdapterOnline && mPoweredSince > 0 && nowMs() - mPoweredSince >= kPowerStableMs;
}

bool BluetoothReconnect::audioDevice(const QVariant& uuids) {
    const auto list = uuids.toStringList();
    for (const auto& uuid : list) {
        const QString normalized = uuid.toLower();
        for (const auto shortId : kAudioUuids) {
            const QString full = QString::fromLatin1(shortId) + QStringLiteral("-0000-1000-8000-00805f9b34fb");
            if (normalized == full || normalized == QString::fromLatin1(shortId)) return true;
        }
    }
    return false;
}

int BluetoothReconnect::backoffMs(int failures) {
    const int index =
        std::clamp(failures - 1, 0, static_cast<int>(sizeof(kRetryBackoffMs) / sizeof(kRetryBackoffMs[0])) - 1);
    return kRetryBackoffMs[index];
}

} // namespace mod
