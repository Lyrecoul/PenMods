// SPDX-License-Identifier: GPL-3.0-only
// Real BluetoothBattery against an isolated mock org.bluez. Run tools/test_bluetooth_battery.py.
#include "helper/BluetoothActivity.h"
#include "helper/BluetoothBattery.h"
#include <QCoreApplication>
#include <QDateTime>
#include <QDBusMetaType>
#include <QDBusPendingCall>
#include <QDBusUnixFileDescriptor>
#include <QDBusVirtualObject>
#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QThread>
#include <cstdlib>
#include <functional>
#include <sys/socket.h>
#include <unistd.h>

using namespace mod;
const QString dev      = "/org/bluez/hci0/dev_AA_BB_CC_DD_EE_FF";
const QString svc      = dev + "/service001";
const QString chr      = svc + "/char001";
const QString addr     = "AA:BB:CC:DD:EE:FF";
const QString deviceI  = "org.bluez.Device1";
const QString batteryI = "org.bluez.Battery1";
const QString serviceI = "org.bluez.GattService1";
const QString charI    = "org.bluez.GattCharacteristic1";
const QString propsI   = "org.freedesktop.DBus.Properties";
const QString managerI = "org.freedesktop.DBus.ObjectManager";

class MockBluez : public QDBusVirtualObject {
public:
    BluetoothObjects    objects;
    QByteArray          value = QByteArray(1, char(57));
    int                 reads = 0, notifications = 0, profileCalls = 0, disconnectCalls = 0;
    bool                holdRead = false, holdSnapshot = false, holdProperties = false, holdProfile = false;
    bool                failProfile = false, inProgressProfile = false, skipNewConnection = false;
    bool                failSnapshotOnce = false, failNotifyOnce = false;
    QList<QDBusMessage> heldReads, heldSnapshots, heldProperties, heldProfiles;
    QDBusConnection     bus;
    QString             profileOwner, profilePath;
    int                 headset = -1;
    MockBluez(QDBusConnection connection) : bus(connection) {}
    QString introspect(const QString&) const override { return {}; }
    bool    handleMessage(const QDBusMessage& msg, const QDBusConnection& connection) override {
        if (msg.interface() == "org.bluez.ProfileManager1" && msg.member() == "RegisterProfile") {
            profileOwner = msg.service();
            profilePath  = qvariant_cast<QDBusObjectPath>(msg.arguments()[0]).path();
            connection.send(msg.createReply());
        } else if (msg.interface() == deviceI && msg.member() == "DisconnectProfile") {
            // A：close(fd) 后必须清 BlueZ 侧 conn，否则下一次 ConnectProfile 会 EALREADY“成功”。
            ++disconnectCalls;
            connection.send(msg.createReply());
        } else if (msg.interface() == deviceI && msg.member() == "ConnectProfile") {
            ++profileCalls;
            if (failProfile) {
                connection.send(msg.createErrorReply("org.bluez.Error.Failed", "fixture profile failure"));
                return true;
            }
            if (inProgressProfile) {
                connection.send(msg.createErrorReply("org.bluez.Error.InProgress", "fixture profile busy"));
                return true;
            }
            if (holdProfile) {
                heldProfiles.append(msg);
                return true;
            }
            if (!skipNewConnection) deliverNewConnection(dev);
            connection.send(msg.createReply());
        } else if (msg.interface() == managerI && msg.member() == "GetManagedObjects") {
            if (failSnapshotOnce) {
                failSnapshotOnce = false;
                connection.send(msg.createErrorReply("org.bluez.Error.Failed", "fixture snapshot failure"));
            } else if (holdSnapshot) heldSnapshots.append(msg);
            else connection.send(msg.createReply(QVariant::fromValue(objects)));
        } else if (msg.interface() == propsI && msg.member() == "GetAll") {
            if (holdProperties) heldProperties.append(msg);
            else
                connection.send(
                    msg.createReply(objects.value(QDBusObjectPath(msg.path())).value(msg.arguments().at(0).toString()))
                );
        } else if (msg.interface() == charI && msg.member() == "ReadValue") {
            ++reads;
            if (holdRead) heldReads.append(msg);
            else connection.send(msg.createReply(value));
        } else if (msg.interface() == charI && msg.member() == "StartNotify") {
            ++notifications;
            if (failNotifyOnce) {
                failNotifyOnce = false;
                connection.send(msg.createErrorReply("org.bluez.Error.Failed", "fixture notify failure"));
            } else {
                connection.send(msg.createReply());
            }
        } else {
            connection.send(msg.createErrorReply("org.bluez.Error.NotSupported", "fixture unsupported"));
        }
        return true;
    }
    void deliverNewConnection(const QString& devicePath) {
        int sockets[2];
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, sockets)) std::abort();
        if (headset >= 0) ::close(headset);
        headset = sockets[0];
        QDBusUnixFileDescriptor descriptor(sockets[1]);
        ::close(sockets[1]);
        auto call = QDBusMessage::createMethodCall(profileOwner, profilePath, "org.bluez.Profile1", "NewConnection");
        call << QVariant::fromValue(QDBusObjectPath(devicePath)) << QVariant::fromValue(descriptor) << QVariantMap{};
        bus.asyncCall(call);
    }
    void changed(const QString& path, const QString& interface, QVariantMap changed, QStringList invalidated = {}) {
        auto& props = objects[QDBusObjectPath(path)][interface];
        for (auto it = changed.cbegin(); it != changed.cend(); ++it) props.insert(it.key(), it.value());
        for (const auto& key : invalidated) props.remove(key);
        auto msg = QDBusMessage::createSignal(path, propsI, "PropertiesChanged");
        msg << interface << changed << invalidated;
        bus.send(msg);
    }
    void added(const QString& path, const BluetoothInterfaces& interfaces) {
        objects[QDBusObjectPath(path)] = interfaces;
        auto msg                       = QDBusMessage::createSignal("/", managerI, "InterfacesAdded");
        msg << QVariant::fromValue(QDBusObjectPath(path)) << QVariant::fromValue(interfaces);
        bus.send(msg);
    }
    void removed(const QString& path, const QStringList& interfaces) {
        for (const auto& interface : interfaces) objects[QDBusObjectPath(path)].remove(interface);
        auto msg = QDBusMessage::createSignal("/", managerI, "InterfacesRemoved");
        msg << QVariant::fromValue(QDBusObjectPath(path)) << interfaces;
        bus.send(msg);
    }
};

