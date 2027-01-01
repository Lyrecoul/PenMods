#include "chatbot/ShellToolExecutor.h"

#include "shell/ShellPrivileges.h"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcessEnvironment>
#include <QTemporaryDir>
#include <algorithm>
#include <csignal>
#include <sys/stat.h>
#include <unistd.h>

namespace mod::chatbot {

namespace {

class RestrictedShellProcess final : public QProcess {
public:
    using QProcess::QProcess;

protected:
    void setupChildProcess() override {
        if (!mod::shell::restrictShellPrivileges()) _exit(126);
    }
};

// Root-owned parent prevents an unprivileged command from replacing the workspace.
QString restrictedShellWorkspace() {
    static QTemporaryDir parent(QDir::tempPath() + "/penmods-ai-XXXXXX");
    static const QString work = [&]() -> QString {
        if (!parent.isValid()) return {};
        const QByteArray base    = QFile::encodeName(parent.path());
        const QString    path    = parent.path() + "/work";
        const QByteArray encoded = QFile::encodeName(path);
        if (chmod(base.constData(), 0711) != 0 || mkdir(encoded.constData(), 0700) != 0
            || chown(encoded.constData(), 65533, 65533) != 0)
            return {};
        return path;
    }();
    return work;
}

void appendShellOutputBytes(
    QByteArray&       buffer,
    int&              storedBytes,
    bool&             truncated,
    int               cap,
    const QByteArray& chunk
) {
    if (chunk.isEmpty()) return;
    if (storedBytes >= cap) {
        truncated = true;
        return;
    }
    const int remaining = cap - storedBytes;
    if (chunk.size() <= remaining) {
        buffer.append(chunk);
        storedBytes += chunk.size();
    } else {
        buffer.append(chunk.constData(), remaining);
        storedBytes += remaining;
        truncated = true;
    }
}

QString decodeUtf8Safe(const QByteArray& raw, bool truncated) {
    int len = raw.size();
    if (truncated && len > 0) {
        int i = len - 1;
        while (i >= 0 && (static_cast<unsigned char>(raw.at(i)) & 0xC0) == 0x80) --i;
        if (i >= 0) {
            const unsigned char lead   = static_cast<unsigned char>(raw.at(i));
            int                 needed = 1;
            if ((lead & 0xE0) == 0xC0) needed = 2;
            else if ((lead & 0xF0) == 0xE0) needed = 3;
            else if ((lead & 0xF8) == 0xF0) needed = 4;
            if (len - i < needed) len = i;
        }
    }
    return QString::fromUtf8(raw.constData(), len);
}

} // namespace

ShellEnqueueAction decideShellEnqueue(
    bool isCurrent,
    int  activeCount,
    int  maxConcurrent,
    int  queueSize,
    int  queueLimit
) {
    if (!isCurrent) return ShellEnqueueAction::DropStale;
    if (activeCount >= maxConcurrent) {
        if (queueSize >= queueLimit) return ShellEnqueueAction::RejectFull;
        return ShellEnqueueAction::Queue;
    }
    return ShellEnqueueAction::Start;
}

// 边读边截断：最多保留 cap 字节，其余读取后丢弃（QProcess 缓冲区仍会被 drain）。
void appendShellOutput(
    QString&          buffer,
    int&              storedBytes,
    bool&             truncated,
    int               cap,
    const QByteArray& chunk
) {
    if (chunk.isEmpty()) return;
    if (storedBytes >= cap) {
        truncated = true;
        return;
    }
    const int        remaining  = cap - storedBytes;
    const QByteArray part       = chunk.size() <= remaining ? chunk : chunk.left(remaining);
    buffer                     += QString::fromUtf8(part);
    storedBytes                += part.size();
    if (part.size() < chunk.size()) truncated = true;
}

int clampShellTimeoutMs(int value) {
    if (value <= 0) return 0;
    return std::min(value, 120 * 1000);
}

int clampShellMaxOutput(int value) {
    if (value <= 0) return 4096;
    return std::clamp(value, 256, 64 * 1024);
}

int clampShellConcurrent(int value) {
    if (value <= 0) return 2;
    return std::clamp(value, 1, 4);
}

QStringList defaultShellBlocklist() {
    return QStringList{
        "rm -rf /",
        "rm -rf /*",
        "mkfs",
        "dd if=",
        ":(){ :|:&",
        "> /dev/sd",
        "chmod -R 777 /",
        "shutdown",
        "reboot",
        "init 0",
        "init 6",
        "halt",
        "fdisk",
        "mount -o remount"
    };
}

// 配置读取 helper：缺失键、类型不匹配一律回退默认值；不使用 nlohmann 的 value()/at()
// （旧配置缺少某个节时，value() 会抛异常把整个进程 abort）。
bool shellJsonBool(const ShellJson& object, const char* key, bool fallback) {
    if (!object.is_object()) return fallback;
    const auto it = object.find(key);
    if (it == object.end()) return fallback;
    if (it->is_boolean()) return it->get<bool>();
    if (it->is_number()) return it->get<double>() != 0.0;
    if (it->is_string()) {
        const std::string value = it->get<std::string>();
        return value == "true" || value == "1";
    }
    return fallback;
}

int shellJsonInt(const ShellJson& object, const char* key, int fallback) {
    if (!object.is_object()) return fallback;
    const auto it = object.find(key);
    if (it == object.end()) return fallback;
    if (it->is_number_integer()) return it->get<int>();
    if (it->is_number_unsigned()) return static_cast<int>(it->get<unsigned>());
    if (it->is_number_float()) return static_cast<int>(it->get<double>());
    if (it->is_string()) {
        const std::string value = it->get<std::string>();
        try {
            return std::stoi(value);
        } catch (...) {
            return fallback;
        }
    }
    return fallback;
}

QString formatShellResultText(
    const QString& stdoutBuf,
    bool           stdoutTruncated,
    const QString& stderrBuf,
    bool           stderrTruncated
) {
    QString out;
    if (!stdoutBuf.isEmpty()) out += "stdout:\n" + stdoutBuf + "\n";
    if (stdoutTruncated) out += "... [stdout 输出已截断]\n";
    if (!stderrBuf.isEmpty()) out += "stderr:\n" + stderrBuf + "\n";
    if (stderrTruncated) out += "... [stderr 输出已截断]\n";
    return out;
}

ShellToolConfig loadShellToolConfig(const ShellJson& aiCfg, QString* failClosedReason, QString* warning) {
    if (failClosedReason) failClosedReason->clear();
    if (warning) warning->clear();

    ShellToolConfig cfg;
    cfg.blocklist = defaultShellBlocklist();

    if (!aiCfg.is_object()) {
        if (failClosedReason) {
            *failClosedReason = QStringLiteral("Shell tool 配置缺失（ai 节不存在或格式错误），已按 off 处理");
        }
        return cfg;
    }

    const auto sectionIt = aiCfg.find("shell_tool");
    if (sectionIt == aiCfg.end() || !sectionIt->is_object()) {
        if (failClosedReason) {
            *failClosedReason = QStringLiteral("Shell tool 配置缺失（旧配置没有 shell_tool 节），已按 off 处理");
        }
        return cfg;
    }

    const ShellJson& st = *sectionIt;

    // mode 优先；缺失/非法时按旧 enabled 推导：true -> confirm（绝不自动开启 automatic）。
    mod::shell::ToolMode mode     = mod::shell::ToolMode::Off;
    bool                 haveMode = false;
    const auto           modeIt   = st.find("mode");
    if (modeIt != st.end() && modeIt->is_string()) {
        haveMode = mod::shell::toolModeFromName(modeIt->get<std::string>(), mode);
        if (!haveMode && warning) {
            *warning = QStringLiteral("Shell tool mode 配置非法，按旧 enabled 兼容逻辑处理");
        }
    }
    if (!haveMode) {
        mode = shellJsonBool(st, "enabled", false) ? mod::shell::ToolMode::Confirm : mod::shell::ToolMode::Off;
    }

    cfg.mode          = mode;
    cfg.timeoutMs     = clampShellTimeoutMs(shellJsonInt(st, "timeout_ms", 10000));
    cfg.maxOutput     = clampShellMaxOutput(shellJsonInt(st, "max_output_bytes", 4096));
    cfg.maxConcurrent = clampShellConcurrent(shellJsonInt(st, "max_concurrent", 2));

    const auto blocklistIt = st.find("blocklist");
    if (blocklistIt != st.end() && blocklistIt->is_array()) {
        cfg.blocklist.clear();
        for (const auto& item : *blocklistIt) {
            if (item.is_string()) cfg.blocklist.append(QString::fromStdString(item.get<std::string>()));
        }
    }
    return cfg;
}

void writeShellToolConfig(ShellJson& aiCfg, const ShellToolConfig& config) {
    if (!aiCfg.is_object()) aiCfg = ShellJson::object();
    const auto sectionIt = aiCfg.find("shell_tool");
    if (sectionIt == aiCfg.end() || !sectionIt->is_object()) aiCfg["shell_tool"] = ShellJson::object();

    ShellJson& shell          = aiCfg["shell_tool"];
    shell["mode"]             = mod::shell::toolModeName(config.mode);
    shell["enabled"]          = config.enabled();
    shell["timeout_ms"]       = config.timeoutMs;
    shell["max_output_bytes"] = config.maxOutput;
    shell["max_concurrent"]   = config.maxConcurrent;
    ShellJson bl              = ShellJson::array();
    for (const auto& pattern : config.blocklist) bl.push_back(pattern.toStdString());
    shell["blocklist"] = bl;
}

bool applyShellToolConfigJson(
    const QJsonObject& obj,
    ShellToolConfig&   config,
    bool*              modeChanged,
    QString*           warning
) {
    if (warning) warning->clear();
    const mod::shell::ToolMode previous = config.mode;

    mod::shell::ToolMode newMode    = config.mode;
    bool                 modeParsed = false;
    if (obj.contains("mode") && obj["mode"].isString()) {
        modeParsed = mod::shell::toolModeFromName(obj["mode"].toString().toStdString(), newMode);
        if (!modeParsed && warning) {
            *warning = QStringLiteral("setShellToolConfig: 非法 mode %1，保持原模式").arg(obj["mode"].toString());
        }
    } else if (obj.contains("enabled") && obj["enabled"].isBool()) {
        // 旧版 QML 只提交 enabled：true 只映射到 confirm（安全回退）
        newMode    = obj["enabled"].toBool() ? mod::shell::ToolMode::Confirm : mod::shell::ToolMode::Off;
        modeParsed = true;
    }
    if (modeParsed) config.mode = newMode;

    if (obj.contains("timeout_ms")) config.timeoutMs = clampShellTimeoutMs(obj["timeout_ms"].toInt(10000));
    if (obj.contains("max_output_bytes")) config.maxOutput = clampShellMaxOutput(obj["max_output_bytes"].toInt(4096));
    if (obj.contains("max_concurrent")) config.maxConcurrent = clampShellConcurrent(obj["max_concurrent"].toInt(2));
    if (obj.contains("blocklist") && obj["blocklist"].isArray()) {
        config.blocklist.clear();
        for (const auto& v : obj["blocklist"].toArray()) config.blocklist.append(v.toString());
    }

    if (modeChanged) *modeChanged = (previous != config.mode);
    return true;
}

QString shellToolConfigToJson(const ShellToolConfig& config) {
    ShellJson obj;
    obj["mode"]             = mod::shell::toolModeName(config.mode);
    obj["enabled"]          = config.enabled();
    obj["timeout_ms"]       = config.timeoutMs;
    obj["max_output_bytes"] = config.maxOutput;
    obj["max_concurrent"]   = config.maxConcurrent;
    obj["policy_version"]   = mod::shell::policyVersion();
    ShellJson bl            = ShellJson::array();
    for (const auto& pattern : config.blocklist) bl.push_back(pattern.toStdString());
    obj["blocklist"]             = bl;
    ShellJson automaticAllowlist = ShellJson::array();
    for (const auto& name : mod::shell::automaticAllowedCommands()) automaticAllowlist.push_back(name);
    obj["automatic_allowlist"] = automaticAllowlist;
    return QString::fromStdString(obj.dump(2));
}

mod::shell::PolicyConfig buildShellPolicyConfig(const ShellToolConfig& config) {
    mod::shell::PolicyConfig policy;
    policy.mode = config.mode;
    policy.blocklist.reserve(static_cast<std::size_t>(config.blocklist.size()));
    for (const auto& pattern : config.blocklist) policy.blocklist.push_back(pattern.toStdString());
    return policy;
}

QString auditShellCommandJson(const QString& command, const ShellToolConfig& config) {
    const mod::shell::AuditReport report   = mod::shell::auditCommand(command.toStdString());
    const mod::shell::Decision    decision = mod::shell::evaluateCommand(command.toStdString(), buildShellPolicyConfig(config));

    auto toJsonArray = [](const std::vector<std::string>& values) {
        QJsonArray array;
        for (const auto& value : values) array.append(QString::fromStdString(value));
        return array;
    };

    QJsonObject obj;
    obj["policyVersion"] = QString::fromLatin1(mod::shell::policyVersion());
    obj["mode"]          = QString::fromLatin1(mod::shell::toolModeName(config.mode));
    obj["ok"]            = report.ok;
    obj["error"]         = QString::fromStdString(report.error);
    obj["summary"]       = QString::fromStdString(report.summary);
    obj["allowed"]       = decision.allowed;
    obj["needsConfirm"]  = decision.needsConfirm;
    obj["decisionCode"]  = QString::fromLatin1(mod::shell::decisionCodeName(decision.code));
    obj["reason"]        = QString::fromStdString(decision.reason);
    obj["commands"]      = toJsonArray(report.commands);
    obj["warnings"]      = toJsonArray(report.warnings);
    obj["features"]      = toJsonArray(report.features);
    return QString::fromUtf8(QJsonDocument(obj).toJson(QJsonDocument::Compact));
}

ShellToolExecutor::ShellToolExecutor(QObject* parent) : QObject(parent) {
    m_config.blocklist = defaultShellBlocklist();
}

ShellToolExecutor::~ShellToolExecutor() { clearAll(); }

void ShellToolExecutor::setCallbacks(Callbacks callbacks) { m_callbacks = std::move(callbacks); }

void ShellToolExecutor::setProcessLauncher(ProcessLauncher launcher) { m_launcher = std::move(launcher); }

void ShellToolExecutor::initFromAiConfig(const ShellJson& aiCfg) {
    const mod::shell::ToolMode previousMode = m_config.mode;
    QString                    failClosedReason;
    QString                    warning;
    ShellToolConfig            loaded = loadShellToolConfig(aiCfg, &failClosedReason, &warning);

    if (!failClosedReason.isEmpty()) {
        m_config = loaded;
        if (previousMode != mod::shell::ToolMode::Off) abortAll(failClosedReason);
        if (m_callbacks.onConfigChanged) m_callbacks.onConfigChanged();
        emitWarn(failClosedReason.toStdString());
        return;
    }
    if (!warning.isEmpty()) emitWarn(warning.toStdString());

    m_config = loaded;
    if (previousMode != m_config.mode) {
        if (m_config.mode == mod::shell::ToolMode::Off) {
            abortAll(QStringLiteral("Shell 工具已关闭，本次执行已取消"));
        } else {
            abortAll(QStringLiteral("Shell 模式已切换，本次执行已取消"));
        }
    }

    if (m_callbacks.onConfigChanged) m_callbacks.onConfigChanged();
    emitInfo(
        "Shell tool 配置已加载, mode=" + std::string(mod::shell::toolModeName(m_config.mode))
        + ", timeout=" + std::to_string(m_config.timeoutMs) + "ms"
        + ", max_output=" + std::to_string(m_config.maxOutput) + "B"
        + ", max_concurrent=" + std::to_string(m_config.maxConcurrent)
        + ", blocklist=" + std::to_string(m_config.blocklist.size()) + " 条"
    );
}

void ShellToolExecutor::writeToAiConfig(ShellJson& aiCfg) const { writeShellToolConfig(aiCfg, m_config); }

bool ShellToolExecutor::setMode(const QString& mode) {
    mod::shell::ToolMode parsed = mod::shell::ToolMode::Off;
    if (!mod::shell::toolModeFromName(mode.toStdString(), parsed)) {
        emitWarn("setShellMode: 非法模式 " + mode.toStdString() + "，已忽略");
        return false;
    }
    const mod::shell::ToolMode previous = m_config.mode;
    if (previous == parsed) return false;

    m_config.mode = parsed;
    if (parsed == mod::shell::ToolMode::Off) {
        abortAll(QStringLiteral("Shell 工具已关闭，本次执行已取消"));
    } else {
        abortAll(QStringLiteral("Shell 模式已切换，本次执行已取消"));
    }
    if (m_callbacks.onConfigChanged) m_callbacks.onConfigChanged();
    emitInfo(
        "Shell mode 已切换: " + std::string(mod::shell::toolModeName(previous)) + " -> "
        + std::string(mod::shell::toolModeName(parsed))
    );
    return true;
}

void ShellToolExecutor::applyConfigJson(const QString& configJson) {
    const QJsonDocument doc = QJsonDocument::fromJson(configJson.toUtf8());
    if (!doc.isObject()) return;

    bool    modeChanged = false;
    QString warning;
    applyShellToolConfigJson(doc.object(), m_config, &modeChanged, &warning);
    if (!warning.isEmpty()) emitWarn(warning.toStdString());

    if (modeChanged) {
        if (m_config.mode == mod::shell::ToolMode::Off) {
            abortAll(QStringLiteral("Shell 工具已关闭，本次执行已取消"));
        } else {
            abortAll(QStringLiteral("Shell 模式已切换，本次执行已取消"));
        }
    }
    if (m_callbacks.onConfigChanged) m_callbacks.onConfigChanged();
    emitInfo("Shell tool 配置已保存, mode=" + std::string(mod::shell::toolModeName(m_config.mode)));
}

QString ShellToolExecutor::configJson() const { return shellToolConfigToJson(m_config); }

void ShellToolExecutor::addPending(const QString& toolCallId, const QString& command) {
    m_pending.append({toolCallId, command});
    if (m_callbacks.onPending) m_callbacks.onPending(toolCallId, command);
}

bool ShellToolExecutor::approve(
    const QString& toolCallId,
    const QString& sessionId,
    const QString& batchId,
    int            requestSeq
) {
    for (int i = 0; i < m_pending.size(); ++i) {
        if (m_pending[i].toolCallId != toolCallId) continue;
        const PendingShellExec pending = m_pending.takeAt(i);
        QueuedShellExec        request;
        request.toolCallId = pending.toolCallId;
        request.command    = pending.command;
        request.sessionId  = sessionId;
        request.batchId    = batchId;
        request.requestSeq = requestSeq;
        request.automatic  = false;
        enqueue(request);
        return true;
    }
    emitWarn("approveShellCommand: toolCallId 未找到: " + toolCallId.toStdString());
    return false;
}

bool ShellToolExecutor::deny(const QString& toolCallId) {
    for (int i = 0; i < m_pending.size(); ++i) {
        if (m_pending[i].toolCallId != toolCallId) continue;
        const PendingShellExec pending = m_pending.takeAt(i);
        if (m_callbacks.updateTool) {
            m_callbacks.updateTool(toolCallId, QStringLiteral("cancelled"), QStringLiteral("用户拒绝执行"), pending.command);
        }
        if (m_callbacks.submitToolResult) {
            m_callbacks.submitToolResult(toolCallId, QStringLiteral("用户拒绝了该操作"));
        }
        if (m_callbacks.onFinished) {
            m_callbacks.onFinished(toolCallId, false, QStringLiteral("用户拒绝执行"), pending.command);
        }
        return true;
    }
    emitWarn("denyShellCommand: toolCallId 未找到: " + toolCallId.toStdString());
    return false;
}

bool ShellToolExecutor::isRequestCurrent(const QueuedShellExec& request) const {
    return !m_callbacks.isRequestCurrent || m_callbacks.isRequestCurrent(request);
}

void ShellToolExecutor::enqueue(const QueuedShellExec& request) {
    const ShellEnqueueAction action = decideShellEnqueue(
        isRequestCurrent(request),
        m_active.size(),
        m_config.maxConcurrent,
        m_queued.size(),
        m_config.queueLimit
    );
    switch (action) {
    case ShellEnqueueAction::DropStale:
        emitInfo("Shell 请求已过期，未入队 [" + request.toolCallId.toStdString() + "]");
        return;
    case ShellEnqueueAction::RejectFull: {
        const QString reason = QStringLiteral("Shell 并发/排队已满，命令未执行，请稍后重试");
        if (m_callbacks.updateTool) m_callbacks.updateTool(request.toolCallId, QStringLiteral("error"), reason, request.command);
        if (m_callbacks.submitToolResult) m_callbacks.submitToolResult(request.toolCallId, reason);
        if (m_callbacks.onFinished) m_callbacks.onFinished(request.toolCallId, false, reason, request.command);
        emitWarn("Shell 队列已满，拒绝 [" + request.toolCallId.toStdString() + "]");
        return;
    }
    case ShellEnqueueAction::Queue:
        m_queued.append(request);
        if (m_callbacks.updateTool) {
            m_callbacks.updateTool(
                request.toolCallId,
                QStringLiteral("pending"),
                QStringLiteral("等待执行（并发限制）：") + request.command,
                request.command
            );
        }
        emitInfo(
            "Shell 命令排队 [" + request.toolCallId.toStdString() + "], queue=" + std::to_string(m_queued.size())
        );
        return;
    case ShellEnqueueAction::Start:
        startProcess(request);
        return;
    }
}

void ShellToolExecutor::drainQueue() {
    while (m_active.size() < m_config.maxConcurrent && !m_queued.isEmpty()) {
        const QueuedShellExec request = m_queued.takeFirst();
        if (!isRequestCurrent(request)) {
            emitInfo("Shell 排队请求已过期，丢弃 [" + request.toolCallId.toStdString() + "]");
            continue;
        }
        startProcess(request);
    }
}

void ShellToolExecutor::startProcess(const QueuedShellExec& request) {
    if (!isRequestCurrent(request)) {
        emitInfo("Shell 请求已过期，未启动 [" + request.toolCallId.toStdString() + "]");
        return;
    }

    auto* exec       = new ActiveShellExec;
    exec->toolCallId = request.toolCallId;
    exec->command    = request.command;
    exec->sessionId  = request.sessionId;
    exec->batchId    = request.batchId;
    exec->requestSeq = request.requestSeq;
    exec->automatic  = request.automatic;
    // automatic 不得跳过超时：即使配置 timeout_ms=0，也给一个硬上限。
    exec->timeoutMs       = m_config.timeoutMs > 0 ? m_config.timeoutMs : (request.automatic ? 10000 : 0);
    const bool restricted = m_config.mode == mod::shell::ToolMode::Restricted;

    m_active.insert(request.toolCallId, exec);
    if (m_callbacks.onStarted) m_callbacks.onStarted(request.toolCallId, request.command);

    QString errorReason;
    const bool launched = m_launcher
        ? m_launcher(exec, request.command, restricted, request.automatic, &errorReason)
        : defaultLaunchProcess(exec, request.command, restricted, request.automatic, &errorReason);

    if (!launched) {
        m_active.take(request.toolCallId);
        if (exec->process) exec->process->deleteLater();
        delete exec;
        const QString reason = errorReason.isEmpty() ? QStringLiteral("受限工作目录创建失败，命令未执行") : errorReason;
        if (m_callbacks.submitToolResult) m_callbacks.submitToolResult(request.toolCallId, reason);
        if (m_callbacks.onFinished) m_callbacks.onFinished(request.toolCallId, false, reason, request.command);
        drainQueue();
        return;
    }

    startTimeoutTimer(exec);
}

bool ShellToolExecutor::defaultLaunchProcess(
    ActiveShellExec* exec,
    const QString&   command,
    bool             restricted,
    bool             automatic,
    QString*         errorReason
) {
    exec->process = restricted ? new RestrictedShellProcess(this) : new QProcess(this);
    if (restricted) {
        const QString workspace = restrictedShellWorkspace();
        if (workspace.isEmpty()) {
            if (errorReason) *errorReason = QStringLiteral("受限工作目录创建失败，命令未执行");
            return false;
        }
        exec->process->setWorkingDirectory(workspace);
    }

    // 用 setsid 让 /bin/sh 成为新进程组组长：超时/取消时可整组 kill，避免只杀 sh 留下 curl。
    // Qt 5.15 没有 setChildProcessModifier，设备有 busybox setsid（/usr/bin/setsid）。
    const bool useSetsid = QFile::exists(QStringLiteral("/usr/bin/setsid"));
    if (useSetsid) {
        exec->process->setProgram(QStringLiteral("/usr/bin/setsid"));
        exec->process->setArguments({QStringLiteral("/bin/sh"), QStringLiteral("-c"), command});
    } else {
        exec->process->setProgram(QStringLiteral("/bin/sh"));
        exec->process->setArguments({QStringLiteral("-c"), command});
    }
    exec->process->setProcessChannelMode(QProcess::SeparateChannels);

    // 所有免确认模式使用最小环境，避免继承代理/LD_*/ENV；confirm 继承环境。
    if (automatic) {
        QProcessEnvironment env;
        env.insert(QStringLiteral("PATH"), QStringLiteral("/usr/bin:/bin:/sbin:/usr/sbin"));
        env.insert(QStringLiteral("HOME"), restricted ? restrictedShellWorkspace() : QStringLiteral("/nonexistent"));
        env.insert(QStringLiteral("CURL_HOME"), QStringLiteral("/nonexistent"));
        env.insert(QStringLiteral("TMPDIR"), QStringLiteral("/tmp"));
        env.insert(QStringLiteral("LC_ALL"), QStringLiteral("C"));
        env.insert(QStringLiteral("LANG"), QStringLiteral("C"));
        env.insert(QStringLiteral("SHELL"), QStringLiteral("/bin/sh"));
        exec->process->setProcessEnvironment(env);
    }

    wireProcessSignals(exec);
    emitInfo(
        "Shell 命令启动 [" + exec->toolCallId.toStdString() + "], automatic="
        + (automatic ? "true" : "false") + ", setsid=" + (useSetsid ? "true" : "false")
    );
    exec->process->start();
    return true;
}

void ShellToolExecutor::wireProcessSignals(ActiveShellExec* exec) {
    const QString id = exec->toolCallId;
    connect(exec->process, &QProcess::readyReadStandardOutput, this, [this, id]() {
        auto* e = m_active.value(id);
        if (!e || !e->process) return;
        appendStdout(id, e->process->readAllStandardOutput());
    });
    connect(exec->process, &QProcess::readyReadStandardError, this, [this, id]() {
        auto* e = m_active.value(id);
        if (!e || !e->process) return;
        appendStderr(id, e->process->readAllStandardError());
    });
    connect(
        exec->process,
        QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
        this,
        [this, id](int exitCode, QProcess::ExitStatus status) {
            auto* e = m_active.value(id);
            if (!e) return;
            if (e->process) {
                appendStdout(id, e->process->readAllStandardOutput());
                appendStderr(id, e->process->readAllStandardError());
            }
            const bool crashed = (status != QProcess::NormalExit);
            const bool success = (exitCode == 0 && !crashed);
            QString    resultText;
            resultText += QStringLiteral("Exit code: %1\n").arg(exitCode);
            if (crashed) resultText += QStringLiteral("（进程崩溃）\n");
            resultText += formatShellResultText(
                decodeUtf8Safe(e->stdoutRaw, e->stdoutTruncated),
                e->stdoutTruncated,
                decodeUtf8Safe(e->stderrRaw, e->stderrTruncated),
                e->stderrTruncated
            );
            const QString summary  = success
                ? QStringLiteral("执行成功")
                : crashed ? QStringLiteral("进程崩溃")
                          : QStringLiteral("退出码: %1").arg(exitCode);
            finalize(id, resultText, success, summary, exitCode);
        }
    );
    connect(exec->process, &QProcess::errorOccurred, this, [this, id](QProcess::ProcessError err) {
        if (err != QProcess::FailedToStart) return;
        auto* e = m_active.value(id);
        if (!e) return;
        finalize(id, QStringLiteral("命令启动失败，请检查命令是否正确。"), false, QStringLiteral("启动失败"), -1);
    });
}

void ShellToolExecutor::startTimeoutTimer(ActiveShellExec* exec) {
    if (exec->timeoutMs <= 0) return;
    const QString id = exec->toolCallId;
    exec->timer      = new QTimer(this);
    exec->timer->setSingleShot(true);
    connect(exec->timer, &QTimer::timeout, this, [this, id]() {
        auto* e = m_active.value(id);
        if (!e) return;
        emitWarn("Shell 命令超时 [" + id.toStdString() + "]: " + e->command.toStdString());
        QString resultText  = QStringLiteral("命令超时（%1ms）。\n").arg(e->timeoutMs);
        resultText         += formatShellResultText(
            decodeUtf8Safe(e->stdoutRaw, e->stdoutTruncated),
            e->stdoutTruncated,
            decodeUtf8Safe(e->stderrRaw, e->stderrTruncated),
            e->stderrTruncated
        );
        finalize(id, resultText, false, QStringLiteral("执行超时"), -1);
    });
    exec->timer->start(exec->timeoutMs);
}

void ShellToolExecutor::appendStdout(const QString& toolCallId, const QByteArray& chunk) {
    auto* e = m_active.value(toolCallId);
    if (!e) return;
    appendShellOutputBytes(e->stdoutRaw, e->stdoutBytes, e->stdoutTruncated, m_config.maxOutput, chunk);
}

void ShellToolExecutor::appendStderr(const QString& toolCallId, const QByteArray& chunk) {
    auto* e = m_active.value(toolCallId);
    if (!e) return;
    const int cap = std::max(512, m_config.maxOutput / 2);
    appendShellOutputBytes(e->stderrRaw, e->stderrBytes, e->stderrTruncated, cap, chunk);
}

void ShellToolExecutor::finalize(
    const QString& toolCallId,
    const QString& resultText,
    bool           success,
    const QString& summary,
    int            exitCode
) {
    auto* e = m_active.value(toolCallId);
    if (!e) return;

    QueuedShellExec request;
    request.toolCallId = e->toolCallId;
    request.command    = e->command;
    request.sessionId  = e->sessionId;
    request.batchId    = e->batchId;
    request.requestSeq = e->requestSeq;
    request.automatic  = e->automatic;

    cleanup(toolCallId);

    if (isRequestCurrent(request)) {
        if (m_callbacks.submitToolResult) m_callbacks.submitToolResult(toolCallId, resultText);
        if (m_callbacks.onFinished) m_callbacks.onFinished(toolCallId, success, summary, resultText);
        emitInfo(
            "Shell 命令完成 [" + request.command.toStdString() + "], exitCode=" + std::to_string(exitCode)
            + ", success=" + (success ? "true" : "false")
        );
    } else {
        // 取消/切会话/请求过期：绝不把结果提交给模型。
        emitInfo("Shell 结果因取消/会话切换/请求过期被丢弃 [" + toolCallId.toStdString() + "]");
    }

    drainQueue();
}

void ShellToolExecutor::cleanup(const QString& toolCallId) {
    auto* e = m_active.take(toolCallId);
    if (!e) return;

    if (e->timer) {
        e->timer->stop();
        e->timer->deleteLater();
    }

    if (e->process) {
        QProcess*    proc = e->process;
        const qint64 pid  = proc->processId();
        proc->disconnect(this);
        if (proc->state() != QProcess::NotRunning) {
            // setsid 包装后 sh 是进程组组长：整组 kill，并异步回收避免阻塞 UI 线程。
            if (pid > 0) ::kill(static_cast<pid_t>(-pid), SIGKILL);
            proc->kill();
            connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), proc, &QObject::deleteLater);
            QTimer::singleShot(2000, proc, &QObject::deleteLater);
        } else {
            proc->deleteLater();
        }
    }

    delete e;
}

