// SPDX-License-Identifier: GPL-3.0-only
#include "helper/HfpBattery.h"

#include "helper/BluetoothActivity.h"

#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDateTime>
#include <QDebug>
#include <QSocketNotifier>
#include <QStringList>
#include <QTimer>

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <functional>
#include <sys/socket.h>
#include <unistd.h>

namespace mod {
namespace {
const QString profilePath = QStringLiteral("/com/github/penuniverse/HeadsetBattery");
const QString hfUuid      = QStringLiteral("0000111e-0000-1000-8000-00805f9b34fb");
const QString agUuid      = QStringLiteral("0000111f-0000-1000-8000-00805f9b34fb");

// 主动 ConnectProfile 的预算（env 报告 §4.5 / §7.2）：
//  - 默认等耳机（HF）自己发起 SLC；ConnectProfile 只是“耳机不发 SLC”时的兜底；
//  - 每个 ACL 会话最多 2 次，间隔 >=60s，且要等连接稳定 >=10s、30s 内没有入站 NewConnection；
//  - 不再“失败后 60-120s 无限重试”——那会长期制造 HCI/SDP/RFCOMM 流量。
constexpr int kSessionMaxAttempts     = 2;
constexpr int kProfileAttemptGapMs    = 60000;
constexpr int kStableBeforeProfileMs  = 10000;
constexpr int kInboundQuietMs         = 30000;
// ConnectProfile 返回成功但 30s 内没有 NewConnection：SLC 没建立，按失败处理（M3）。
constexpr int kSlsWatchdogMs = 30000;
// 全局无线电繁忙/重连在途时顺延。
constexpr int kBusyDeferMs = 15000;
// DisconnectProfile 是清残留 conn 的收尾动作，比连接尝试优先；单飞槽被别的模块占用时，
// 用短间隔轮询（只读进程内 atomic，不产生 D-Bus 流量），槽一空就补发。
constexpr int kRadioSlotPollMs = 1000;
// Profile1 注册失败退避：bluetoothd 启动/重启窗口内快速重试，随后每分钟。
constexpr int kRegisterBackoffMs[] = {2000, 4000, 8000, 16000, 30000, 60000};
// BlueZ 主动 Release()/适配器重启后重新注册（否则 HFP 电量源永久缺失）。
constexpr int kReleaseReRegisterMs = 3000;
constexpr int kMinTimerMs          = 100;
constexpr int kRegexTimerMaxMs     = 60000;

qint64 nowMs() { return QDateTime::currentMSecsSinceEpoch(); }

QDBusMessage bluezCall(const QString& path, const QString& interface, const QString& method) {
    return QDBusMessage::createMethodCall(QStringLiteral("org.bluez"), path, interface, method);
}

/// 严格十进制 0..max；负数/空/非数字一律失败（BIEV 越界要回 ERROR，不能静默当成 0）。
bool number(const QByteArray& text, int& value, int max) {
    if (text.isEmpty()) return false;
    for (const auto c : text)
        if (c < '0' || c > '9') return false;
    bool ok = false;
    value   = text.toInt(&ok);
    return ok && value >= 0 && value <= max;
}

// dev_AA_BB_CC_DD_EE_FF -> AA:BB:CC:DD:EE:FF（日志可读；不含任何隐私内容）
QString macFromPath(const QString& path) {
    const int index = path.lastIndexOf(QStringLiteral("dev_"));
    if (index < 0) return path;
    return path.mid(index + 4).replace(QLatin1Char('_'), QLatin1Char(':')).toUpper();
}

QByteArray atKeyword(const QByteArray& command) {
    int cut = command.size();
    for (int i = 0; i < command.size(); ++i) {
        const char c = command.at(i);
        if (c == '=' || c == '?' || c == ' ' || c == '\t' || c == ',') {
            cut = i;
            break;
        }
    }
    return command.left(cut).trimmed().toUpper();
}

// 原始 AT 行日志脱敏：只保留命令关键字；内置的电池/指示器/音量命令才附带数值
// （这些内容只有指示器编号与 0..100 电量，不含姓名/号码/地址等隐私）。
QByteArray sanitizeAtLine(const QByteArray& command) {
    QByteArray              keyword = atKeyword(command);
    static const char* const safeWithValue[] = {
        "AT+BIEV", "AT+IPHONEACCEV", "AT+BIND", "AT+BRSF", "AT+CIND", "AT+VGS", "AT+VGM", "AT+BIA", "AT+XEVENT",
    };
    for (const auto* safe : safeWithValue)
        if (keyword == safe) return command.left(96);
    // 其它命令只保留“AT+字母”部分：拨号（ATD138...）、电话本（AT+CPBS="..."）等后面的内容
    // 可能含号码/姓名，绝不能进日志。
    if (keyword.startsWith("ATD")) return QByteArrayLiteral("ATD");
    for (int i = 0; i < keyword.size(); ++i) {
        const char c = keyword.at(i);
        if (!(c == '+' || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))) {
            keyword.truncate(i);
            break;
        }
    }
    if (keyword.isEmpty()) return QByteArrayLiteral("AT?");
    return keyword;
}

/// 会改变通话/短信状态的“动作类”命令：我们只支持电池，不能假装成功（否则 HF 状态机错乱）。
bool callAction(const QByteArray& command) {
    const QByteArray keyword = atKeyword(command);
    if (keyword.startsWith("ATD")) return true;
    if (keyword == QStringLiteral("AT+CHLD") && !command.contains("=?")) return true; // AT+CHLD=? 是查询
    return keyword == QStringLiteral("ATA") || keyword == QStringLiteral("AT+ATA")
        || keyword == QStringLiteral("AT+BLDN") || keyword == QStringLiteral("AT+CHUP")
        || keyword == QStringLiteral("AT+CMGS") || keyword == QStringLiteral("AT+CMGC");
}

/// 无需实现内容、任何时候都应回 OK 的常见命令（SLC 完成前也常被 HF 顺手发）。
bool alwaysOkKeyword(const QByteArray& keyword) {
    static const char* const commands[] = {
        "AT+VTS", "AT+NREC", "AT+CNUM", "AT+CLIP", "AT+CCWA", "AT+CMEE", "AT+VGS", "AT+VGM",
        "AT+CMOD", "AT+CMUT", "AT+CLAN", "AT+CTTY", "AT+BIA", "AT+BAC", "AT+BCS", "AT+CKPD",
        "AT+ANDROID", "AT+XAPL", "AT+XEVENT",
    };
    for (const auto* command : commands)
        if (keyword == QString::fromLatin1(command)) return true;
    // 厂商扩展（AT+X*）一律宽容；真正解析的 XAPL/XEVENT 在前面单独处理。
    if (keyword.startsWith("AT+X")) return true;
    return false;
}
} // namespace