void spin(int milliseconds = 40) {
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < milliseconds) {
        QCoreApplication::processEvents();
        QThread::msleep(1);
    }
}
void check(bool ok, const char* text) {
    if (!ok) {
        fprintf(stderr, "FAIL %s\n", text);
        std::exit(1);
    }
    printf("PASS %s\n", text);
}
int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    // 宿主回归：把秒级时间常数缩到 1/200（30s 看门狗→150ms 等）；生产环境不设置该变量。
    qputenv("PENMODS_BT_TEST_SCALE", "200");
    const QString cachePath = QDir::tempPath() + QStringLiteral("/penmods-bt-battery-test.json");
    qputenv("PENMODS_BT_BATTERY_FILE", cachePath.toLocal8Bit());
    QFile::remove(cachePath);
    const QString staleAddr = QStringLiteral("11:22:33:44:55:66");
    const qint64  staleTs   = QDateTime::currentMSecsSinceEpoch() - 3600000;
    {
        QJsonObject entry;
        entry.insert(QStringLiteral("value"), 42);
        entry.insert(QStringLiteral("ts"), static_cast<double>(staleTs));
        QJsonObject root;
        root.insert(staleAddr, entry);
        QFile file(cachePath);
        if (file.open(QIODevice::WriteOnly | QIODevice::Truncate))
            file.write(QJsonDocument(root).toJson(QJsonDocument::Compact));
    }
    qDBusRegisterMetaType<BluetoothInterfaces>();
    qDBusRegisterMetaType<BluetoothObjects>();
    auto serviceBus = QDBusConnection::connectToBus(QDBusConnection::SessionBus, "mock-bluez");
    auto clientBus  = QDBusConnection::connectToBus(QDBusConnection::SessionBus, "battery-client");
    check(serviceBus.registerService("org.bluez"), "mock service registered");
    MockBluez mock(serviceBus);
    check(serviceBus.registerVirtualObject("/", &mock, QDBusConnection::SubPath), "mock object manager registered");
    mock.objects[QDBusObjectPath(dev)] = {
        {deviceI,
         {{"Address", addr},
          {"Connected", true},
          {"Name", "REDMI Buds 8 Pro"},
          {"Alias", "YDPen:local"},
          {"Adapter", QVariant::fromValue(QDBusObjectPath("/org/bluez/hci0"))}}},
        {batteryI, {{"Percentage", uchar(81)}}                                 }
    };
    mock.objects[QDBusObjectPath("/org/bluez/hci0")] = {
        {"org.bluez.Adapter1", {{"Name", "YDPen:local"}, {"Alias", "YDPen:local"}}}
    };
    auto& battery = BluetoothBattery::getInstance();
    battery.start(clientBus);
    spin();
    auto level = [&]() { return battery.percentages().value(addr, -1).toInt(); };
    check(level() == 81, "already-connected startup Battery1 81%");
    auto name = [&]() { return battery.property("names").toMap().value(addr).toString(); };
    check(name() == "REDMI Buds 8 Pro", "remote name wins over alias polluted with local adapter name");
    mock.changed(
        dev,
        deviceI,
        {
            {"Alias", "My earbuds"}
    }
    );
    spin();
    check(name() == "My earbuds", "intentional remote alias is preserved");
    mock.changed(
        dev,
        deviceI,
        {
            {"Name", "New remote name"}
    }
    );
    spin();
    check(name() == "My earbuds", "remote name changes do not erase custom aliases");
    mock.changed(
        dev,
        deviceI,
        {
            {"Alias", "YDPen:local"}
    }
    );
    spin();
    check(name() == "New remote name", "live alias corruption falls back to latest remote name");
    mock.changed(
        dev,
        batteryI,
        {
            {"Percentage", uchar(0)}
    }
    );
    spin();
    check(level() == 0, "measured zero remains legitimate zero");
    mock.changed(
        dev,
        batteryI,
        {
            {"Percentage", uchar(255)}
    }
    );
    spin();
    check(level() == -1, "out-of-range Battery1 becomes unknown");
    mock.changed(
        dev,
        batteryI,
        {
            {"Percentage", uchar(64)}
    }
    );
    spin();
    mock.changed(
        dev,
        deviceI,
        {
            {"Connected", false}
    }
    );
    spin();
    check(level() == -1, "disconnect clears Battery1");
    mock.changed(
        dev,
        deviceI,
        {
            {"Connected", true}
    }
    );
    spin();
    check(level() == 64, "reconnect asynchronously rereads Battery1");
    mock.holdProperties = true;
    mock.changed(dev, deviceI, {}, {"Connected"});
    spin();
    check(level() == -1 && mock.heldProperties.size() == 1, "Connected invalidation queues GetAll");
    mock.objects[QDBusObjectPath(dev)][deviceI].insert("Connected", true);
    const auto oldDeviceReply = mock.objects.value(QDBusObjectPath(dev)).value(deviceI);
    mock.changed(
        dev,
        deviceI,
        {
            {"Alias", "Updated while read pending"}
    }
    );
    spin();
    check(mock.heldProperties.size() == 2, "unrelated Alias update preserves pending Connected refresh");
    serviceBus.send(mock.heldProperties.takeFirst().createReply(oldDeviceReply));
    spin();
    check(level() == -1, "superseded GetAll does not overwrite newer deltas");
    mock.holdProperties = false;
    serviceBus.send(
        mock.heldProperties.takeFirst().createReply(mock.objects.value(QDBusObjectPath(dev)).value(deviceI))
    );
    spin();
    check(level() == 64, "replacement GetAll restores connection and battery");
    mock.holdProperties = true;
    mock.changed(dev, batteryI, {}, {"Percentage"});
    spin();
    mock.objects[QDBusObjectPath(dev)][batteryI].insert("Percentage", uchar(64));
    mock.changed(
        dev,
        batteryI,
        {
            {"Source", "fixture"}
    }
    );
    spin();
    check(mock.heldProperties.size() == 2, "unrelated Battery1 property preserves Percentage refresh");
    mock.holdProperties = false;
    for (const auto& request : mock.heldProperties)
        serviceBus.send(request.createReply(mock.objects.value(QDBusObjectPath(dev)).value(batteryI)));
    mock.heldProperties.clear();
    spin();
    check(level() == 64, "replacement Battery1 GetAll supplies missing percentage");
    mock.changed(dev, batteryI, {}, {"Percentage"});
    spin();
    check(level() == -1, "invalidated and absent Percentage unknown");
    mock.removed(dev, {batteryI});
    spin();
    check(level() == -1, "missing Battery1 unknown");
    mock.added(
        svc,
        {
            {serviceI,
             {{"UUID", "0000180f-0000-1000-8000-00805f9b34fb"}, {"Device", QVariant::fromValue(QDBusObjectPath(dev))}}}
    }
    );
    mock.added(
        chr,
        {
            {charI,
             {{"UUID", "00002a19-0000-1000-8000-00805f9b34fb"},
              {"Service", QVariant::fromValue(QDBusObjectPath(svc))},
              {"Flags", QStringList{"read", "notify"}}}}
    }
    );
    spin();
    check(
        level() == 57 && mock.reads == 1 && mock.notifications == 1,
        "BAS fallback real async ReadValue and StartNotify"
    );
    mock.changed(
        chr,
        charI,
        {
            {"Value", QByteArray(1, char(42))}
    }
    );
    spin();
    check(level() == 42, "GATT notification updates percentage");
    mock.changed(
        chr,
        charI,
        {
            {"Value", QByteArray(1, char(150))}
    }
    );
    spin();
    check(level() == 42, "invalid GATT percentage keeps previous value (M5)");
    mock.changed(
        chr,
        charI,
        {
            {"Value", QByteArray("ab")}
    }
    );
    spin();
    check(level() == 42, "invalid GATT length keeps previous value (M5)");
    mock.changed(
        chr,
        charI,
        {
            {"Value", QByteArray(1, char(0))}
    }
    );
    spin();
    check(level() == 0, "GATT measured zero retained");
    mock.changed(
        svc,
        serviceI,
        {
            {"Device", QVariant::fromValue(QDBusObjectPath("/org/bluez/hci0/dev_OTHER"))}
    }
    );
    spin();
    check(level() == -1, "foreign parent device never leaks battery");
    mock.changed(
        svc,
        serviceI,
        {
            {"Device", QVariant::fromValue(QDBusObjectPath(dev))}
    }
    );
    spin();
    mock.holdRead = true;
    mock.changed(
        dev,
        deviceI,
        {
            {"Connected", false}
    }
    );
    spin();
    check(level() == -1, "BAS disconnect clears value");
    mock.changed(
        dev,
        deviceI,
        {
            {"Connected", true}
    }
    );
    spin();
    check(
        level() == -1 && mock.reads == 2 && mock.heldReads.size() == 1,
        "BAS reconnect clears stale cached Value and rereads"
    );
    mock.changed(
        dev,
        deviceI,
        {
            {"Connected", false}
    }
    );
    spin();
    serviceBus.send(mock.heldReads.takeFirst().createReply(QByteArray(1, char(99))));
    spin();
    check(level() == -1, "late ReadValue cannot resurrect disconnected battery");
    mock.holdRead = false;
    mock.value    = QByteArray(1, char(31));
    mock.changed(
        dev,
        deviceI,
        {
            {"Connected", true}
    }
    );
    spin();
    check(level() == 31, "next reconnect accepts fresh GATT result");
    mock.removed(chr, {charI});
    spin();
    check(level() == -1, "characteristic removal clears fallback");
    mock.changed(
        dev,
        deviceI,
        {
            {"Paired", true                                               },
            {"UUIDs",  QStringList{"0000111e-0000-1000-8000-00805f9b34fb"}}
    }
    );
    spin(300);
    check(mock.headset >= 0, "HFP control connection established through Profile1 FD passing");
    auto sendAt = [&](const QByteArray& bytes) {
        ::write(mock.headset, bytes.constData(), bytes.size());
        spin();
    };
    sendAt("AT+BRSF=1023\r");
    char       response[1024];
    const auto responseSize = ::recv(mock.headset, response, sizeof response, MSG_DONTWAIT);
    check(
        responseSize > 0 && QByteArray(response, responseSize).contains("\r\n+BRSF: 1024\r\n\r\nOK\r\n"),
        "HFP information response and final OK have separate CRLF framing"
    );
    sendAt("AT+CIND=?\rAT+CIND?\rAT+CMER=3,0,0,1\rAT+BIND=1,2\rAT+BIND=?\rAT+BIND?\r");
    sendAt("AT+BIEV=2,");
    check(level() == -1, "fragmented HFP report waits for terminator");
    sendAt("100\r");
    check(level() == 100, "captured REDMI HFP BIEV reports real 100 percent");
    sendAt("AT+IPHONEACCEV=1,1,0\r");
    check(level() == 100, "coarse Apple report cannot replace precise BIEV percentage");
    sendAt("AT+BIEV=2,101\rAT+BIEV=1,45\rAT+BIEV=2,-1\r");
    check(level() == 100, "malformed and non-battery HFP indicators cannot overwrite measurement");
    sendAt("AT+BIEV=2,0\r");
    check(level() == 0, "HFP measured zero is preserved");
    ::close(mock.headset);
    mock.headset = -1;
    spin();
    check(level() == -1, "HFP transport loss clears measured battery");
    mock.changed(
        dev,
        deviceI,
        {
            {"Connected", false}
    }
    );
    spin();
    mock.changed(
        dev,
        deviceI,
        {
            {"Connected", true}
    }
    );
    spin(300);
    sendAt("AT+IPHONEACCEV=1,1,0\r");
    check(level() == 10, "reconnect accepts fresh Apple decile without stale precise state");
    sendAt("AT+IPHONEACCEV=2,1,9\r");
    check(level() == 10, "truncated Apple pairs cannot publish battery");
    mock.changed(
        dev,
        deviceI,
        {
            {"Connected", false}
    }
    );
    spin();
    check(level() == -1, "device disconnect clears HFP battery");
    ::close(mock.headset);
    mock.headset = -1;
    mock.added(
        dev,
        {
            {deviceI,  {{"Address", addr}, {"Connected", true}}},
            {batteryI, {{"Percentage", uchar(78)}}             }
    }
    );
    spin();
    check(level() == 78, "late Battery1 interface takes precedence");
    serviceBus.unregisterService("org.bluez");
    spin();
    check(level() == -1, "BlueZ owner loss clears values");
    mock.objects.clear();
    mock.objects[QDBusObjectPath(dev)] = {
        {deviceI,  {{"Address", addr}, {"Connected", true}}},
        {batteryI, {{"Percentage", uchar(69)}}             }
    };
    serviceBus.registerService("org.bluez");
    spin();
    check(level() == 69, "BlueZ restart snapshots existing connection");
    mock.holdSnapshot = true;
    serviceBus.unregisterService("org.bluez");
    spin();
    serviceBus.registerService("org.bluez");
    spin();
    check(!mock.heldSnapshots.isEmpty(), "snapshot request held");
    const auto staleSnapshot = mock.objects;
    mock.changed(
        dev,
        deviceI,
        {
            {"Connected", false}
    }
    );
    spin();
    for (const auto& request : mock.heldSnapshots)
        serviceBus.send(request.createReply(QVariant::fromValue(staleSnapshot)));
    mock.heldSnapshots.clear();
    spin();
    check(level() == -1, "queued disconnect wins over startup snapshot");
    mock.holdSnapshot = false;

    // ================= 审计 M1/M3/M4/M5/M6/M7/M8/M11 回归 =================
    // 起点：耳机已连接、已配对 + HFP UUID；先主动建立一次 HFP 拿到 77%。
    mock.objects[QDBusObjectPath(dev)][deviceI].insert("Paired", true);
    mock.objects[QDBusObjectPath(dev)][deviceI].insert("UUIDs", QStringList{"0000111e-0000-1000-8000-00805f9b34fb"});
    mock.objects[QDBusObjectPath(dev)][deviceI].insert("ServicesResolved", true);
    mock.changed(
        dev,
        deviceI,
        {{"Paired", true}, {"UUIDs", QStringList{"0000111e-0000-1000-8000-00805f9b34fb"}}, {"Connected", true}}
    );
    spin(300);
    check(mock.headset >= 0, "M1 起点：连接后立即建立 HFP 通道");
    sendAt("AT+BIEV=2,77\r");
    check(level() == 77, "M1 起点：HFP 电量 77%");

    // A：自己 close(fd) 后要补 DisconnectProfile，清 BlueZ 侧残留 conn（EALREADY 死锁的修法）。
    // 先把回退通道设为失败，避免 close 后的自动重试（300ms 后）又建起链路。
    mock.failProfile = true;
    ::close(mock.headset);
    mock.headset = -1;
    spin(400); // 让 close 后的自动重试（60s/200=300ms）先失败并消耗到预算
    check(mock.disconnectCalls >= 1, "A: close(fd) 后补发 DisconnectProfile(111e)");

    // M1/M2：失败进入 60s 退避后，任意 BlueZ 信号不得绕过 mDue 再发 ConnectProfile。
    battery.refreshNow();
    spin(150); // 在 300ms 重试间隔之前取基线
    const int callsAfterFailure = mock.profileCalls;
    for (int i = 0; i < 3; ++i) {
        mock.changed(dev, deviceI, {{"RSSI", -40 - i}});
        spin(30);
    }
    check(
        mock.profileCalls == callsAfterFailure,
        "M1/M2: 退避窗口内 BlueZ 信号不能绕过 mDue 再发 ConnectProfile"
    );

    // M3：ConnectProfile 成功但迟迟没有 NewConnection → 看门狗清 mAttempted 后可以再次尝试。
    mock.failProfile      = false;
    mock.skipNewConnection = true;
    spin(150); // 跳过 10s/200=50ms 的用户刷新限速窗口
    const int callsBeforeWatchdog = mock.profileCalls;
    battery.refreshNow();
    spin(200); // 150ms 看门狗触发，并安排 60s/200=300ms 后的第 2 次尝试
    mock.skipNewConnection = false;
    spin(500); // 第 2 次尝试（会话预算 2/2）建立 SLC
    check(
        mock.profileCalls > callsBeforeWatchdog && mock.headset >= 0,
        "M3: ConnectProfile 成功但无 NewConnection，看门狗后重试并建立 SLC"
    );
    sendAt("AT+BIEV=2,66\r");
    check(level() == 66, "M3: 重试成功后电量 66%");

    // HFP 协议策略（bt-hfp-report §5）：SLC 前未知命令 ERROR、SLC 后一律 OK；
    // BIND 必须同时声明 1 和 2；通话动作永远 ERROR；XAPL/XEVENT 按规范应答。
    auto drain = [&]() {
        char buffer[4096];
        while (mock.headset >= 0 && ::recv(mock.headset, buffer, sizeof buffer, MSG_DONTWAIT) > 0) {
        }
    };
    auto sendRead = [&](const QByteArray& bytes) {
        if (mock.headset < 0) return QByteArray();
        drain();
        ::write(mock.headset, bytes.constData(), bytes.size());
        spin(80);
        char       buffer[4096];
        const auto n = ::recv(mock.headset, buffer, sizeof buffer, MSG_DONTWAIT);
        return QByteArray(buffer, n > 0 ? n : 0);
    };
    check(sendRead("AT+FOO=1\r").contains("ERROR"), "HFP: SLC 完成前未知 AT 回 ERROR");
    sendRead("AT+CMER=3,0,0,1\r");
    check(sendRead("AT+FOO=1\r").contains("OK"), "HFP: SLC 完成后未知 AT 回 OK");
    check(sendRead("AT+BIND=?\r").contains("+BIND: (1,2)"), "HFP: BIND=? 同时声明 1 和 2");
    const auto bindQuery = sendRead("AT+BIND?\r");
    check(
        bindQuery.contains("+BIND: 1,1") && bindQuery.contains("+BIND: 2,1"),
        "HFP: BIND? 依次返回 1,1 和 2,1"
    );
    const auto chld = sendRead("AT+CHLD=?\r");
    check(chld.contains("OK") && !chld.contains("ERROR"), "HFP: CHLD=? 查询回 OK");
    check(sendRead("AT+CHUP\r").contains("ERROR"), "HFP: 通话动作 CHUP 仍回 ERROR");
    check(sendRead("AT+XAPL=x\r").contains("+XAPL=iPhone,6"), "HFP: XAPL features=6");
    check(sendRead("AT+XEVENT=BATTERY,4,5\r").contains("OK") && level() == 80, "HFP: XEVENT BATTERY 4/5 -> 80%");

    // M6：ServicesResolved=false 时耳机主动建立的 HFP 必须被接受（不再 Rejected）。
    ::close(mock.headset);
    mock.headset = -1;
    spin(80);
    mock.objects[QDBusObjectPath(dev)][deviceI].insert("ServicesResolved", false);
    mock.changed(dev, deviceI, {{"RSSI", -55}});
    spin(100);
    const int callsBeforeM6 = mock.profileCalls;
    mock.deliverNewConnection(dev);
    spin(150);
    check(mock.headset >= 0, "M6: ServicesResolved=false 时耳机主动 HFP 连接被接受");
    check(mock.profileCalls == callsBeforeM6, "M6: ServicesResolved=false 时不主动发起 ConnectProfile");
    sendAt("AT+BIEV=2,55\r");
    check(level() == 55, "M6: 接受后电量正常上报 55%");

    // M4：只移除 Battery1 不应清掉 HFP 值。
    const QVariantMap currentDevice = mock.objects[QDBusObjectPath(dev)][deviceI];
    mock.added(dev, {{deviceI, currentDevice}, {batteryI, {{"Percentage", uchar(90)}}}});
    spin(100);
    check(level() == 90, "M4: 新到达的 Battery1 值生效（90%）");
    mock.removed(dev, {batteryI});
    spin(100);
    check(level() == 55, "M4: 只移除 Battery1 不清 HFP 值（回到 55%）");

    // M5：畸形 GATT ReadValue 保留旧值，随后有效值覆盖。
    const QString svc2 = dev + "/service002";
    const QString chr2 = svc2 + "/char002";
    mock.value = QByteArray("xy"); // 首次自动读取就是畸形值
    mock.added(
        svc2,
        {{serviceI,
          {{"UUID", "0000180f-0000-1000-8000-00805f9b34fb"},
           {"Device", QVariant::fromValue(QDBusObjectPath(dev))}}}}
    );
    mock.added(
        chr2,
        {{charI,
          {{"UUID", "00002a19-0000-1000-8000-00805f9b34fb"},
           {"Service", QVariant::fromValue(QDBusObjectPath(svc2))},
           {"Flags", QStringList{"read"}}}}}
    );
    spin(100);
    battery.refreshNow();
    spin(150);
    check(level() == 55, "M5: 畸形 ReadValue 保留旧值（55%）");
    mock.value = QByteArray(1, char(33));
    battery.refreshNow();
    spin(150);
    check(level() == 33, "M5: 后续有效 ReadValue 覆盖（33%）");

    // M7：StartNotify 失败后自动重试（notify-only 设备的唯一来源）。
    const QString svc3 = dev + "/service003";
    const QString chr3 = svc3 + "/char003";
    const int     notifyBefore = mock.notifications;
    mock.added(
        svc3,
        {{serviceI,
          {{"UUID", "0000180f-0000-1000-8000-00805f9b34fb"},
           {"Device", QVariant::fromValue(QDBusObjectPath(dev))}}}}
    );
    mock.added(
        chr3,
        {{charI,
          {{"UUID", "00002a19-0000-1000-8000-00805f9b34fb"},
           {"Service", QVariant::fromValue(QDBusObjectPath(svc3))},
           {"Flags", QStringList{"notify"}}}}}
    );
    spin(100);
    check(mock.notifications == notifyBefore + 1, "M7: 首次 StartNotify 成功");
    mock.failNotifyOnce = true;
    mock.removed(chr3, {charI});
    spin(50);
    mock.added(
        chr3,
        {{charI,
          {{"UUID", "00002a19-0000-1000-8000-00805f9b34fb"},
           {"Service", QVariant::fromValue(QDBusObjectPath(svc3))},
           {"Flags", QStringList{"notify"}}}}}
    );
    spin(200);
    check(mock.notifications == notifyBefore + 2, "M7: StartNotify 首次失败");
    spin(2000); // 重试间隔 5min / 200 = 1.5s
    check(mock.notifications >= notifyBefore + 3, "M7: StartNotify 失败后自动重试");

    // M8：GetManagedObjects 首次失败要重试并最终发现设备。
    mock.objects[QDBusObjectPath(dev)][batteryI] = {{"Percentage", uchar(77)}};
    mock.value                                   = QByteArray(1, char(77)); // 快照后的 BAS 读也是 77
    mock.failSnapshotOnce                        = true;
    serviceBus.unregisterService("org.bluez");
    spin(100);
    serviceBus.registerService("org.bluez");
    spin(600);
    check(level() == 77, "M8: GetManagedObjects 首次失败重试后恢复（77%）");

    // M11：last-known 是独立数据；live 值记录时间戳；无关 publish 不刷新时间戳。
    check(battery.lastKnown().value(staleAddr).toInt() == 42, "M11: 启动加载 last-known（独立数据）");
    check(battery.lastKnownTime(staleAddr) == staleTs, "M11: last-known 时间戳来自文件，不被刷新");
    check(!battery.percentages().contains(staleAddr), "M11: last-known 不混进 percentages");
    const qint64 tsAfterSnapshot = battery.lastKnownTime(addr);
    check(tsAfterSnapshot > 0, "M11: live 值也写入 last-known");
    mock.changed(dev, deviceI, {{"RSSI", -60}});
    mock.changed(dev, deviceI, {{"RSSI", -61}});
    spin(150);
    check(battery.lastKnownTime(addr) == tsAfterSnapshot, "M11: 无关 publish 不刷新 last-known 时间戳");

    // ================= P1：单飞槽与 DisconnectProfile 生命周期回归 =================
    // 先确保 HFP 设备可入站，并重新建立一条测试通道。
    mock.changed(
        dev,
        deviceI,
        {{"Paired", true},
         {"UUIDs", QStringList{"0000111e-0000-1000-8000-00805f9b34fb"}},
         {"Connected", true},
         {"ServicesResolved", true}}
    );
    spin(100);
    mock.deliverNewConnection(dev);
    spin(120);
    check(mock.headset >= 0, "P1 setup: HFP 测试通道建立");

    // (a) InProgress 也代表 ConnectProfile 已经真的发出：不能回滚会话预算，否则重复回调
    // 会以 15s 间隔无限重发（旧实现每次 InProgress 都 attempts--）。
    mock.inProgressProfile = true;
    ::close(mock.headset);
    mock.headset = -1;
    spin(200);
    spin(80); // 越过用户刷新的 10s/200 限速窗口
    battery.refreshNow(); // 重置该 ACL 会话预算并立即发起一次
    spin(60);
    const int inProgressBase = mock.profileCalls;
    spin(900); // 60s/200=300ms 间隔：预算用尽后不得再发
    check(
        mock.profileCalls - inProgressBase <= 2,
        "P1: InProgress 计入会话预算，重复回调最多 2 次已发出 ConnectProfile"
    );
    mock.inProgressProfile = false;
    mock.deliverNewConnection(dev);
    spin(120);
    check(mock.headset >= 0, "P1 setup: InProgress 用例后重新建立通道");

    // (b) 别的模块持有 radioBusy 时，close(fd) 触发的 DisconnectProfile 必须排队；
    // 旧实现在这里直接丢弃，BlueZ 残留 conn 会让后续 ConnectProfile EALREADY 死锁。
    mock.failProfile = true; // 让排队清理完成后的自动重连失败，避免干扰后续断言
    bluetooth::activity().radioBusy = true;
    const int disconnectsBeforeBusy = mock.disconnectCalls;
    ::close(mock.headset);
    mock.headset = -1;
    spin(120);
    check(
        mock.disconnectCalls == disconnectsBeforeBusy,
        "P1: 无线电忙时 DisconnectProfile 延后而不是丢弃"
    );
    bluetooth::activity().radioBusy = false;
    spin(80);
    check(
        mock.disconnectCalls == disconnectsBeforeBusy + 1,
        "P1: 单飞槽空出后补发延后的 DisconnectProfile"
    );
    spin(250); // 让失败重试消耗掉，避免下一步 refreshNow 与自动重试竞争
    mock.failProfile = false;

    // (b) ConnectProfile 在途时 BlueZ Release()/reset 使 epoch 过期：迟到完成回调仍必须归还
    // radioBusy（旧实现随 epoch 一起 return，槽永久卡死）。
    mock.holdProfile = true;
    spin(80); // 越过用户刷新的 10s/200 限速窗口
    const int callsBeforeSlot = mock.profileCalls;
    battery.refreshNow();
    spin(100);
    check(
        mock.profileCalls > callsBeforeSlot && bluetooth::activity().radioBusy,
        "P1: ConnectProfile 在途时持有单飞槽"
    );
    auto release = QDBusMessage::createMethodCall(mock.profileOwner, mock.profilePath, "org.bluez.Profile1", "Release");
    clientBus.send(release); // 触发 HfpBattery::Release()：重置 epoch，丢弃在途调用结果
    spin(30);
    check(bluetooth::activity().radioBusy, "P1: reset 不提前释放仍在途的无线电槽");
    mock.holdProfile = false;
    for (const auto& request : mock.heldProfiles) serviceBus.send(request.createReply());
    mock.heldProfiles.clear();
    spin(120);
    check(!bluetooth::activity().radioBusy, "P1: epoch 过期的完成回调仍释放无线电槽");
    QFile::remove(cachePath);

    qInfo() << "ALL BLUETOOTH BATTERY DBUS SMOKE CHECKS PASSED";
}