void ShellToolExecutor::abortPending(const QString& reason) {
    const auto activeKeys = m_active.keys();
    for (const auto& key : activeKeys) cleanup(key);

    while (!m_pending.isEmpty()) {
        const PendingShellExec pending = m_pending.takeFirst();
        if (m_callbacks.onFinished) m_callbacks.onFinished(pending.toolCallId, false, reason, pending.command);
    }

    while (!m_queued.isEmpty()) {
        const QueuedShellExec request = m_queued.takeFirst();
        if (m_callbacks.onFinished) m_callbacks.onFinished(request.toolCallId, false, reason, request.command);
    }
}

void ShellToolExecutor::abortAll(const QString& reason) {
    const auto activeKeys = m_active.keys();
    for (const auto& key : activeKeys) {
        auto* e = m_active.value(key);
        if (!e) continue;
        const QString command = e->command;
        cleanup(key);
        if (m_callbacks.updateTool) m_callbacks.updateTool(key, QStringLiteral("cancelled"), reason, command);
        if (m_callbacks.submitToolResult) m_callbacks.submitToolResult(key, reason);
        if (m_callbacks.onFinished) m_callbacks.onFinished(key, false, reason, command);
    }

    while (!m_pending.isEmpty()) {
        const PendingShellExec pending = m_pending.takeFirst();
        if (m_callbacks.updateTool) {
            m_callbacks.updateTool(pending.toolCallId, QStringLiteral("cancelled"), reason, pending.command);
        }
        if (m_callbacks.submitToolResult) m_callbacks.submitToolResult(pending.toolCallId, reason);
        if (m_callbacks.onFinished) m_callbacks.onFinished(pending.toolCallId, false, reason, pending.command);
    }

    while (!m_queued.isEmpty()) {
        const QueuedShellExec request = m_queued.takeFirst();
        if (m_callbacks.updateTool) {
            m_callbacks.updateTool(request.toolCallId, QStringLiteral("cancelled"), reason, request.command);
        }
        if (m_callbacks.submitToolResult) m_callbacks.submitToolResult(request.toolCallId, reason);
        if (m_callbacks.onFinished) m_callbacks.onFinished(request.toolCallId, false, reason, request.command);
    }
}