/// 一条已建立的 RFCOMM/SLC 连接：只做 AT 解析、电量上报与日志，不碰 D-Bus。
class HfpBatteryConnection : public QObject {
public:
    int            fd;
    QSocketNotifier *reader, *writer;
    QByteArray     input, output;
    QString        address; ///< 人类可读 MAC（日志用）
    bool           preciseBattery = false; ///< 收到过 AT+BIEV=2
    bool           slcDone        = false; ///< 收到 AT+CMER=（PulseAudio 同款判定）
    bool           hfSupportsBattery = false;
    int            bytesRead = 0, commands = 0, biev = 0, iaccev = 0, xevent = 0;
    std::function<void(int)>               measured;
    std::function<void(const QString&)>    closed; ///< 参数：断开原因（eof/io/oversize/replaced/requested/released）
    bool                                   finished = false;

    HfpBatteryConnection(int socket, const QString& humanAddress, QObject* parent)
        : QObject(parent), fd(socket), address(humanAddress) {
        reader = new QSocketNotifier(fd, QSocketNotifier::Read, this);
        writer = new QSocketNotifier(fd, QSocketNotifier::Write, this);
        writer->setEnabled(false);
        connect(reader, &QSocketNotifier::activated, this, [this]() { receive(); });
        connect(writer, &QSocketNotifier::activated, this, [this]() { flush(); });
    }
    ~HfpBatteryConnection() override {
        reader->setEnabled(false);
        writer->setEnabled(false);
        if (fd >= 0) ::close(fd);
    }

    void log(const QString& text) const { qInfo("[HFP] %s %s", address.toUtf8().constData(), text.toUtf8().constData()); }

    void stop(const QString& reason) {
        if (finished) return;
        finished = true;
        reader->setEnabled(false);
        writer->setEnabled(false);
        if (fd >= 0) ::close(fd);
        fd = -1;
        log(
            QStringLiteral("close: reason=%1 bytes=%2 cmds=%3 biev=%4 iaccev=%5")
                .arg(reason)
                .arg(bytesRead)
                .arg(commands)
                .arg(biev)
                .arg(iaccev)
        );
        if (closed) closed(reason);
        deleteLater();
    }

    void flush() {
        while (fd >= 0 && !output.isEmpty()) {
            const auto n = ::send(fd, output.constData(), output.size(), MSG_NOSIGNAL);
            if (n > 0) {
                output.remove(0, n);
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                break;
            } else {
                stop(QStringLiteral("io"));
                return;
            }
        }
        writer->setEnabled(fd >= 0 && !output.isEmpty());
    }

    void writeOut(const QByteArray& bytes) {
        if (fd < 0) return;
        output += bytes;
        if (output.size() > 8192) {
            stop(QStringLiteral("oversize"));
            return;
        }
        flush();
    }

    /// 先发 body（可多行，不含 CRLF 结尾的 OK），再发 OK。每行都按 §6 格式记日志。
    void reply(const QByteArray& body = {}) {
        QByteArray payload;
        if (!body.isEmpty()) {
            const auto lines = body.split('\n');
            for (const auto& line : lines) {
                if (line.trimmed().isEmpty()) continue;
                log(QStringLiteral(">> %1").arg(QString::fromUtf8(line.trimmed())));
                payload += line.trimmed() + "\r\n";
            }
            payload = "\r\n" + payload;
        }
        payload += "\r\nOK\r\n";
        log(QStringLiteral(">> OK"));
        writeOut(payload);
    }

    void error(const QByteArray& command) {
        log(QStringLiteral(">> ERROR  (cmd=%1)").arg(QString::fromUtf8(sanitizeAtLine(command))));
        writeOut("\r\nERROR\r\n");
    }

    void receive() {
        char bytes[1024];
        while (fd >= 0) {
            const auto n = ::read(fd, bytes, sizeof bytes);
            if (n > 0) {
                bytesRead += n;
                input.append(bytes, n);
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                break;
            } else {
                stop(QStringLiteral("eof"));
                return;
            }
            if (input.size() > 4096) {
                stop(QStringLiteral("oversize"));
                return;
            }
            // HFP 行结束是 CRLF；少数耳机只发 LF 或 CR。两种都接受，避免 input 一直增长到上限后
            // 直接断开 RFCOMM（那会表现为“连上几秒后电量变未知”）。
            while (fd >= 0) {
                const int cr = input.indexOf('\r');
                const int lf = input.indexOf('\n');
                if (cr < 0 && lf < 0) break;
                const int  end     = (cr < 0) ? lf : (lf < 0 ? cr : std::min(cr, lf));
                const auto command = input.left(end).trimmed();
                input.remove(0, end + 1);
                if (!command.isEmpty()) consume(command);
            }
        }
    }

