#pragma once

#include "shell/ShellCommandPolicy.h"

#include <QJsonObject>
#include <QMap>
#include <QObject>
#include <QProcess>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVector>
#include <functional>
#include <nlohmann/json.hpp>

namespace mod::chatbot {

using ShellJson = nlohmann::json;

enum class ShellEnqueueAction {
    Start,
    Queue,
    RejectFull,
    DropStale,
};

struct ShellToolConfig {
    mod::shell::ToolMode mode          = mod::shell::ToolMode::Off;
    int                  timeoutMs     = 10000;
    int                  maxOutput     = 4096;
    int                  maxConcurrent = 2;
    int                  queueLimit    = 8;
    QStringList          blocklist;

    bool enabled() const { return mode != mod::shell::ToolMode::Off; }
};

struct PendingShellExec {
    QString toolCallId;
    QString command;
};

struct QueuedShellExec {
    QString toolCallId;
    QString command;
    QString sessionId;
    QString batchId;
    int     requestSeq = 0;
    bool    automatic  = false;
};

struct ActiveShellExec {
    QString   toolCallId;
    QString   command;
    QString   sessionId;
    QString   batchId;
    int       requestSeq = 0;
    bool      automatic  = false;
    int       timeoutMs  = 0;
    QProcess* process    = nullptr;
    QTimer*   timer      = nullptr;
    // 边读边截断的原始 UTF-8 字节缓冲；仅在收尾时解码，避免截断或跨包拆开多字节字符。
    QByteArray stdoutRaw;
    QByteArray stderrRaw;
    int        stdoutBytes     = 0;
    int        stderrBytes     = 0;
    bool       stdoutTruncated = false;
    bool       stderrTruncated = false;
};

// Pure helpers (host-testable without Qt Widgets or mod::Config).
ShellEnqueueAction decideShellEnqueue(
    bool isCurrent,
    int  activeCount,
    int  maxConcurrent,
    int  queueSize,
    int  queueLimit
);
void appendShellOutput(
    QString&          buffer,
    int&              storedBytes,
    bool&             truncated,
    int               cap,
    const QByteArray& chunk
);
int         clampShellTimeoutMs(int value);
int         clampShellMaxOutput(int value);
int         clampShellConcurrent(int value);
QStringList defaultShellBlocklist();
bool        shellJsonBool(const ShellJson& object, const char* key, bool fallback);
int         shellJsonInt(const ShellJson& object, const char* key, int fallback);
QString     formatShellResultText(
    const QString& stdoutBuf,
    bool           stdoutTruncated,
    const QString& stderrBuf,
    bool           stderrTruncated
);
ShellToolConfig loadShellToolConfig(const ShellJson& aiCfg, QString* failClosedReason = nullptr, QString* warning = nullptr);
void            writeShellToolConfig(ShellJson& aiCfg, const ShellToolConfig& config);
bool            applyShellToolConfigJson(
    const QJsonObject& obj,
    ShellToolConfig&   config,
    bool*              modeChanged = nullptr,
    QString*           warning     = nullptr
);
QString                  shellToolConfigToJson(const ShellToolConfig& config);
mod::shell::PolicyConfig buildShellPolicyConfig(const ShellToolConfig& config);
QString                  auditShellCommandJson(const QString& command, const ShellToolConfig& config);

class ShellToolExecutor final : public QObject {
    Q_OBJECT

public:
    using ProcessLauncher = std::function<
        bool(ActiveShellExec* exec, const QString& command, bool restricted, bool automatic, QString* errorReason)>;

    struct Callbacks {
        std::function<bool(const QueuedShellExec&)> isRequestCurrent;
        std::function<void(const QString& id, const QString& status, const QString& text, const QString& result)>
            updateTool;
        std::function<void(const QString& id, const QString& resultText)> submitToolResult;
        std::function<void(const QString& id, const QString& command)>    onPending;
        std::function<void(const QString& id, const QString& command)>    onStarted;
        std::function<void(const QString& id, bool ok, const QString& summary, const QString& result)>
            onFinished;
        std::function<void()>               onConfigChanged;
        std::function<void(const std::string&)> logInfo;
        std::function<void(const std::string&)> logWarn;
    };

    explicit ShellToolExecutor(QObject* parent = nullptr);
    ~ShellToolExecutor() override;

    void setCallbacks(Callbacks callbacks);
    void setProcessLauncher(ProcessLauncher launcher);

    // Config lifecycle
    void initFromAiConfig(const ShellJson& aiCfg);
    void writeToAiConfig(ShellJson& aiCfg) const;
    bool setMode(const QString& mode);
    void applyConfigJson(const QString& configJson);
    QString configJson() const;

    const ShellToolConfig&   config() const { return m_config; }
    mod::shell::ToolMode     mode() const { return m_config.mode; }
    bool                     enabled() const { return m_config.enabled(); }
    QString                  modeName() const { return QString::fromLatin1(mod::shell::toolModeName(m_config.mode)); }
    mod::shell::PolicyConfig policyConfig() const { return buildShellPolicyConfig(m_config); }
    QString                  auditCommand(const QString& command) const { return auditShellCommandJson(command, m_config); }

    // For host tests / direct config setup without JSON
    void setConfig(const ShellToolConfig& config) { m_config = config; }

    // Execution state & queue operations
    void addPending(const QString& toolCallId, const QString& command);
    bool approve(const QString& toolCallId, const QString& sessionId, const QString& batchId, int requestSeq);
    bool deny(const QString& toolCallId);
    void enqueue(const QueuedShellExec& request);
    void drainQueue();
    void finalize(
        const QString& toolCallId,
        const QString& resultText,
        bool           success,
        const QString& summary,
        int            exitCode
    );
    void cleanup(const QString& toolCallId);
    void abortPending(const QString& reason);
    void abortAll(const QString& reason);
    void abortAutomatic(const QString& reason);
    void clearAll();

    // Observers (used by ChatBot::isBusy / tests)
    int  pendingCount() const { return m_pending.size(); }
    int  queuedCount() const { return m_queued.size(); }
    int  activeCount() const { return m_active.size(); }
    bool hasPending() const { return !m_pending.isEmpty(); }
    bool hasQueued() const { return !m_queued.isEmpty(); }
    bool hasActive() const { return !m_active.isEmpty(); }

    // Exposed for custom ProcessLauncher implementations in host tests
    ActiveShellExec* activeExec(const QString& toolCallId) const { return m_active.value(toolCallId, nullptr); }
    void             appendStdout(const QString& toolCallId, const QByteArray& chunk);
    void             appendStderr(const QString& toolCallId, const QByteArray& chunk);

private:
    bool    isRequestCurrent(const QueuedShellExec& request) const;
    void    startProcess(const QueuedShellExec& request);
    bool    defaultLaunchProcess(
        ActiveShellExec* exec,
        const QString&   command,
        bool             restricted,
        bool             automatic,
        QString*         errorReason
    );
    void    wireProcessSignals(ActiveShellExec* exec);
    void    startTimeoutTimer(ActiveShellExec* exec);
    void    emitInfo(const std::string& msg) const;
    void    emitWarn(const std::string& msg) const;

    ShellToolConfig                m_config;
    QVector<PendingShellExec>      m_pending;
    QVector<QueuedShellExec>       m_queued;
    QMap<QString, ActiveShellExec*> m_active;
    Callbacks                      m_callbacks;
    ProcessLauncher                m_launcher;
};

} // namespace mod::chatbot