void ShellToolExecutor::abortAutomatic(const QString& reason) {
    const auto activeKeys = m_active.keys();
    for (const auto& key : activeKeys) {
        auto* e = m_active.value(key);
        if (!e || !e->automatic) continue;
        const QString command = e->command;
        cleanup(key);
        if (m_callbacks.updateTool) m_callbacks.updateTool(key, QStringLiteral("cancelled"), reason, command);
        if (m_callbacks.submitToolResult) m_callbacks.submitToolResult(key, reason);
        if (m_callbacks.onFinished) m_callbacks.onFinished(key, false, reason, command);
    }

    for (int i = m_queued.size() - 1; i >= 0; --i) {
        if (!m_queued[i].automatic) continue;
        const QueuedShellExec request = m_queued.takeAt(i);
        if (m_callbacks.updateTool) {
            m_callbacks.updateTool(request.toolCallId, QStringLiteral("cancelled"), reason, request.command);
        }
        if (m_callbacks.submitToolResult) m_callbacks.submitToolResult(request.toolCallId, reason);
        if (m_callbacks.onFinished) m_callbacks.onFinished(request.toolCallId, false, reason, request.command);
    }

    // 取消 automatic 的运行中命令后腾出了并发槽位：继续启动仍有效的 confirm 排队请求。
    drainQueue();
}

void ShellToolExecutor::clearAll() {
    m_pending.clear();
    m_queued.clear();
    const auto activeKeys = m_active.keys();
    for (const auto& key : activeKeys) cleanup(key);
}

void ShellToolExecutor::emitInfo(const std::string& msg) const {
    if (m_callbacks.logInfo) m_callbacks.logInfo(msg);
}

void ShellToolExecutor::emitWarn(const std::string& msg) const {
    if (m_callbacks.logWarn) m_callbacks.logWarn(msg);
}

} // namespace mod::chatbot