    void consume(const QByteArray& command) {
        ++commands;
        log(QStringLiteral("<< %1").arg(QString::fromUtf8(sanitizeAtLine(command))));
        const QByteArray keyword = atKeyword(command);
        if (command.startsWith("AT+BRSF=")) {
            // HF Indicators（AG 位图 bit10 = 1024）。不要加 bit9(512)：声明 codec negotiation 后
            // HF 会发 AT+BAC 并等 +BCS，我们没实现，SLC 会卡在协商阶段（比现在更糟）。
            reply("+BRSF: 1024");
        } else if (command == "AT+CIND=?") {
            reply("+CIND: (\"service\",(0,1)),(\"call\",(0,1)),(\"callsetup\",(0-3))");
        } else if (command == "AT+CIND?") {
            reply("+CIND: 0,0,0"); // No telephony service or calls on the pen.
        } else if (command == "AT+BIND=?") {
            // 部分耳机（Pixel Buds 2 等）要求列表里同时出现 1 和 2 才按 HFP 1.7 上报电量。
            reply("+BIND: (1,2)");
        } else if (command == "AT+BIND?") {
            // 两行写法兼容只接受多行的 HF：1=Enhanced Safety，2=Battery。
            reply("+BIND: 1,1\r\n+BIND: 2,1");
            hfSupportsBattery = true;
        } else if (command.startsWith("AT+BIND=")) {
            hfSupportsBattery = command.mid(8).contains('2');
            reply();
            log(QStringLiteral("BIND: hf_supports_battery=%1").arg(hfSupportsBattery ? 1 : 0));
        } else if (command.startsWith("AT+BIEV=")) {
            // HF indicator 事件。ind=2 是电量；ind=1 是 Enhanced Safety（很多耳机也照发，收下忽略）。
            const auto fields = command.mid(8).split(',');
            int        indicator = -1, level = -1;
            if (fields.size() == 2 && number(fields[0].trimmed(), indicator, 100)) {
                if (indicator != 2) {
                    reply();
                    log(QStringLiteral("BIEV: ignored ind=%1").arg(indicator));
                    return;
                }
                if (!number(fields[1].trimmed(), level, 100)) {
                    // 规范要求越界/非法值回 ERROR（这是唯一我们主动回 ERROR 的正常业务命令）。
                    error(command);
                    return;
                }
                ++biev;
                preciseBattery = true;
                log(QStringLiteral("BIEV: ind=2 val=%1").arg(level));
                if (measured) measured(level);
                reply();
            } else {
                reply(); // 结构无法识别：宽容回 OK，避免耳机因 ERROR 断 SLC
            }
        } else if (command.startsWith("AT+XAPL=")) {
            reply("+XAPL=iPhone,6"); // bit1=电量, bit2=dock 状态（PulseAudio 用 6）
        } else if (command.startsWith("AT+IPHONEACCEV=")) {
            // 苹果式电量报告：count 后跟 count 组 (key,value)。key1=电量十分位(0..9)，key2=入坞(0/1)。
            // 第三方耳机常夹带未知 key 或多余字段；结构残缺回 OK 但不上报、未知 key 忽略。
            const auto fields = command.mid(15).split(',');
            int        count, level = -1;
            if (!number(fields.value(0).trimmed(), count, 16) || count < 1 || fields.size() < 1 + 2 * count) {
                reply();
                return;
            }
            for (int i = 0; i < count; ++i) {
                int key, value;
                if (!number(fields[1 + 2 * i].trimmed(), key, 2) || key < 1) continue;
                if (key == 1) {
                    if (number(fields[2 + 2 * i].trimmed(), value, 9)) level = (value + 1) * 10; // Apple deciles
                }
            }
            ++iaccev;
            log(QStringLiteral("IPHONEACCEV: n=%1 level=%2").arg(count).arg(level));
            if (!preciseBattery && level >= 0 && measured) measured(level);
            reply();
        } else if (command.startsWith("AT+XEVENT=")) {
            // Plantronics：AT+XEVENT=BATTERY,<lvl>,<n> -> lvl*100/n。
            const auto fields = command.mid(10).split(',');
            int        level = -1, total = -1;
            if (fields.size() >= 3 && fields[0].trimmed().toUpper() == "BATTERY"
                && number(fields[1].trimmed(), level, 100) && number(fields[2].trimmed(), total, 100) && total > 0
                && level <= total) {
                const int pct = level * 100 / total;
                ++xevent;
                log(QStringLiteral("XEVENT: BATTERY %1/%2 -> %3%").arg(level).arg(total).arg(pct));
                if (measured) measured(pct);
            } else {
                log(QStringLiteral("XEVENT: ignored"));
            }
            reply();
        } else if (keyword == QStringLiteral("AT+CMER")) {
            // SLC 完成标志（与 PulseAudio 相同判定）。之后所有未知命令回 OK，避免 ERROR 让耳机断开。
            slcDone = true;
            log(
                QStringLiteral("SLC done after %1 cmds (biev=%2 iaccev=%3)")
                    .arg(commands)
                    .arg(biev)
                    .arg(iaccev)
            );
            reply();
        } else if (keyword == QStringLiteral("AT+COPS")) {
            if (command.contains('?')) {
                reply("+COPS: 0,0,\"\"");
            } else {
                reply();
            }
        } else if (keyword == QStringLiteral("AT+CLCC")) {
            reply(); // 无通话：空列表 + OK
        } else if (callAction(command)) {
            // 真正的通话动作不能假装成功（HF 会以为在通话）。这些命令在 SLC 前后都回 ERROR。
            error(command);
        } else if (alwaysOkKeyword(keyword) || keyword == QStringLiteral("AT+CHLD")) {
            reply();
        } else if (command.startsWith("AT")) {
            if (slcDone) {
                // PulseAudio 同款策略：SLC 完成后对未知命令一律 OK（HF 只是顺手报状态）。
                reply();
            } else {
                error(command);
            }
        } else {
            // 非 AT 行（乱码/空 payload）：SLC 前 ERROR，SLC 后宽容。
            if (slcDone) {
                reply();
            } else {
                error(command);
            }
        }
    }
};

HfpBattery::HfpBattery(const QDBusConnection& bus, QObject* parent) : QObject(parent), mBus(bus) {
    mRetryTimer.setSingleShot(true);
    connect(&mRetryTimer, &QTimer::timeout, this, [this]() { onRetryTimer(); });
    mRegisterTimer.setSingleShot(true);
    connect(&mRegisterTimer, &QTimer::timeout, this, [this]() { registerProfile(); });
    mDisconnectTimer.setSingleShot(true);
    connect(&mDisconnectTimer, &QTimer::timeout, this, [this]() { pumpRadio(); });
    // 低频兜底（纯进程内定时器，不访问 D-Bus）：只在“会话预算还没用完、但没有排程”时补一次。
    mIdleTimer.setInterval(60000);
    connect(&mIdleTimer, &QTimer::timeout, this, [this]() { idleScan(); });
    mIdleTimer.start();
    mExported = mBus.registerObject(profilePath, this, QDBusConnection::ExportAllSlots);
}

HfpBattery::~HfpBattery() {
    ++mEpoch;
    mRetryTimer.stop();
    mIdleTimer.stop();
    mRegisterTimer.stop();
    mDisconnectTimer.stop();
    // 单飞槽由本对象持有：析构后完成回调不会再跑，必须在这里归还，否则全局 radioBusy 永久卡死。
    if (mRadioInFlight) {
        mRadioInFlight                  = false;
        bluetooth::activity().radioBusy = false;
    }
    mPendingDisconnects.clear();
    const auto devices = mConnections.keys();
    for (const auto& device : devices) {
        // 析构期间不再对外发 batteryChanged(-1)：上游可能已开始销毁自己的成员。
        if (auto* connection = mConnections.take(device)) {
            connection->measured = {};
            connection->closed   = {};
            connection->stop(QStringLiteral("released"));
        }
    }
    qDeleteAll(mConnections);
    if (mRegistered) {
        auto request = bluezCall(
            QStringLiteral("/org/bluez"),
            QStringLiteral("org.bluez.ProfileManager1"),
            QStringLiteral("UnregisterProfile")
        );
        request << QVariant::fromValue(QDBusObjectPath(profilePath));
        mBus.asyncCall(request);
    }
    if (mExported) mBus.unregisterObject(profilePath);
}

void HfpBattery::reset() {
    ++mEpoch;
    const auto devices = mConnections.keys();
    for (const auto& device : devices) {
        if (auto* connection = mConnections.value(device)) connection->stop(QStringLiteral("reset"));
    }
    qDeleteAll(mConnections);
    mConnections.clear();
    mDevices.clear();
    mKnown.clear();
    mSessions.clear();
    mAttempted.clear();
    mPending.clear();
    mAttemptTokens.clear();
    mPendingDisconnects.clear();
    mFailures.clear();
    mLastError.clear();
    mDue.clear();
    mRegisterTimer.stop();
    mDisconnectTimer.stop();
    mRegisterDue      = 0;
    mRegisterFailures = 0;
    mRegisterPending  = false;
    mRetryTimer.stop();
    mRegistered = false;
    mOwner.clear();
    registerProfile();
}

void HfpBattery::registerProfile() {
    if (mRegistered || mRegisterPending || !mExported) return;
    const auto epoch = mEpoch;
    mRegisterDue     = 0;
    mRegisterPending = true;
    auto request     = bluezCall(
        QStringLiteral("/org/bluez"),
        QStringLiteral("org.bluez.ProfileManager1"),
        QStringLiteral("RegisterProfile")
    );
    request << QVariant::fromValue(QDBusObjectPath(profilePath)) << agUuid
            << QVariantMap{
                   {QStringLiteral("Name"),                   QStringLiteral("PenMods headphone battery")},
                   {QStringLiteral("Channel"),                QVariant::fromValue(quint16(0))             },
                   {QStringLiteral("Version"),                QVariant::fromValue(quint16(0x0107))        },
                   // SDP 的 0x0311 与 BRSF 位布局不同，这里必须是 SDP 位图；0 表示不声明 3-way/EC-NR/WBS。
                   {QStringLiteral("Features"),               QVariant::fromValue(quint16(0))             },
                   // env 报告 §2.4：RequireAuthentication=false 会降级为无认证/无加密（sec_level=LOW）；
                   // 正确做法是 RequireAuthentication=true（MEDIUM，已配对耳机透明通过）+
                   // RequireAuthorization=false（这才是“不找 agent 授权”的开关）。
                   {QStringLiteral("RequireAuthentication"),  true                                        },
                   {QStringLiteral("RequireAuthorization"),   false                                       },
                   {QStringLiteral("AutoConnect"),            false                                       }
    };
    auto* watcher = new QDBusPendingCallWatcher(mBus.asyncCall(request), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, epoch](QDBusPendingCallWatcher* pending) {
        QDBusPendingReply<> reply = *pending;
        const QString       owner = pending->reply().service();
        pending->deleteLater();
        // 先复位 in-flight 标记：即使 epoch 已变（reset/Release 过）也不能把状态卡死。
        mRegisterPending = false;
        if (epoch != mEpoch) return;
        if (reply.isError()) {
            const int index = std::min<int>(mRegisterFailures, static_cast<int>(std::size(kRegisterBackoffMs)) - 1);
            const int delay = bluetooth::btScaled(kRegisterBackoffMs[index]);
            ++mRegisterFailures;
            qInfo(
                "[BT电量] Profile1 注册失败（%s），%d ms 后重试",
                reply.error().message().toUtf8().constData(),
                delay
            );
            scheduleRegister(delay);
            return;
        }
        mRegisterFailures = 0;
        mRegistered       = true;
        mOwner            = owner;
        qInfo("[BT电量] Profile1 注册成功（HFP AG 已就绪，等待耳机入站）");
        for (const auto& device : mDevices) connectDevice(device);
        armTimer();
    });
}

void HfpBattery::scheduleRegister(int delayMs) {
    if (mRegistered || mRegisterPending) return;
    mRegisterDue = nowMs() + std::max(delayMs, 1);
    mRegisterTimer.start(std::max(delayMs, 1));
}

void HfpBattery::sync(const QSet<QString>& connectable, const QSet<QString>& known) {
    const auto removedKnown = mKnown - known;
    mKnown                  = known;
    mDevices                = connectable;
    for (const auto& device : removedKnown) {
        mSessions.remove(device);
        mFailures.remove(device);
        mLastError.remove(device);
        mDue.remove(device);
        mAttempted.remove(device);
        mAttemptTokens.remove(device);
        mPending.remove(device);
        mPendingDisconnects.remove(device); // 设备已消失：残留 conn 由 BlueZ 清理，断开请求作废
        // 设备真的断开/取消配对：BlueZ 会自己销毁 RFCOMM conn，不需要 DisconnectProfile。
        if (auto* connection = mConnections.value(device)) connection->stop(QStringLiteral("device-gone"));
        mConnections.remove(device);
    }
    for (const auto& device : mKnown) {
        if (mSessions.contains(device)) continue;
        Session session;
        session.startedAt = nowMs();
        mSessions.insert(device, session);
    }
    if (mRegistered) {
        for (const auto& device : mDevices) connectDevice(device);
    }
    armTimer();
}

void HfpBattery::refreshNow() {
    if (bluetooth::activity().adapterOff) return;
    if (!mRegistered) {
        if (!mRegisterPending && mRegisterDue <= 0) scheduleRegister(0);
        return;
    }
    // 用户明确刷新：允许重建该 ACL 会话的尝试预算（每 ACL 会话最多仍受 2 次/60s 约束），
    // 但 10s 内只放宽一次，避免设置页反复打开就反复 ConnectProfile。
    const qint64 now     = nowMs();
    const bool   tooSoon = now - bluetooth::activity().lastHfpAttemptMs.load() < bluetooth::btScaled(10000);
    if (tooSoon) return;
    qInfo("[BT电量] 用户主动刷新：重置 HFP 尝试预算并立即重试");
    for (const auto& device : mDevices) {
        if (mConnections.contains(device) || mPending.contains(device)) continue;
        Session& session     = mSessions[device];
        session.startedAt    = now - bluetooth::btScaled(kStableBeforeProfileMs);
        session.attempts     = 0;
        session.lastAttemptAt = 0;
        mFailures.remove(device);
        mAttempted.remove(device);
        mAttemptTokens.remove(device);
        connectDevice(device);
    }
    armTimer();
}

bool HfpBattery::attemptAllowed(const QString& device, qint64* waitMs) const {
    const Session session = mSessions.value(device);
    const qint64  now     = nowMs();
    if (session.attempts >= kSessionMaxAttempts) return false;
    const qint64 stableAt = session.startedAt > 0 ? session.startedAt + bluetooth::btScaled(kStableBeforeProfileMs) : now;
    if (now < stableAt) {
        if (waitMs) *waitMs = stableAt - now;
        return false;
    }
    const qint64 gapAt = session.lastAttemptAt > 0 ? session.lastAttemptAt + bluetooth::btScaled(kProfileAttemptGapMs) : now;
    if (now < gapAt) {
        if (waitMs) *waitMs = gapAt - now;
        return false;
    }
    const qint64 quietAt = session.lastInboundAt > 0 ? session.lastInboundAt + bluetooth::btScaled(kInboundQuietMs) : now;
    if (now < quietAt) {
        if (waitMs) *waitMs = quietAt - now;
        return false;
    }
    return true;
}

void HfpBattery::connectDevice(const QString& device) {
    if (mAttempted.contains(device) || mPending.contains(device) || mConnections.contains(device)) return;
    if (!mDevices.contains(device)) return;
    if (bluetooth::activity().adapterOff) return;
    // 收尾的 DisconnectProfile 优先于任何新连接：清不掉 BlueZ 残留 conn 的话，新 ConnectProfile
    // 只会 EALREADY“成功”并再次卡死，所以先让断开队列排空。
    if (!mPendingDisconnects.isEmpty()) {
        mDue[device] = nowMs() + bluetooth::btScaled(kRadioSlotPollMs);
        armTimer();
        return;
    }
    if (mRadioInFlight || bluetooth::activity().reconnectBusy || bluetooth::activity().radioBusy) {
        mDue[device] = nowMs() + bluetooth::btScaled(kBusyDeferMs);
        armTimer();
        return;
    }
    qint64 waitMs = 0;
    if (!attemptAllowed(device, &waitMs)) {
        if (waitMs > 0) mDue[device] = nowMs() + waitMs;
        armTimer();
        return;
    }
    const QString mac = macFromPath(device);
    Session&      session = mSessions[device];
    session.attempts++;
    session.lastAttemptAt = nowMs();
    ++mProfileAttempts;
    const auto epoch = mEpoch;
    const quint64 token = ++mNextAttemptToken;
    mAttempted.insert(device);
    mAttemptTokens.insert(device, token);
    mPending.insert(device);
    mDue.remove(device);
    // 全局无线电动作单飞：HFP/重连任何时刻最多一个 Connect/ConnectProfile 在途。
    mRadioInFlight                          = true;
    bluetooth::activity().radioBusy         = true;
    bluetooth::activity().lastHfpAttemptMs  = nowMs();
    qInfo(
        "[BT电量] HFP 连接尝试: %s（会话第 %d/%d 次）",
        mac.toUtf8().constData(),
        session.attempts,
        kSessionMaxAttempts
    );
    auto  request = bluezCall(device, QStringLiteral("org.bluez.Device1"), QStringLiteral("ConnectProfile"));
    request << hfUuid;
    auto* watcher = new QDBusPendingCallWatcher(mBus.asyncCall(request), this);
    connect(
        watcher,
        &QDBusPendingCallWatcher::finished,
        this,
        [this, device, mac, epoch, token](QDBusPendingCallWatcher* pending) {
            QDBusPendingReply<> reply = *pending;
            pending->deleteLater();
            mPending.remove(device);
            // 单飞槽只由发起本次调用的完成回调释放：即使 epoch 已变（reset/Release）也要归还，
            // 否则 radioBusy 会永久卡死；epoch 检查只负责丢弃过期的业务结果。
            if (mRadioInFlight) {
                mRadioInFlight                  = false;
                bluetooth::activity().radioBusy = false;
            }
            pumpRadio(); // 排队的 DisconnectProfile 优先于后续连接尝试
            armTimer();
            if (epoch != mEpoch) return;
            if (!reply.isError()) {
                // M3：调用成功不代表 SLC 已建立；30s 看门狗等 NewConnection。
                QTimer::singleShot(bluetooth::btScaled(kSlsWatchdogMs), this, [this, device, mac, token]() {
                    if (mAttemptTokens.value(device) != token) return;
                    if (mConnections.contains(device) || mPending.contains(device)) return;
                    if (!mKnown.contains(device) && !mDevices.contains(device)) return;
                    mAttemptTokens.remove(device);
                    mAttempted.remove(device);
                    ++mFailures[device];
                    mLastError[device] = QStringLiteral("ConnectProfile 成功但 30s 无 NewConnection（SLC 未建立）");
                    qInfo("[BT电量] SLC 看门狗超时: %s", mac.toUtf8().constData());
                    scheduleNextAttemptIfAllowed(device, "看门狗");
                });
                return;
            }
            if (mConnections.contains(device) || !mKnown.contains(device)) return;
            mAttempted.remove(device);
            mAttemptTokens.remove(device);
            if (reply.error().name() == QStringLiteral("org.bluez.Error.InProgress")) {
                // 不是失败（别人正在连/SDP browse），但本次 ConnectProfile 已经真的发出，
                // 必须计入会话预算；否则反复 InProgress 会无限重发、绕过 ≤2 次上限。
                qInfo(
                    "[BT电量] ConnectProfile 被 InProgress 拒绝（会话第 %d/%d 次，按已发出计数）",
                    mSessions.value(device).attempts,
                    kSessionMaxAttempts
                );
                scheduleNextAttemptIfAllowed(device, "InProgress");
                return;
            }
            ++mFailures[device];
            mLastError[device] = QStringLiteral("%1: %2").arg(reply.error().name(), reply.error().message());
            qInfo(
                "[BT电量] HFP 连接失败: %s（%s）",
                mac.toUtf8().constData(),
                reply.error().message().toUtf8().constData()
            );
            scheduleNextAttemptIfAllowed(device, "失败");
        }
    );
}

void HfpBattery::scheduleNextAttemptIfAllowed(const QString& device, const char* reason) {
    const Session session = mSessions.value(device);
    if (device.isEmpty() || !mKnown.contains(device)) return;
    if (session.attempts >= kSessionMaxAttempts) {
        qInfo(
            "[BT电量] HFP 会话尝试预算用尽: %s（%s），等待新 ACL/耳机事件/用户刷新",
            macFromPath(device).toUtf8().constData(),
            reason
        );
        return;
    }
    const qint64 gapAt = session.lastAttemptAt + bluetooth::btScaled(kProfileAttemptGapMs);
    mDue[device]       = std::max(nowMs() + 1, gapAt);
    armTimer();
}

void HfpBattery::requestDisconnectProfile(const QString& device) {
    // A：自己 close(fd) 后必须清 BlueZ 侧 conn，否则下一次 ConnectProfile 会 EALREADY“成功”，
    // 永远等不到 NewConnection（电量永久未知的死锁）。这是清理动作，不占会话预算。
    // 不能在 radioBusy 时直接丢弃：那会把“清残留”永久漏掉。先入队，再让单飞调度器
    // 在槽空出来时优先补发（connectDevice 也会为此让路）。
    if (!mRegistered) return;
    if (!mPendingDisconnects.contains(device)) {
        mPendingDisconnects.insert(device);
        if (mRadioInFlight || bluetooth::activity().radioBusy)
            qInfo(
                "[BT电量] DisconnectProfile 延后（无线电忙）: %s",
                macFromPath(device).toUtf8().constData()
            );
    }
    pumpRadio();
}

void HfpBattery::startDisconnectProfile(const QString& device) {
    mPendingDisconnects.remove(device);
    const auto epoch = mEpoch;
    mRadioInFlight                  = true;
    bluetooth::activity().radioBusy = true;
    qInfo("[BT电量] DisconnectProfile: %s", macFromPath(device).toUtf8().constData());
    auto  request = bluezCall(device, QStringLiteral("org.bluez.Device1"), QStringLiteral("DisconnectProfile"));
    request << hfUuid;
    auto* watcher = new QDBusPendingCallWatcher(mBus.asyncCall(request), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, device, epoch](QDBusPendingCallWatcher* pending) {
        QDBusPendingReply<> reply = *pending;
        pending->deleteLater();
        // 即使 reset/Release 让 epoch 过期，单飞槽也必须由本次完成回调归还。
        if (mRadioInFlight) {
            mRadioInFlight                  = false;
            bluetooth::activity().radioBusy = false;
        }
        if (epoch == mEpoch) {
            if (!reply.isError()) {
                qInfo("[BT电量] DisconnectProfile 完成: %s", macFromPath(device).toUtf8().constData());
            } else {
                const QString name = reply.error().name();
                if (!name.endsWith(QStringLiteral("DoesNotExist")) && !name.endsWith(QStringLiteral("NotSupported"))
                    && !name.endsWith(QStringLiteral("Failed")) && !name.endsWith(QStringLiteral("InProgress")))
                    qInfo(
                        "[BT电量] DisconnectProfile 失败: %s（%s）",
                        name.toUtf8().constData(),
                        reply.error().message().toUtf8().constData()
                    );
            }
        }
        pumpRadio();
        armTimer();
    });
}

void HfpBattery::pumpRadio() {
    mDisconnectTimer.stop();
    if (!mRegistered) return;
    if (mRadioInFlight || bluetooth::activity().radioBusy) {
        // 槽被别的模块（重连）占用：稍后再试，不产生 D-Bus 流量。
        if (!mPendingDisconnects.isEmpty()) mDisconnectTimer.start(bluetooth::btScaled(kRadioSlotPollMs));
        return;
    }
    if (mPendingDisconnects.isEmpty()) return;
    // 必须先拷贝：startDisconnectProfile 会先把该 key 从 set 里移除，引用随即失效。
    const QString device = *mPendingDisconnects.begin();
    startDisconnectProfile(device);
}

void HfpBattery::closeDevice(const QString& device, bool deviceGone) {
    Q_UNUSED(deviceGone);
    mAttempted.remove(device);
    mAttemptTokens.remove(device);
    mPending.remove(device);
    mDue.remove(device);
    if (auto* connection = mConnections.take(device)) connection->stop(QStringLiteral("reset"));
}

void HfpBattery::armTimer() {
    if (!mRegistered) return;
    qint64 next = 0;
    for (auto it = mDue.cbegin(); it != mDue.cend(); ++it) {
        if (next == 0 || it.value() < next) next = it.value();
    }
    if (next == 0) {
        mRetryTimer.stop();
        return;
    }
    const qint64 delay = std::clamp<qint64>(next - nowMs(), 1, kRegexTimerMaxMs);
    mRetryTimer.start(static_cast<int>(delay));
}

void HfpBattery::onRetryTimer() {
    if (!mRegistered) return;
    // 清残留 conn 优先：排队未空时先补 DisconnectProfile，连接尝试留到断开完成后的 armTimer。
    if (!mPendingDisconnects.isEmpty()) {
        pumpRadio();
        if (!mPendingDisconnects.isEmpty() || mRadioInFlight || bluetooth::activity().radioBusy) return;
    }
    const qint64 now = nowMs();
    QStringList  due;
    for (auto it = mDue.cbegin(); it != mDue.cend(); ++it) {
        if (it.value() <= now) due.append(it.key());
    }
    for (const auto& device : due) {
        mDue.remove(device);
        if (mConnections.contains(device) || mPending.contains(device)) continue;
        connectDevice(device);
    }
    armTimer();
}

void HfpBattery::idleScan() {
    if (!mRegistered || mDevices.isEmpty() || bluetooth::activity().adapterOff || bluetooth::activity().reconnectBusy)
        return;
    for (const auto& device : mDevices) {
        if (mConnections.contains(device) || mPending.contains(device) || mAttempted.contains(device)) continue;
        if (mSessions.value(device).attempts >= kSessionMaxAttempts) continue; // 预算耗尽：只等事件/用户刷新
        if (!mDue.contains(device)) mDue[device] = nowMs();
    }
    armTimer();
}

void HfpBattery::Release() {
    // BlueZ 释放 profile（bluetoothd 退出/被重新配置）：关通道、清状态、延迟重新注册。
    ++mEpoch;
    const auto devices = mConnections.keys();
    for (const auto& device : devices) {
        if (auto* connection = mConnections.take(device)) connection->stop(QStringLiteral("released"));
    }
    mConnections.clear();
    mAttempted.clear();
    mPending.clear();
    mAttemptTokens.clear();
    mPendingDisconnects.clear();
    mDue.clear();
    mSessions.clear();
    mRegistered = false;
    mOwner.clear();
    mRetryTimer.stop();
    mDisconnectTimer.stop();
    qInfo("[BT电量] Profile1 被 BlueZ 释放，%d ms 后重新注册", bluetooth::btScaled(kReleaseReRegisterMs));
    scheduleRegister(bluetooth::btScaled(kReleaseReRegisterMs));
}

void HfpBattery::NewConnection(
    const QDBusObjectPath&         device,
    const QDBusUnixFileDescriptor& descriptor,
    const QVariantMap&             properties
) {
    Q_UNUSED(properties);
    const QString path = device.path();
    // D-Bus 调用方必须是 BlueZ 或本 profile 的注册者；否则视为伪造（防其它进程塞 fd）。
    const QString sender = message().service();
    if (!sender.isEmpty() && sender != mOwner && sender != QStringLiteral("org.bluez")) {
        sendErrorReply(QStringLiteral("org.bluez.Error.Rejected"), QStringLiteral("Unknown caller"));
        return;
    }
    // M6/C：接受“已配对/已连接”的 HFP 设备，而不是只认 ServicesResolved 完成后的 mDevices。
    // 耳机连上 ACL 后会立刻主动开 HFP SLC，此时 ServicesResolved 往往还是 false；旧逻辑
    // Rejected 会让耳机 HFP 建链失败，可能连带 ACL 断开/反复重试（“连接不稳”头号嫌疑）。
    if (!mKnown.contains(path)) {
        ++mRejects;
        qInfo("[HFP] %s REJECTED: not paired/connected", macFromPath(path).toUtf8().constData());
        sendErrorReply(QStringLiteral("org.bluez.Error.Rejected"), QStringLiteral("Not a paired/connected headset"));
        return;
    }
    // QDBusUnixFileDescriptor 在 slot 返回后会关闭它自己的 fd，必须 dup 一份非阻塞副本自己持有。
    const int owned = fcntl(descriptor.fileDescriptor(), F_DUPFD_CLOEXEC, 0);
    if (owned < 0 || fcntl(owned, F_SETFL, O_NONBLOCK) < 0) {
        if (owned >= 0) ::close(owned);
        ++mRejects;
        qInfo("[HFP] %s REJECTED: cannot own RFCOMM socket", macFromPath(path).toUtf8().constData());
        sendErrorReply(QStringLiteral("org.bluez.Error.Rejected"), QStringLiteral("Cannot own RFCOMM socket"));
        return;
    }
    // 新的通道已经建立：之前排队的 DisconnectProfile 会误拆这条连接，必须作废。
    mPendingDisconnects.remove(path);
    if (auto* old = mConnections.take(path)) old->stop(QStringLiteral("replaced"));
    auto* connection = new HfpBatteryConnection(owned, macFromPath(path), this);
    mConnections.insert(path, connection);
    ++mNewConnections;
    Session& session = mSessions[path];
    if (session.startedAt == 0) session.startedAt = nowMs();
    session.lastInboundAt = nowMs();
    mAttempted.remove(path);
    mAttemptTokens.remove(path);
    mDue.remove(path);
    qInfo("[HFP] %s NewConnection accepted (SLC handshake starts)", macFromPath(path).toUtf8().constData());
    connection->measured = [this, path](int level) { emit batteryChanged(path, level); };
    connection->closed   = [this, path](const QString& reason) {
        mConnections.remove(path);
        emit batteryChanged(path, -1);
        // 只有“我们自己这侧断开”才需要清 BlueZ 侧 conn；device-gone/reset/replaced 由 BlueZ 处理。
        if (reason == QStringLiteral("eof") || reason == QStringLiteral("io")
            || reason == QStringLiteral("oversize")) {
            requestDisconnectProfile(path);
            scheduleNextAttemptIfAllowed(path, "通道断开");
        }
    };
    armTimer();
}

void HfpBattery::RequestDisconnection(const QDBusObjectPath& device) {
    const QString path = device.path();
    if (auto* connection = mConnections.take(path)) {
        connection->stop(QStringLiteral("requested"));
    }
    emit batteryChanged(path, -1);
    scheduleNextAttemptIfAllowed(path, "BlueZ RequestDisconnection");
}

QString HfpBattery::diagnosticsSummary() const {
    return QStringLiteral(
               "hfp: profile=%1 registered=%2 links=%3 devices=%4 known=%5 pending=%6 "
               "sessions=%7 attemptTokens=%8 profileAttempts=%9 newConnections=%10 rejects=%11 radioBusy=%12"
    )
        .arg(mRegistered ? QStringLiteral("registered")
                        : (mRegisterPending ? QStringLiteral("pending") : QStringLiteral("idle")))
        .arg(mRegistered ? 1 : 0)
        .arg(mConnections.size())
        .arg(mDevices.size())
        .arg(mKnown.size())
        .arg(mPending.size())
        .arg(mSessions.size())
        .arg(mAttemptTokens.size())
        .arg(mProfileAttempts)
        .arg(mNewConnections)
        .arg(mRejects)
        .arg(bluetooth::activity().radioBusy.load() ? 1 : 0);
}

QString HfpBattery::diagnosticsFor(const QString& device) const {
    const QString mac = macFromPath(device);
    const Session session   = mSessions.value(device);
    const qint64  now       = nowMs();
    qint64        retryIn   = -1;
    if (mDue.contains(device)) retryIn = std::max<qint64>(0, mDue.value(device) - now);
    return QStringLiteral(
               "hfp[%1]: link=%2 pending=%3 attempted=%4 sessionAttempts=%5/%6 nextRetryIn=%7s "
               "profileAttempts=%8 newConnections=%9 failures=%10 lastError=%11"
    )
        .arg(mac)
        .arg(mConnections.contains(device) ? 1 : 0)
        .arg(mPending.contains(device) ? 1 : 0)
        .arg(mAttempted.contains(device) ? 1 : 0)
        .arg(session.attempts)
        .arg(kSessionMaxAttempts)
        .arg(retryIn >= 0 ? QString::number(retryIn / 1000) : QStringLiteral("-"))
        .arg(mProfileAttempts)
        .arg(mNewConnections)
        .arg(mFailures.value(device))
        .arg(mLastError.value(device, QStringLiteral("-")));
}

} // namespace mod
