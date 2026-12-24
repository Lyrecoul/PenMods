// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "chatbot/Backend.h"

#include "chatbot/AttachmentManager.h"
#include "chatbot/AttachmentPipeline.h"
#include "chatbot/AutoTitleService.h"
#include "chatbot/BalanceClient.h"
#include "chatbot/ContextCompactor.h"
#include "chatbot/HttpRequestRunner.h"
#include "chatbot/MarkdownParser.h"
#include "chatbot/MathServerRuntime.h"
#include "chatbot/ModelCatalog.h"
#include "chatbot/ModelConfig.h"
#include "chatbot/PdfAttachmentResolver.h"
#include "chatbot/PromptCatalog.h"
#include "chatbot/RequestBuilder.h"
#include "chatbot/SessionManager.h"
#include "chatbot/StreamSession.h"
#include "chatbot/UsageTracker.h"
#include "chatbot/VisionProxyClient.h"
#include "chatbot/WebSearchService.h"
#include "common/Event.h"
#include "common/Utils.h"
#include "common/service/Logger.h"
#include "common/util/System.h"
#include "mod/Config.h"
#include "shell/ShellCommandPolicy.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutexLocker>
#include <QNetworkReply>
#include <QPointer>
#include <QQmlContext>
#include <QRunnable>
#include <QTextDocument>
#include <QTextStream>
#include <QTimer>
#include <QUrl>
#include <QUuid>

#include <algorithm>
#include <exception>
#include <type_traits>
#include <utility>

namespace mod::chatbot {
namespace {

template <typename Function>
class MarkdownTask final : public QRunnable {
public:
    explicit MarkdownTask(Function function) : m_function(std::move(function)) {}

    void run() override { m_function(); }

private:
    Function m_function;
};

template <typename Function>
QRunnable* makeMarkdownTask(Function&& function) {
    using Task = MarkdownTask<std::decay_t<Function>>;
    return new Task(std::forward<Function>(function));
}

} // namespace

// -----------------------------------------------------------------------
// Markdown → HTML
// -----------------------------------------------------------------------

QString ChatBot::markdownToHtml(const QString& markdown) {
    QTextDocument doc;
    QFont         defaultFont;
    defaultFont.setPixelSize(12);
    defaultFont.setFamily("OPPOSans, OPPOSans M, Microsoft YaHei, SimSun, Arial");
    doc.setDefaultFont(defaultFont);
    doc.setDefaultStyleSheet("body { line-height: 1; }");
    doc.setMarkdown(markdown);
    return doc.toHtml();
}

QVariantMap ChatBot::getApiCacheStats() const { return m_usageTracker.apiCacheStats(); }

void ChatBot::resetApiCacheStats() {
    m_usageTracker.resetApiCacheStats();
    emit apiCacheStatsChanged();
}

QVariantMap ChatBot::getUsageStats() const {
    return m_usageTracker.usageStats(m_sessionManager.currentSessionId(), m_maxContextSize);
}

void ChatBot::invalidateBalance() { m_balanceClient.invalidate(this); }

void ChatBot::refreshBalance() { m_balanceClient.refresh(this); }

void ChatBot::noteFirstToken() { m_usageTracker.noteFirstToken(); }

void ChatBot::stageApiUsage(const QJsonObject& usage) { m_usageTracker.stage(usage); }

void ChatBot::commitApiUsage() {
    const QString currentId      = m_sessionManager.currentSessionId();
    const QString usageSessionId = m_responseSessionId.isEmpty() ? currentId : m_responseSessionId;
    const auto    committed      = m_usageTracker.commit(usageSessionId);
    if (committed.sessionUpdated && usageSessionId == currentId) emit usageStatsChanged();
    if (!committed.cacheUpdated) return;
    info(
        "API 缓存: 本次 {}/{} tokens ({:.1f}%), 累计 {}/{} ({:.1f}%), 样本 {}",
        committed.cached,
        committed.input,
        committed.lastRate,
        committed.totalCached,
        committed.totalInput,
        committed.totalRate,
        committed.sampleCount
    );
    emit apiCacheStatsChanged();
}

void ChatBot::parseMarkdownAsync(const QString& markdown, const QString& requestId, bool html) {
    if (requestId.isEmpty()) return;
    {
        QMutexLocker lock(&m_markdownRequestsMutex);
        m_markdownRequests.insert(requestId);
    }

    QPointer<ChatBot> guard(this);
    m_markdownPool.start(
        makeMarkdownTask([guard, markdown, requestId, html]() {
            if (!guard) return;
            {
                QMutexLocker lock(&guard->m_markdownRequestsMutex);
                if (!guard->m_markdownRequests.contains(requestId)) return;
            }

            const QString blocksJson =
                html ? guard->markdownToHtml(markdown)
                     : QString::fromUtf8(QJsonDocument(MarkdownParser::parse(markdown)).toJson(QJsonDocument::Compact));
            if (!guard) return;
            {
                QMutexLocker lock(&guard->m_markdownRequestsMutex);
                if (!guard->m_markdownRequests.remove(requestId)) return;
            }
            QMetaObject::invokeMethod(
                guard.data(),
                [guard, requestId, blocksJson, html]() {
                    if (!guard) return;
                    if (html) emit guard->markdownHtmlParsed(requestId, blocksJson);
                    else emit guard->markdownParsed(requestId, blocksJson);
                },
                Qt::QueuedConnection
            );
        }),
        1
    );
}

void ChatBot::cancelMarkdownParse(const QString& requestId) {
    if (requestId.isEmpty()) return;
    QMutexLocker lock(&m_markdownRequestsMutex);
    m_markdownRequests.remove(requestId);
}

// -----------------------------------------------------------------------
// 构造函数
// -----------------------------------------------------------------------

ChatBot::ChatBot()
: Logger("ChatBot"),
  m_networkManager(new QNetworkAccessManager(this)),
  m_httpRunner(m_networkManager),
  m_apiKey(""),
  m_apiEndpoint("https://api.deepseek.com/v1/chat/completions"),
  m_model("deepseek-flash"),
  m_temperature(0.7),
  m_defaultPrompt("你是一个有用的助手，使用中文回复用户的问题。"),
  m_isStreaming(true),
  m_extraParams(json::object()),
  m_autoTitleService(&m_httpRunner),
  m_pdfResolver(&m_httpRunner),
  m_contextCompactor(&m_httpRunner),
  m_balanceClient(&m_httpRunner),
  m_webSearch(&m_httpRunner),
  m_visionProxy(&m_httpRunner) {
    m_markdownPool.setMaxThreadCount(1);
    m_markdownPool.setExpiryTimeout(10000);
    m_sessionSavePool.setMaxThreadCount(1);
    m_sessionSavePool.setExpiryTimeout(10000);
    m_saveTimer = new QTimer(this);
    m_saveTimer->setSingleShot(true);
    m_saveTimer->setInterval(800);
    connect(m_saveTimer, &QTimer::timeout, this, &ChatBot::flushSessions);
    connect(&Event::getInstance(), &Event::beforeUiInitialization, this, [this](QQuickView&, QQmlContext*) {
        connect(
            QCoreApplication::instance(),
            &QCoreApplication::aboutToQuit,
            this,
            &ChatBot::finishSessionSaves,
            Qt::UniqueConnection
        );
    });
    info("ChatBot 初始化完成");

    auto& config = mod::Config::getInstance();
    json  aiCfg  = config.read("ai");
    if (aiCfg.is_object()) {
        m_isStreaming            = aiCfg.value("streaming", true);
        const QString renderMode = QString::fromStdString(aiCfg.value("bubble_render_mode", std::string("full")));
        if (renderMode == "full" || renderMode == "basic" || renderMode == "plain") m_bubbleRenderMode = renderMode;
    }
    initAssistantPreferences();

    connect(&Event::getInstance(), &Event::beforeUiInitialization, [this](QQuickView& view, QQmlContext* context) {
        context->setContextProperty("chatbot", this);
    });

    initModels();
    initPrompts();
    wireToolCallbacks();
    initSearch();
    initShellTool();
    initMathRender();
    initSessions();
    connect(this, &ChatBot::messagesChanged, this, &ChatBot::toolStatesChanged);
    connect(this, &ChatBot::errorOccurred, this, [this](const QString& reason) {
        finishOutstandingTools("error", reason);
        persistPartialResponse();
    });
    connect(this, &ChatBot::webSearchStarted, this, [this](const QString& id, const QString& query) {
        updateTool(id, "running", "正在搜索：" + query);
    });
    connect(this, &ChatBot::shellCommandPending, this, [this](const QString& id, const QString& command) {
        updateTool(id, "pending", "请求执行：" + command, command);
    });
    connect(this, &ChatBot::shellCommandStarted, this, [this](const QString& id, const QString& command) {
        updateTool(id, "running", "正在执行：" + command, command);
    });
    connect(this, &ChatBot::webSearchFinished, this,
            [this](const QString& id, bool ok, const QString& summary, const QString& result) {
        updateTool(id, ok ? "done" : "error", (ok ? "搜索完成：" : "搜索失败：") + summary, result);
    });
    connect(this, &ChatBot::shellCommandFinished, this,
            [this](const QString& id, bool ok, const QString& summary, const QString& result) {
        updateTool(id, ok ? "done" : "error", (ok ? "执行完成：" : "执行失败：") + summary, result);
    });
}

ChatBot::~ChatBot() {
    cancelTitleRequest();
    invalidateBalance();
    finishSessionSaves();
    // 清理排队/待确认/正在执行的 shell 命令；进程组 kill 在 ShellToolExecutor::cleanup 中处理。
    m_shellExecutor.clearAll();
}

// -----------------------------------------------------------------------
// 配置重载
// -----------------------------------------------------------------------

void ChatBot::wireToolCallbacks() {
    WebSearchService::Callbacks searchCallbacks;
    searchCallbacks.isCancelled    = [this]() { return m_cancelled; };
    searchCallbacks.requestSeq     = [this]() { return m_requestSeq; };
    searchCallbacks.fallbackApiKey = [this]() { return m_apiKey; };
    searchCallbacks.submitToolResult =
        [this](const QString& toolCallId, const QString& toolName, const QString& result) {
            submitToolResultBatched(toolCallId, toolName, result);
        };
    searchCallbacks.onStarted = [this](const QString& toolCallId, const QString& query) {
        emit webSearchStarted(toolCallId, query);
        emit tavilySearchStarted(toolCallId, query);
    };
    searchCallbacks.onFinished =
        [this](const QString& toolCallId, bool ok, const QString& summary, const QString& resultText) {
            emit webSearchFinished(toolCallId, ok, summary, resultText);
            emit tavilySearchFinished(toolCallId, ok, summary, resultText);
        };
    searchCallbacks.logInfo = [this](const std::string& msg) { info("{}", msg); };
    searchCallbacks.logWarn = [this](const std::string& msg) { warn("{}", msg); };
    m_webSearch.setCallbacks(std::move(searchCallbacks));

    ShellToolExecutor::Callbacks shellCallbacks;
    shellCallbacks.isRequestCurrent = [this](const QueuedShellExec& request) {
        return isShellRequestCurrent(request);
    };
    shellCallbacks.updateTool = [this](
                                    const QString& id,
                                    const QString& status,
                                    const QString& text,
                                    const QString& result
                                ) { updateTool(id, status, text, result); };
    shellCallbacks.submitToolResult = [this](const QString& id, const QString& resultText) {
        submitToolResultBatched(id, "shell_exec", resultText);
    };
    shellCallbacks.onPending = [this](const QString& id, const QString& command) {
        emit shellCommandPending(id, command);
    };
    shellCallbacks.onStarted = [this](const QString& id, const QString& command) {
        emit shellCommandStarted(id, command);
    };
    shellCallbacks.onFinished = [this](const QString& id, bool ok, const QString& summary, const QString& result) {
        emit shellCommandFinished(id, ok, summary, result);
    };
    shellCallbacks.onConfigChanged = [this]() { emit shellToolConfigChanged(); };
    shellCallbacks.logInfo         = [this](const std::string& msg) { info("{}", msg); };
    shellCallbacks.logWarn         = [this](const std::string& msg) { warn("{}", msg); };
    m_shellExecutor.setCallbacks(std::move(shellCallbacks));

    PdfAttachmentResolver::Callbacks pdfCallbacks;
    pdfCallbacks.isCurrent = [this](int seq) { return seq == m_requestSeq && !m_cancelled; };
    pdfCallbacks.configMatches = [this](const PdfAttachmentResolver::RequestSpec& spec) {
        return spec.endpoint == m_apiEndpoint && spec.model == m_model && spec.protocol == m_apiProtocol
            && spec.apiKey == m_apiKey && spec.transport == pdfTransport();
    };
    pdfCallbacks.onToast    = [](const QString& text) { showToast(text.toStdString()); };
    pdfCallbacks.onError    = [this](const QString& err) { emit errorOccurred(err); };
    pdfCallbacks.onResolved = [this](const QJsonArray& messages, int seq, bool hasPdf) {
        postApiRequest(messages, seq, hasPdf);
    };
    m_pdfResolver.setCallbacks(std::move(pdfCallbacks));

    VisionProxyClient::Callbacks visionCallbacks;
    visionCallbacks.isCurrent   = [this](int seq) { return seq == m_requestSeq && !m_cancelled; };
    visionCallbacks.onToast     = [](const QString& text) { showToast(text.toStdString()); };
    visionCallbacks.onCompleted = [this](const QString& description) { emit proxyVisionCompleted(description); };
    visionCallbacks.onFinish    = [this](
                                   const QString&              message,
                                   const QVector<MessagePart>& nextParts,
                                   const QString&              effectiveMessage,
                                   const QString&              sessionId,
                                   const QVector<MessagePart>& localOnlyParts
                               ) { finishMediaMessage(message, nextParts, effectiveMessage, sessionId, localOnlyParts); };
    visionCallbacks.logInfo = [this](const std::string& msg) { info("{}", msg); };
    visionCallbacks.logWarn = [this](const std::string& msg) { warn("{}", msg); };
    m_visionProxy.setCallbacks(std::move(visionCallbacks));

    BalanceClient::Callbacks balanceCallbacks;
    balanceCallbacks.currentEndpoint = [this]() { return m_apiEndpoint; };
    balanceCallbacks.currentApiKey   = [this]() { return m_apiKey; };
    balanceCallbacks.onChanged       = [this]() { emit balanceChanged(); };
    balanceCallbacks.logDebug        = [this](const std::string& msg) { debug("{}", msg); };
    m_balanceClient.setCallbacks(std::move(balanceCallbacks));

    ContextCompactor::Callbacks compactorCallbacks;
    compactorCallbacks.currentState = [this](const QString& sessionId) {
        const auto* session = m_sessionManager.findSession(sessionId);
        return ContextCompactor::CurrentState{
            m_cancelled,
            m_requestSeq,
            m_sessionManager.currentSessionId(),
            session ? &session->messages : nullptr,
            m_apiEndpoint,
            m_apiKey,
            m_model,
            m_maxContextSize,
            usesResponsesApi(),
            m_isStreaming,
        };
    };
    compactorCallbacks.onSummaryCommitted = [this](const QString& sessionId, const ContextSummary& summary) {
        if (auto* session = m_sessionManager.findSession(sessionId)) {
            session->contextSummary = summary;
            saveSessions();
        }
    };
    compactorCallbacks.onReady =
        [this](const QJsonObject& body, int seq, bool restrictRedirect, bool nativeTitle, bool prefixRewritten) {
            if (prefixRewritten) m_prefixRewriteExpected = true;
            sendApiRequest(body, seq, restrictRedirect, nativeTitle);
        };
    compactorCallbacks.onToast = [](const QString& text) { showToast(text.toStdString()); };
    compactorCallbacks.onError = [this](const QString& err) { emit errorOccurred(err); };
    compactorCallbacks.logInfo = [this](const std::string& msg) { info("{}", msg); };
    m_contextCompactor.setCallbacks(std::move(compactorCallbacks));

    AutoTitleService::Callbacks titleCallbacks;
    titleCallbacks.readAutoTitleConfig        = [this]() { return autoTitleConfig(); };
    titleCallbacks.findModel                  = [this](const std::string& id) { return m_modelCatalog.findModel(id); };
    titleCallbacks.isCurrent                  = [this](int seq, const QString& sessionId) {
        return seq == m_requestSeq && sessionId == m_sessionManager.currentSessionId()
            && m_sessionManager.contains(sessionId);
    };
    titleCallbacks.isCancelled                = [this]() { return m_cancelled; };
    titleCallbacks.deepseekSessionTitleActive = [this]() { return getDeepseekSessionTitleActive(); };
    titleCallbacks.findSession                = [this](const QString& id) { return m_sessionManager.findSession(id); };
    titleCallbacks.saveSessions               = [this]() { saveSessions(); };
    titleCallbacks.onSessionsChanged          = [this]() { emit sessionsChanged(); };
    titleCallbacks.logInfo                    = [this](const std::string& msg) { info("{}", msg); };
    titleCallbacks.logWarn                    = [this](const std::string& msg) { warn("{}", msg); };
    titleCallbacks.logDebug                   = [this](const std::string& msg) { debug("{}", msg); };
    m_autoTitleService.setCallbacks(std::move(titleCallbacks));

    StreamSession::Callbacks streamCallbacks;
    streamCallbacks.isCancelled        = [this]() { return m_cancelled; };
    streamCallbacks.sanitizeAnswerText = [this](const QString& text) { return sanitizeAnswerText(text); };
    streamCallbacks.onFirstToken       = [this]() { noteFirstToken(); };
    streamCallbacks.onStreamChunk      = [this](const QString& text) { emit streamChunk(text); };
    streamCallbacks.onReasoningChunk   = [this](const QString& text) { emit reasoningChunk(text); };
    streamCallbacks.onStageUsage       = [this](const QJsonObject& usage) { stageApiUsage(usage); };
    streamCallbacks.onCommitUsage      = [this]() { commitApiUsage(); };
    streamCallbacks.onNativeTitle      = [this](const QString& title) { applyNativeSessionTitle(title); };
    streamCallbacks.onPrepareTool      = [this](int idx, const QJsonObject& call) { prepareTool(idx, call); };
    streamCallbacks.onUpdateServerTool = [this](const QJsonObject& item, const QString& st) {
        updateServerTool(item, st);
    };
    streamCallbacks.onToolCallProgress = [this](const QString& text, bool isComplete) {
        emit toolCallProgress(text, isComplete);
    };
    streamCallbacks.onPersistGeneratedImages = [this](const QJsonArray& output, QStringList* warnings) {
        return mod::chatbot::persistGeneratedImages(
            QFileInfo(sessionsFilePath()).absolutePath(),
            m_sessionManager.currentSessionId(),
            output,
            warnings
        );
    };
    streamCallbacks.onGeneratedImages = [this](const QVector<MessagePart>& images) {
        emit imageAttachmentsReceived(attachmentVariants(images));
    };
    streamCallbacks.onCommitAssistantMessage = [this](
                                                   const QString&              content,
                                                   const QString&              reasoning,
                                                   const QString&              toolCallsJson,
                                                   const QVector<MessagePart>& parts,
                                                   bool                        emitChanged
                                               ) {
        commitAssistantMessage(content, reasoning, toolCallsJson, parts, emitChanged);
    };
    streamCallbacks.onPersistPartialResponse = [this]() { persistPartialResponse(); };
    streamCallbacks.onDispatchToolCalls      = [this](const QString& tc) { dispatchToolCalls(tc); };
    streamCallbacks.onCompletedRound         = [this]() { completedRound(); };
    streamCallbacks.onMessageReceived        = [this](const QString& c, bool done) { emit messageReceived(c, done); };
    streamCallbacks.onMessagesChanged        = [this]() { emit messagesChanged(); };
    streamCallbacks.onFinishIncompleteTools  = [this]() { finishIncompleteStreamTools(); };
    streamCallbacks.hasToolStates            = [this]() { return m_toolTracker.hasStates(); };
    streamCallbacks.onError                  = [this](const QString& err) { emit errorOccurred(err); };
    streamCallbacks.onStreamEnd              = [this]() { emit streamEnd(); };
    streamCallbacks.logInfo                  = [this](const std::string& msg) { info("{}", msg); };
    streamCallbacks.logWarn                  = [this](const std::string& msg) { warn("{}", msg); };
    m_streamSession.setCallbacks(std::move(streamCallbacks));
}

void ChatBot::reloadConfig() {
    applyAiConfigReload();
    info("配置已重载");
    showToast("配置已重载");
}

// 仅重读 ai 配置并刷新内存状态；不创建任何新连接/单例，供 reloadConfig 与 resetService 复用。
void ChatBot::applyAiConfigReload() {
    cancelTitleRequest();
    auto& config = mod::Config::getInstance();
    config.reload();
    emit autoTitleSettingsChanged();

    json aiCfg = config.read("ai");
    if (aiCfg.is_object()) {
        bool old      = m_isStreaming;
        m_isStreaming = aiCfg.value("streaming", true);
        if (old != m_isStreaming) emit isStreamingChanged();

        const QString renderMode = QString::fromStdString(aiCfg.value("bubble_render_mode", std::string("full")));
        const QString normalizedMode =
            (renderMode == "full" || renderMode == "basic" || renderMode == "plain") ? renderMode : "full";
        if (m_bubbleRenderMode != normalizedMode) {
            m_bubbleRenderMode = normalizedMode;
            emit bubbleRenderModeChanged();
        }
    }
    initAssistantPreferences();

    initModels();
    initPrompts();
    initSearch();
    initShellTool();
    initMathRender();

    emit apiKeyChanged();
    emit apiEndpointChanged();
    emit modelChanged();
    emit temperatureChanged();
    emit defaultPromptChanged();
    emit modelsChanged();
    emit promptsChanged();
}

void ChatBot::sanitizeConfig() {
    mod::Config::getInstance().sanitize();
    applyAiConfigReload();
    info("配置已清洗");
    showToast("配置已清洗");
}

// -----------------------------------------------------------------------
// 助手偏好（工具开关 / 简洁模式 / reasoning effort）
// -----------------------------------------------------------------------

void ChatBot::initAssistantPreferences() {
    json aiCfg = mod::Config::getInstance().read("ai");
    if (!aiCfg.is_object()) aiCfg = json::object();
    // 缺 key 一律用默认值（旧配置没有这两项时保持原行为：工具开启、详细模式），
    // 不用 value() 以免配置节损坏时抛异常。
    bool toolsEnabled = true;
    const auto toolsIt = aiCfg.find("tools_enabled");
    if (toolsIt != aiCfg.end() && toolsIt->is_boolean()) toolsEnabled = toolsIt->get<bool>();
    bool compactMode = false;
    const auto compactIt = aiCfg.find("compact_mode");
    if (compactIt != aiCfg.end() && compactIt->is_boolean()) compactMode = compactIt->get<bool>();

    if (m_toolsEnabled != toolsEnabled) {
        m_toolsEnabled = toolsEnabled;
        emit toolsEnabledChanged();
    }
    if (m_compactMode != compactMode) {
        m_compactMode = compactMode;
        emit compactModeChanged();
    }
}

void ChatBot::persistAssistantPreferences() {
    json aiCfg = mod::Config::getInstance().read("ai");
    if (!aiCfg.is_object()) aiCfg = json::object();
    // 只覆盖这两个 key，其余 ai 配置（模型/搜索/Shell 等）原样保留。
    aiCfg["tools_enabled"] = m_toolsEnabled;
    aiCfg["compact_mode"]  = m_compactMode;
    if (!mod::Config::getInstance().write("ai", aiCfg)) {
        warn("助手偏好写入失败（ai 配置节不可写），本次修改仅保留在内存中");
    }
}

void ChatBot::setToolsEnabled(bool enabled) {
    if (m_toolsEnabled == enabled) return;
    m_toolsEnabled = enabled;
    persistAssistantPreferences();
    emit toolsEnabledChanged();
    info("工具调用总开关已{}（只影响后续请求，已有历史不变）", enabled ? "开启" : "关闭");
}

void ChatBot::setCompactMode(bool compact) {
    if (m_compactMode == compact) return;
    m_compactMode = compact;
    persistAssistantPreferences();
    emit compactModeChanged();
    info("对话展示模式已切换为{}", compact ? "简洁" : "详细");
}


// -----------------------------------------------------------------------
// 构建 API messages 数组
// -----------------------------------------------------------------------

QJsonArray ChatBot::buildApiMessages(
    const QVector<MessageData>& history,
    const QString&              userText,
    const QVector<MessagePart>& userParts
) {
    return mod::chatbot::buildApiMessages(
        history,
        m_defaultPrompt,
        {m_capVision, getCapAudio(), AttachmentManager::requestUrl},
        userText,
        userParts
    );
}

QJsonArray ChatBot::buildApiMessagesFromHistory() {
    return mod::chatbot::buildApiMessagesFromHistory(
        currentMessages(),
        m_defaultPrompt,
        {m_capVision, getCapAudio(), AttachmentManager::requestUrl}
    );
}

// -----------------------------------------------------------------------
// 会话辅助
// -----------------------------------------------------------------------

QVector<MessageData>&       ChatBot::currentMessages() { return m_sessionManager.currentMessages(); }
const QVector<MessageData>& ChatBot::currentMessages() const { return m_sessionManager.currentMessages(); }

void ChatBot::ensureCurrentSession() { m_sessionManager.ensureCurrentSession(); }

QString ChatBot::sessionsFilePath() {
    if (m_sessionsPath.isEmpty()) {
        m_sessionsPath =
            QString::fromStdString((mod::util::getStateDirectory() + "sessions.json").toStdString());
    }
    return m_sessionsPath;
}

// -----------------------------------------------------------------------
// 保存 sessions.json
// -----------------------------------------------------------------------

void ChatBot::saveSessions() {
    if (m_sessionManager.markDirtyAndTrackTimestamps()) emit sessionsChanged();
    // Before QCoreApplication exists, there is no timer dispatcher.
    if (!QCoreApplication::instance()) return;
    m_saveTimer->start();
}

void ChatBot::flushSessions() {
    m_saveTimer->stop();
    QMap<QString, SessionData> snapshot;
    QString                    activeId;
    if (!m_sessionManager.beginAsyncSave(&snapshot, &activeId)) return;
    // Qt containers are implicitly shared: no JSON conversion or history walk on the UI thread.
    const auto path = sessionsFilePath();
    m_sessionSavePool.start(new MarkdownTask([this, snapshot, activeId, path] {
        const bool ok = m_sessionManager.writeSnapshot(snapshot, activeId, path);
        QMetaObject::invokeMethod(
            this,
            [this, ok] {
                if (m_sessionManager.endAsyncSave(ok)) m_saveTimer->start();
            },
            Qt::QueuedConnection
        );
    }));
}

bool ChatBot::finishSessionSaves() {
    m_saveTimer->stop();
    m_sessionSavePool.waitForDone();
    // Completion callbacks need the event loop; shutdown drains synchronously instead.
    return m_sessionManager.writeCurrentSync(sessionsFilePath());
}

// -----------------------------------------------------------------------
// 加载 sessions.json
// -----------------------------------------------------------------------

void ChatBot::initSessions() {
    const SessionLoadReport report = m_sessionManager.load(sessionsFilePath());
    for (const QString& w : report.warnings) warn("{}", w.toStdString());

    if (!report.ok) {
        warn(
            "会话加载失败: {}{}",
            report.error.toStdString(),
            report.splitStore ? "，已暂停保存以保护原始记录" : "，使用默认配置"
        );
    } else {
        info("已加载 {} 个会话", report.sessionCount);
        for (const auto& large : report.largeSessions) {
            info(
                "会话 {}: 历史 {} 条（界面显示 {} 条对话），未受旧版 100 条上限影响",
                large.id.toStdString(),
                large.totalMessages,
                large.conversationMessages
            );
        }
        info("会话历史共 {} 条（保存/加载均不截断，压缩只改请求体）", report.totalHistory);
        if (report.retainedCount > 0)
            warn("有 {} 个会话文件没能完整加载，原文件已保留", report.retainedCount);
    }

    connect(&Event::getInstance(), &Event::beforeUiInitialization, this, [this](QQuickView&, QQmlContext*) {
        if (m_sessionManager.isDirty()) m_saveTimer->start();
    });
    if (report.historySanitized) saveSessions();
    // #21-3：后台预热当前会话历史图片的 data URL 缓存，避免首次请求在 UI 线程读大图。
    if (const auto* current = m_sessionManager.currentSession()) warmAttachmentCache(*current);
}

bool ChatBot::isAvailable() { return !m_apiKey.isEmpty(); }

// -----------------------------------------------------------------------
// sendMessage（纯文本，兼容旧接口）
// -----------------------------------------------------------------------

void ChatBot::sendMessage(const QString& message, const QString& fileRefs) {
    const QString media = convertLegacyFileRefsToMediaParts(fileRefs);
    if (!media.isEmpty()) {
        sendMessageWithMedia(message, media);
        return;
    }

    const QJsonArray apiMessages = buildApiMessages(currentMessages(), message);

    // 记录用户消息
    MessageData userMsg;
    userMsg.role    = "user";
    userMsg.content = message;
    currentMessages().append(userMsg);

    if (auto* session = m_sessionManager.currentSession()) {
        session->updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
    }
    saveSessions();
    emit messagesChanged();

    makeApiRequest(apiMessages);
}

// -----------------------------------------------------------------------
// #21-3 多附件：解析 / 校验 / 去重 / 清理
// -----------------------------------------------------------------------

int ChatBot::maxImageBytes() const { return static_cast<int>(AttachmentManager::kMaxImageBytes); }
int ChatBot::maxMediaJsonBytes() const { return static_cast<int>(AttachmentManager::kMaxMediaJsonBytes); }

// 引用文件的扩展名策略：白名单唯一来源在 C++（见 textAttachmentExtensionsList）。
QStringList ChatBot::textAttachmentExtensions() const { return textAttachmentExtensionsList(); }

bool ChatBot::attachmentExtensionAllowed(const QString& fileName) const {
    return isAttachmentExtensionAllowed(fileName, getCapPdf(), getFileParsingActive());
}

void ChatBot::pruneSessionAttachments(const QString& sessionId) {
    const auto* session = m_sessionManager.findSession(sessionId);
    if (!session) return;
    AttachmentManager::pruneSession(
        QFileInfo(sessionsFilePath()).absolutePath(),
        sessionId,
        referencedAttachmentPaths(*session)
    );
}

void ChatBot::warmAttachmentCache(const SessionData& session) {
    // 构造函数在 BeforeMain 里跑，此时还没有 QCoreApplication：QThreadPool::globalInstance()
    // 依赖 application 实例，提前 start() 会直接空指针崩溃（实测 0x00000010 段错误，
    // 且发生在启动期，会被启动器判为试用失败并回滚）。预热只是优化，跳过即可。
    if (QCoreApplication::instance() == nullptr) return;
    QVector<MessagePart> imageParts;
    for (const auto& msg : session.messages) {
        for (const auto& part : msg.parts) {
            if (part.type == "image_url" && !part.localPath.isEmpty() && part.url.isEmpty()) imageParts.append(part);
        }
    }
    if (!imageParts.isEmpty()) AttachmentManager::warmCache(imageParts);
}

// -----------------------------------------------------------------------
// sendMessageWithMedia（多模态：图片 / 音频）
// mediaParts: 图片 {type,url} / 音频 {type,data,format}
// -----------------------------------------------------------------------

void ChatBot::sendMessageWithMedia(const QString& message, const QString& mediaParts) {
    m_cancelled = false;

    QString              parseError;
    bool                 hasReplacementAttachments = false;
    QVector<MessagePart> parts =
        parseAttachmentParts(mediaParts, getCapPdf(), getFileParsingActive(), &parseError, &hasReplacementAttachments);
    Q_UNUSED(hasReplacementAttachments);
    if (!parseError.isEmpty()) {
        emit errorOccurred(parseError);
        return;
    }

    // 音频能力/协议兜底：不支持音频的模型、或 Responses API（该协议不支持 input_audio）丢弃音频并提示。
    int droppedAudio = 0;
    if (!getCapAudio() || usesResponsesApi()) {
        for (int i = parts.size() - 1; i >= 0; --i) {
            if (parts[i].type == "input_audio") {
                parts.remove(i);
                ++droppedAudio;
            }
        }
        if (droppedAudio > 0)
            showToast(QString("当前模型不支持音频，已忽略 %1 个音频附件").arg(droppedAudio).toStdString());
    }

    QStringList   failedFiles;
    QStringList   binaryFiles;
    const QString fileContext = buildFileContext(parts, failedFiles, binaryFiles);
    if (!binaryFiles.isEmpty())
        showToast(QString("%1 个附件不是有效的 UTF-8 文本，未发送").arg(binaryFiles.size()).toStdString());
    if (!fileContext.isEmpty()) {
        MessagePart contextPart;
        contextPart.type = "text";
        contextPart.text = fileContext;
        parts.prepend(contextPart);
    }
    if (!failedFiles.isEmpty()) {
        warn("附件未发送给模型: {}", failedFiles.join("、").toStdString());
        showToast(QString("%1 个附件未发送，请检查权限或大小").arg(failedFiles.size()).toStdString());
    }

    bool hasImageParts = false;
    for (const auto& p : parts) {
        if (p.type == "image_url") {
            hasImageParts = true;
            break;
        }
    }

    if (!m_capVision && hasImageParts) {
        if (!m_proxyVisionModelId.isEmpty()) {
            const int     requestSeq = ++m_requestSeq;
            const QString sessionId  = m_sessionManager.currentSessionId();

            abortActiveReplies();
            m_cancelled = false;
            emit proxyVisionStarted();
            callVisionProxy(message, parts, sessionId, requestSeq);
            return;
        } else {
            showToast("当前模型不支持视觉，已仅发送文字");
            parts.erase(
                std::remove_if(parts.begin(), parts.end(), [](const MessagePart& p) { return p.type == "image_url"; }),
                parts.end()
            );
        }
    }

    finishMediaMessage(message, parts, message, m_sessionManager.currentSessionId());
}

void ChatBot::finishMediaMessage(
    const QString&              message,
    const QVector<MessagePart>& parts,
    const QString&              effectiveMessage,
    const QString&              sessionId,
    const QVector<MessagePart>& localOnlyParts
) {
    auto* session = m_sessionManager.findSession(sessionId);
    if (m_cancelled || sessionId != m_sessionManager.currentSessionId() || !session) {
        warn("多模态消息已失效，会话已切换或请求已取消");
        return;
    }
    const bool hasSendablePart = std::any_of(parts.cbegin(), parts.cend(), [](const MessagePart& part) {
        // Non-PDF file parts are local references. Their sendable text is a separate part.
        return part.type != "file" || isPdfPart(part);
    });
    if (effectiveMessage.trimmed().isEmpty() && !hasSendablePart) {
        emit errorOccurred("没有可发送的文字或媒体内容");
        return;
    }
    const bool includesPdf = hasPdf(parts);
    if (includesPdf && !getCapPdf()) {
        emit errorOccurred(pdfUnsupportedMessage());
        return;
    }
    const QString requestText = (includesPdf && effectiveMessage.trimmed().isEmpty())
        ? QStringLiteral("请阅读附件内容") : effectiveMessage;

    QJsonArray apiMessages = buildApiMessages(session->messages, requestText, parts);

    // 内嵌图片先落盘为附件，不写入历史
    QVector<MessagePart> historyParts   = parts;
    const QString        attachmentRoot = QFileInfo(sessionsFilePath()).absolutePath();
    QStringList          imageWarnings;
    persistInlineImages(attachmentRoot, sessionId, historyParts, &imageWarnings);
    for (const auto& w : imageWarnings) warn("保存图片附件失败: {}", w.toStdString());

    // 视觉代理路径：原图不进这一轮请求，但必须落盘进历史，否则气泡里的图在轮末按历史重建时
    // 会消失（发给模型时由 messageToJson 按"活动模型不支持视觉"跳过）。
    QStringList userImageWarnings;
    for (const auto& part : persistUserImages(attachmentRoot, sessionId, localOnlyParts, &userImageWarnings))
        historyParts.append(part);
    for (const auto& w : userImageWarnings) warn("保存图片附件失败: {}", w.toStdString());

    const bool finalHasImage = std::any_of(historyParts.cbegin(), historyParts.cend(), [](const MessagePart& part) {
        return part.type == "image_url";
    });

    MessageData userMsg;
    userMsg.role = "user";
    // 空正文的占位：有图 "[图片]"；只有文件/音频 "请阅读附件内容"（与 QML 侧占位一致，行签名靠它比对）。
    if (message.isEmpty()) {
        if (finalHasImage) userMsg.content = QStringLiteral("[图片]");
        else if (!historyParts.isEmpty()) userMsg.content = QStringLiteral("请阅读附件内容");
        else userMsg.content = message;
    } else {
        userMsg.content = message;
    }
    userMsg.parts   = historyParts;
    if (!requestText.isEmpty()) {
        if (historyParts.isEmpty()) {
            userMsg.content = requestText;
        } else {
            MessagePart textPart;
            textPart.type = "text";
            textPart.text = requestText;
            userMsg.parts.prepend(textPart);
        }
    }
    session->messages.append(userMsg);
    session->updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
    saveSessions();
    emit messagesChanged();

    makeApiRequest(apiMessages);
}

// -----------------------------------------------------------------------
// callVisionProxy: 用视觉代理模型异步提取图片文字描述
// -----------------------------------------------------------------------

void ChatBot::callVisionProxy(
    const QString&              message,
    const QVector<MessagePart>& parts,
    const QString&              sessionId,
    int                         requestSeq
) {
    const std::string proxyId = m_proxyVisionModelId.toStdString();
    m_visionProxy.analyze(
        this,
        proxyId,
        m_modelCatalog.findModel(proxyId),
        m_proxyVisionPrompt,
        message,
        parts,
        sessionId,
        requestSeq,
        AttachmentManager::requestUrl
    );
}

// -----------------------------------------------------------------------
// submitToolResult：将工具调用结果提交给模型
// -----------------------------------------------------------------------

// Display state is scoped to a response and session, independently of API call IDs.
void ChatBot::attachResponseMetadata(MessageData& message) const {
    message.messageId  = m_responseMessageId;
    message.toolStates = m_toolTracker.states();
}

void ChatBot::commitAssistantMessage(
    const QString&              content,
    const QString&              reasoning,
    const QString&              toolCallsJson,
    const QVector<MessagePart>& parts,
    bool                        emitChanged
) {
    MessageData assistantMsg;
    assistantMsg.role          = QStringLiteral("assistant");
    assistantMsg.content       = sanitizeAnswerText(content);
    assistantMsg.reasoning     = reasoning;
    assistantMsg.toolCallsJson = toolCallsJson;
    assistantMsg.parts         = parts;
    attachResponseMetadata(assistantMsg);
    currentMessages().append(assistantMsg);
    if (auto* session = m_sessionManager.currentSession()) {
        session->updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
    }
    saveSessions();
    if (emitChanged) emit messagesChanged();
}

void ChatBot::persistPartialResponse() {
    const QString currentId = m_sessionManager.currentSessionId();
    if (m_responseMessageId.isEmpty() || m_responseSessionId != currentId) return;
    if (m_sessionManager.hasMessageId(currentId, m_responseMessageId)) return;
    if (!m_streamSession.hasBufferedContent() && !m_toolTracker.hasStates()) return;
    MessageData message;
    message.role      = "assistant";
    message.content   = sanitizeAnswerText(m_streamSession.streamBuffer());
    message.reasoning = m_streamSession.reasoningBuffer();
    attachResponseMetadata(message);
    currentMessages().append(message);
    saveSessions();
    emit messagesChanged();
}

QVariantList ChatBot::getToolStates() const {
    QVariantList states;
    for (const auto& message : currentMessages()) states += message.toolStates;
    if (m_responseSessionId == m_sessionManager.currentSessionId()
        && (hasForegroundReplies() || m_toolTracker.hasBatch())) {
        for (const auto& value : m_toolTracker.states()) {
            bool found = false;
            for (const auto& stored : states) found |= stored.toMap().value("key") == value.toMap().value("key");
            if (!found) states.append(value);
        }
    }
    return states;
}

bool ChatBot::syncToolStatesToMessage() {
    return m_sessionManager.updateMessageToolStates(
        m_sessionManager.currentSessionId(),
        m_responseMessageId,
        m_toolTracker.states()
    );
}

void ChatBot::publishTool(QVariantMap state) {
    const QString currentId = m_sessionManager.currentSessionId();
    if (m_responseSessionId != currentId) return;
    int answerOffset    = m_streamSession.streamBuffer().size();
    int reasoningOffset = m_streamSession.reasoningBuffer().size();
    if (!m_toolTracker.hasStates()) {
        // Non-streaming local calls are published after their assistant message
        // is saved, without going through the streaming text buffers.
        m_sessionManager.findMessageOffsets(currentId, m_responseMessageId, &answerOffset, &reasoningOffset);
    }
    QVariantMap published;
    bool        terminal = false;
    if (!m_toolTracker.publishState(std::move(state), answerOffset, reasoningOffset, &published, &terminal)) {
        return;
    }
    // Save terminal states before a continuation can fail or the page is reopened.
    if (syncToolStatesToMessage() && terminal) saveSessions();
    emit toolStateChanged(published);
    emit toolStatesChanged();
}

void ChatBot::prepareTool(int index, const QJsonObject& call) {
    const QJsonObject fn        = call.value(QStringLiteral("function")).toObject();
    const QString     name      = fn.value(QStringLiteral("name")).toString();
    const QString     arguments = fn.value(QStringLiteral("arguments")).toString();
    const QString     callId    = call.value(QStringLiteral("id")).toString();
    publishTool(m_toolTracker.buildPreparedState(
        index,
        callId,
        name,
        arguments,
        m_responseMessageId,
        m_sessionManager.currentSessionId()
    ));
}

void ChatBot::updateTool(const QString& callId, const QString& status, const QString& text, const QString& result) {
    const QString currentId = m_sessionManager.currentSessionId();
    if (m_responseSessionId != currentId) return;
    int answerOffset    = m_streamSession.streamBuffer().size();
    int reasoningOffset = m_streamSession.reasoningBuffer().size();
    if (!m_toolTracker.hasStates()) {
        m_sessionManager.findMessageOffsets(currentId, m_responseMessageId, &answerOffset, &reasoningOffset);
    }
    QVariantMap published;
    bool        terminal = false;
    if (!m_toolTracker.updateState(callId, status, text, result, answerOffset, reasoningOffset, &published, &terminal)) {
        return;
    }
    if (syncToolStatesToMessage() && terminal) saveSessions();
    emit toolStateChanged(published);
    emit toolStatesChanged();
}

void ChatBot::finishOutstandingTools(const QString& status, const QString& reason) {
    if (m_responseSessionId != m_sessionManager.currentSessionId()) return;
    bool       anyTerminal = false;
    const auto updated     = m_toolTracker.finishOutstanding(
        status,
        reason,
        m_streamSession.streamBuffer().size(),
        m_streamSession.reasoningBuffer().size(),
        &anyTerminal
    );
    if (updated.isEmpty()) return;
    if (syncToolStatesToMessage() && anyTerminal) saveSessions();
    for (const auto& state : updated) emit toolStateChanged(state);
    emit toolStatesChanged();
}

void ChatBot::finishIncompleteStreamTools() {
    // Client tools continue after this response; only unfinished server tools end here.
    const auto states = m_toolTracker.states();
    for (const auto& value : states) {
        auto state = value.toMap();
        if (state.value("server").toBool() && state.value("state").toString() == "running") {
            state["state"] = "error";
            state["text"]  = "服务器工具执行未完成";
            publishTool(state);
        }
    }
    // A stream ending with incomplete client arguments must not leave a card
    // indefinitely preparing. Dispatched tools are pending/running by this point.
    const auto remaining = m_toolTracker.states();
    for (const auto& value : remaining) {
        auto state = value.toMap();
        if (state.value("state").toString() != "preparing") continue;
        state["state"] = "error";
        state["text"]  = "工具调用未完成，本次没有执行";
        publishTool(state);
    }
}

void ChatBot::updateServerTool(const QJsonObject& item, const QString& status) {
    const auto id = item["id"].toString();
    if (id.isEmpty()) return;
    const auto name = item["type"].toString();
    auto details = item;
    // Generated image data belongs in AttachmentManager, never in sessions.json
    // or the tool card's JSON display metadata.
    if (name == "image_generation_call") details.remove("result");
    publishTool({{"key", m_responseMessageId + ":server:" + id}, {"callId", id},
                 {"batchId", m_responseMessageId}, {"sessionId", m_sessionManager.currentSessionId()},
                 {"name", name}, {"server", true}, {"state", status},
                 {"text", (status == "done" ? "已完成：" : status == "error" ? "执行失败：" : "正在执行：") + name},
                 {"result", QString::fromUtf8(QJsonDocument(details).toJson(QJsonDocument::Compact))}});
}

void ChatBot::submitToolResult(const QString& toolCallId, const QString& toolName, const QString& result) {
    MessageData toolMsg;
    toolMsg.role       = "tool";
    toolMsg.toolCallId = toolCallId;
    toolMsg.content    = result;
    currentMessages().append(toolMsg);

    // 以当前历史重新发起请求
    QJsonArray apiMessages = buildApiMessagesFromHistory();

    if (auto* session = m_sessionManager.currentSession()) {
        session->updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
    }
    saveSessions();
    emit messagesChanged();

    makeApiRequest(apiMessages);
}

void ChatBot::submitToolResultBatched(const QString& toolCallId, const QString& toolName, const QString& result) {
    Q_UNUSED(toolName);
    if (!m_toolTracker.submitResult(toolCallId, result)) return;
    if (!m_toolTracker.flushScheduled()) {
        m_toolTracker.setFlushScheduled(true);
        const auto batch   = m_responseMessageId;
        const auto session = m_sessionManager.currentSessionId();
        const auto seq     = m_requestSeq;
        QTimer::singleShot(0, this, [this, batch, session, seq]() {
            if (seq != m_requestSeq || batch != m_responseMessageId || session != m_sessionManager.currentSessionId())
                return;
            m_toolTracker.setFlushScheduled(false);
            tryFlushToolBatch();
        });
    }
}

void ChatBot::tryFlushToolBatch() {
    if (m_cancelled) return;
    const auto ready = m_toolTracker.takeReadyBatch();
    if (ready.isEmpty()) return;

    // 所有 tool call 都已完成，按顺序提交结果
    for (const auto& entry : ready) {
        MessageData toolMsg;
        toolMsg.role       = "tool";
        toolMsg.toolCallId = entry.id;
        toolMsg.content    = entry.result;
        currentMessages().append(toolMsg);
    }

    QJsonArray apiMessages = buildApiMessagesFromHistory();

    if (auto* session = m_sessionManager.currentSession()) {
        session->updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
    }
    saveSessions();
    emit messagesChanged();
    emit toolBatchFlushed();

    makeApiRequest(apiMessages);
}

// 把尚未落库的工具调用结果补进历史
void ChatBot::resolvePendingToolCalls(const QString& reason) {
    const auto resolved = m_toolTracker.resolvePending(reason);
    if (resolved.isEmpty()) return;

    for (const auto& entry : resolved) {
        MessageData toolMsg;
        toolMsg.role       = "tool";
        toolMsg.toolCallId = entry.id;
        toolMsg.content    = entry.result;
        currentMessages().append(toolMsg);
    }

    if (auto* session = m_sessionManager.currentSession()) {
        session->updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
    }
    saveSessions();
    emit messagesChanged();
}

// -----------------------------------------------------------------------
// Responses API conversion
// -----------------------------------------------------------------------

bool ChatBot::usesResponsesApi() const { return m_apiProtocol == "responses"; }

// -----------------------------------------------------------------------
// makeApiRequest：构建请求体并发送
// -----------------------------------------------------------------------

void ChatBot::abortActiveReplies() {
    cancelTitleRequest();
    const QList<QNetworkReply*> replies = m_httpRunner.abortAll(this);
    m_balanceClient.onRepliesAborted(replies);
}

bool ChatBot::hasForegroundReplies() const {
    return m_httpRunner.hasForegroundReplies();
}

bool ChatBot::hasActiveWork() const {
    return hasForegroundReplies() || m_toolTracker.hasBatch() || m_shellExecutor.hasPending()
        || m_shellExecutor.hasActive() || m_shellExecutor.hasQueued();
}

PdfTransport ChatBot::pdfTransport() const {
    return selectPdfTransport({
        m_apiEndpoint,
        m_model,
        usesResponsesApi(),
        m_deepseekAdapter,
        m_capFileParsing,
        m_capPdf,
        m_capVision,
    });
}

bool ChatBot::getCapPdf() const { return pdfTransport() != PdfTransport::Unsupported; }

void ChatBot::makeApiRequest(const QJsonArray& messages) {
    // 递增序列号使旧请求的回调自动失效
    int seq = ++m_requestSeq;

    abortActiveReplies();

    m_cancelled         = false;
    m_responseMessageId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    m_responseSessionId = m_sessionManager.currentSessionId();
    m_toolTracker.clearStates();
    m_toolTracker.setFlushScheduled(false);
    m_streamSession.beginRequest(usesResponsesApi());

    // 用量统计：清空本轮暂存快照和计时；对外数值保持上一轮完成值
    // （生成过程中查看用量显示的是上一轮缓存/速率，不会跳 0），本轮成功完成后再提交。
    m_usageTracker.beginRequest();

    if (m_apiKey.isEmpty()) {
        emit errorOccurred("API 密钥未设置\n请进入「设置」页面配置有效的 API 密钥后重试");
        return;
    }

    PdfAttachmentResolver::RequestSpec spec;
    spec.messages  = messages;
    spec.transport = pdfTransport();
    spec.endpoint  = m_apiEndpoint;
    spec.model     = m_model;
    spec.protocol  = m_apiProtocol;
    spec.apiKey    = m_apiKey;
    spec.seq       = seq;
    m_pdfResolver.resolve(this, std::move(spec));
}

void ChatBot::postApiRequest(const QJsonArray& messages, int seq, bool hasPdf) {
    const bool deepseekAdapter    = deepseekAdapterActive();
    const bool requestNativeTitle = nativeTitleRequestWanted();

    ChatRequestOptions opts;
    opts.model              = m_model;
    opts.temperature        = m_temperature;
    opts.isStreaming        = m_isStreaming;
    opts.usesResponsesApi   = usesResponsesApi();
    opts.capReasoning       = m_capReasoning;
    opts.reasoningEffort    = m_reasoningEffort;
    opts.deepseekAdapter    = deepseekAdapter;
    opts.capMetaMarker      = m_capMetaMarker;
    opts.requestNativeTitle = requestNativeTitle;
    opts.hasPdf             = hasPdf;
    opts.toolsEnabled       = m_toolsEnabled;
    if (!m_extraParams.empty()) {
        const QJsonDocument epDoc = QJsonDocument::fromJson(QByteArray::fromStdString(m_extraParams.dump()));
        if (epDoc.isObject()) opts.extraParams = epDoc.object();
    }
    opts.injectTools = searchToolAvailable() || (m_toolsEnabled && m_capToolCall && getShellToolEnabled())
                    || (!deepseekAdapter && getNativeSearchActive() && m_webSearch.nativeEnabled())
                    || (!deepseekAdapter && usesResponsesApi() && m_capImageGeneration)
                    || (deepseekAdapter && (m_capNativeWebTools || m_capReadUrl));
    opts.toolOptions.usesResponsesApi    = usesResponsesApi();
    opts.toolOptions.deepseekAdapter     = deepseekAdapter;
    opts.toolOptions.anthropicEndpoint   = m_apiEndpoint.contains(QStringLiteral("/messages"), Qt::CaseInsensitive);
    opts.toolOptions.capNativeWebTools   = m_capNativeWebTools;
    opts.toolOptions.nativeSearchEnabled = m_webSearch.nativeEnabled();
    opts.toolOptions.nativeSearchActive  = getNativeSearchActive();
    opts.toolOptions.capReadUrl          = m_capReadUrl;
    opts.toolOptions.capImageGeneration  = m_capImageGeneration;
    opts.toolOptions.searchToolAvailable = searchToolAvailable();
    opts.toolOptions.toolsEnabled        = m_toolsEnabled;
    opts.toolOptions.capToolCall         = m_capToolCall;
    opts.toolOptions.shellMode           = m_shellExecutor.mode();

    ChatRequestBuildResult built = buildChatRequest(opts, messages);
    m_streamSession.setLastSanitizeRepairs(built.sanitizeRepairs);
    if (built.sanitizeRepairs > 0) {
        QString detail = built.sanitizeIssues.mid(0, 8).join(QStringLiteral("；"));
        if (built.sanitizeIssues.size() > 8) detail += QStringLiteral("；…");
        warn("请求体本地清洗: {} 处修复: {}", built.sanitizeRepairs, detail.toStdString());
    }
    if (!built.ok) {
        error(
            "{}本地校验失败，已阻止发送: {}（会话历史未改动）",
            usesResponsesApi() ? "Responses 输入" : "请求体",
            built.error.toStdString()
        );
        emit errorOccurred(
            "对话历史结构异常，已阻止发送（不向接口发注定 400 的请求）\n" + built.error
            + "\n详细原因已写入日志；对话历史未被改动。"
        );
        return;
    }

    if (built.metaMarkerRouteUnsupported) {
        info(
            "[MetaMarker] 未注入：protocol={} deepseekAdapter={}（官方 latest_reminder 仅支持 "
            "Messages / Chat Completions，且需要 DeepSeek 官方端点）",
            usesResponsesApi() ? "responses" : "chat_completions",
            deepseekAdapter
        );
    } else if (built.metaMarkerMissingUser) {
        warn("[MetaMarker] 未注入：本轮没有 user 消息，无处插入 latest_reminder");
    } else if (built.metaMarkerInjected) {
        info(
            "[MetaMarker] 已注入 content=\"{}\" 位置=index {}/{}，紧随其后 role={}（UTC 偏移 {} 秒）",
            built.metaMarkerContent.toStdString(),
            built.metaMarkerInsertAt,
            built.metaMarkerTotalBefore,
            built.metaMarkerNextRole.toStdString(),
            QDateTime::currentDateTime().offsetFromUtc()
        );
    }

    const QString compactionSessionId = m_sessionManager.currentSessionId();
    const auto*   session             = m_sessionManager.findSession(compactionSessionId);
    // 历史不设上限、也不会因为压缩而丢：压缩只重写 requestBody 副本，
    // session.messages 必须逐字节保持原样（列表/详情/重新生成都读它）。
    const int historyCountBeforeCompaction = session ? static_cast<int>(session->messages.size()) : 0;

    ContextCompactor::CompactionInput input;
    input.requestBody = std::move(built.body);
    input.hasSession  = (session != nullptr);
    if (session) {
        input.conversation    = session->messages;
        input.existingSummary = session->contextSummary;
    }
    input.sessionId        = compactionSessionId;
    input.endpoint         = m_apiEndpoint;
    input.apiKey           = m_apiKey;
    input.model            = m_model;
    input.seq              = seq;
    input.maxContextSize   = m_maxContextSize;
    input.usesResponsesApi = usesResponsesApi();
    input.isStreaming      = m_isStreaming;
    input.restrictRedirect = hasPdf || deepseekAdapter;
    input.nativeTitle      = requestNativeTitle;
    m_contextCompactor.prepareAndDispatch(this, std::move(input));
    if (const auto* after = m_sessionManager.findSession(compactionSessionId);
        after && static_cast<int>(after->messages.size()) != historyCountBeforeCompaction) {
        error(
            "上下文压缩过程中会话历史条数发生变化: {} -> {}（历史应完整保留）",
            historyCountBeforeCompaction,
            after->messages.size()
        );
    }
}

// 前缀指纹日志：缓存只认"与上次请求字节一致的前缀"。命中率异常时要能一眼看出是从第几条
// 消息开始失效、原因是 system prompt / 工具定义变了，还是历史被改写（压缩、编辑、重发）。
// 只打条数、估算 token 和 8 位短哈希，不含任何消息正文，也不影响请求内容。
void ChatBot::logCachePrefix(const QJsonObject& requestBody) {
    const QJsonArray wireMessages = requestBody.value(usesResponsesApi() ? "input" : "messages").toArray();
    const PrefixDiff diff         = m_prefixTracker.observe(
        m_sessionManager.currentSessionId(),
        m_apiProtocol + QLatin1Char('|') + m_model,
        wireMessages,
        requestBody.value(QLatin1String("tools"))
    );
    const bool expectedRewrite = m_prefixRewriteExpected;
    m_prefixRewriteExpected    = false;

    if (!diff.hasPrevious) {
        debug("[CachePrefix] 首次请求，无可复用前缀（{} 条消息，≈{} tok）", diff.totalCount, diff.totalTokens);
        return;
    }
    const qint64 lostTokens = qMax<qint64>(0, diff.totalTokens - diff.reusableTokens);
    if (expectedRewrite) {
        info(
            "[CachePrefix] 压缩后前缀重建（预期）：其后约 {} tok 不在缓存内（共 {} 条消息）",
            lostTokens,
            diff.totalCount
        );
        return;
    }
    if (diff.systemChanged) {
        warn(
            "[CachePrefix] system prompt 变化（{} -> {}），本轮前缀缓存全部失效",
            diff.previousSystemHash.toStdString(),
            diff.systemHash.toStdString()
        );
        return;
    }
    if (diff.toolsChanged) {
        warn(
            "[CachePrefix] 工具定义变化（{} -> {}），本轮前缀缓存全部失效（开关切换或换模型）",
            diff.previousToolsHash.toStdString(),
            diff.toolsHash.toStdString()
        );
        return;
    }
    if (diff.identical) {
        info("[CachePrefix] 与上次请求完全一致（重发），前缀可全复用 ≈ {} tok", diff.totalTokens);
        return;
    }
    if (diff.appendOnly) {
        double rate = 0.0;
        if (diff.totalTokens > 0)
            rate = 100.0 * static_cast<double>(diff.reusableTokens) / static_cast<double>(diff.totalTokens);
        info(
            "[CachePrefix] msgs={} 尾部追加 {} 条，可复用前缀 {}/{} 条 ≈ {}/{} tok（{:.1f}%）",
            diff.totalCount,
            diff.totalCount - diff.previousCount,
            diff.reusableCount,
            diff.previousCount,
            diff.reusableTokens,
            diff.totalTokens,
            rate
        );
        return;
    }
    warn(
        "[CachePrefix] 前缀在第 {} 条消息处分叉（历史被改写），其后约 {} tok 无法命中",
        diff.firstBreak,
        lostTokens
    );
}

void ChatBot::sendApiRequest(const QJsonObject& requestBody, int seq, bool restrictRedirect, bool requestNativeTitle) {
    QJsonDocument requestDoc(requestBody);
    QByteArray    requestData = requestDoc.toJson(QJsonDocument::Compact);
    debug(
        "发送 API 请求: model={}, messages={}, payload={} bytes",
        m_model.toStdString(),
        requestBody.value(usesResponsesApi() ? "input" : "messages").toArray().size(),
        requestData.size()
    );

    // 历史结构摘要，只含计数/协议/模型 id（不含密钥与正文）：接口回 400 时和错误详情
    // 一起写日志，用来区分"本地历史损坏"还是"参数/能力不被该模型接受"。
    m_streamSession.setLastRequestFacts(buildRequestFacts(
        requestBody,
        m_model,
        usesResponsesApi(),
        requestData.size(),
        m_streamSession.lastSanitizeRepairs()
    ));

    // 前缀指纹（只读诊断）：逐条比较与上次请求的短哈希，日志说明本轮前缀能复用多少、
    // 从第几条开始失效。开销是每条消息一次短哈希（超长 base64 会折叠），不影响请求内容。
    logCachePrefix(requestBody);

    HttpRequestOptions reqOpts;
    reqOpts.contentType    = QStringLiteral("application/json");
    reqOpts.bearerToken    = m_apiKey.toUtf8();
    reqOpts.redirectPolicy = restrictRedirect ? QNetworkRequest::SameOriginRedirectPolicy
                                              : QNetworkRequest::NoLessSafeRedirectPolicy;
    QNetworkReply* reply =
        m_networkManager->post(HttpRequestRunner::buildRequest(QUrl(m_apiEndpoint), reqOpts), requestData);
    if (requestNativeTitle) m_autoTitleService.markNativeTitleRequested(m_sessionManager.currentSessionId());
    reply->setProperty("penmodsNativeTitleRequested", requestNativeTitle);
    m_httpRunner.track(reply, false);

    // 流式与非流式都要发 streamStart：QML 用它复位 streamThrottle（endProcessed 等），
    // 否则一次流式回复之后再发非流式请求时 messageReceived 会被 endProcessed 挡住，
    // 回复不显示。注意非流式路径不发 streamEnd，只有 finishStream() 会发。
    emit streamStart();

    connect(reply, &QNetworkReply::finished, this, [this, reply, seq]() {
        if (seq != m_requestSeq) {
            m_httpRunner.untrack(reply);
            reply->deleteLater();
            return;
        }
        m_httpRunner.untrack(reply);
        handleNetworkReply(reply, m_isStreaming);
    });

    if (m_isStreaming) {
        m_streamSession.beginStream(usesResponsesApi(), requestNativeTitle);
        connect(reply, &QNetworkReply::readyRead, this, [this, reply, seq]() {
            if (seq != m_requestSeq) return;
            m_streamSession.feedChunk(reply->readAll());
        });
    }
}

// -----------------------------------------------------------------------
// handleNetworkReply
// -----------------------------------------------------------------------

void ChatBot::handleNetworkReply(QNetworkReply* reply, bool isStream) {
    if (isStream && m_streamSession.streamEndEmitted()) {
        m_httpRunner.untrack(reply);
        reply->deleteLater();
        return;
    }
    StreamSession::ReplyOutcome outcome;
    outcome.error                = reply->error();
    outcome.httpStatus           = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    outcome.errorString          = reply->errorString();
    outcome.isStream             = isStream;
    outcome.usesResponsesApi     = usesResponsesApi();
    outcome.nativeTitleRequested = reply->property("penmodsNativeTitleRequested").toBool();
    if (!isStream || outcome.error != QNetworkReply::NoError) outcome.body = reply->readAll();
    m_streamSession.handleFinished(outcome);
    m_httpRunner.untrack(reply);
    reply->deleteLater();
}

// -----------------------------------------------------------------------
// editMessage / truncateHistory / deleteMessage / regenerateMessage
// -----------------------------------------------------------------------

void ChatBot::editMessage(int index, const QString& newContent) {
    // 转调带媒体的版本；传空数组时图片仍会被移除，与本接口原有语义一致。
    editMessageWithMedia(index, newContent, QStringLiteral("[]"));
}

// 带媒体的编辑（兼容旧资源库）：mediaParts 只含 image_url 时保持旧语义——只重建图片、保留
// 原文件/音频 part；若 JSON 里带 file/input_audio 条目则按全量替换处理。
void ChatBot::editMessageWithMedia(int index, const QString& newContent, const QString& mediaParts) {
    QString              parseError;
    bool                 fullReplace = false;
    QVector<MessagePart> edited =
        parseAttachmentParts(mediaParts, getCapPdf(), getFileParsingActive(), &parseError, &fullReplace);
    if (!parseError.isEmpty()) {
        emit errorOccurred(parseError);
        return;
    }
    applyEditedMessage(index, newContent, edited, fullReplace);
}

// #21-3：编辑时按“完整附件列表”全量替换（可增删图片/文件/音频）；空数组 = 清空全部附件。
void ChatBot::editMessageWithParts(int index, const QString& newContent, const QString& partsJson) {
    QString              parseError;
    bool                 hasNonImageAttachments = false;
    QVector<MessagePart> edited =
        parseAttachmentParts(partsJson, getCapPdf(), getFileParsingActive(), &parseError, &hasNonImageAttachments);
    Q_UNUSED(hasNonImageAttachments);
    if (!parseError.isEmpty()) {
        emit errorOccurred(parseError);
        return;
    }
    applyEditedMessage(index, newContent, edited, true);
}

void ChatBot::applyEditedMessage(
    int                         index,
    const QString&              newContent,
    const QVector<MessagePart>& editedParts,
    bool                        fullReplace
) {
    auto& msgs = currentMessages();
    if (index < 0 || index >= msgs.size()) return;

    if (msgs[index].role != "user") {
        warn("拒绝编辑非用户消息，索引 {} 的 role={}", index, msgs[index].role.toStdString());
        return;
    }

    QVector<MessagePart> parts;
    if (fullReplace) {
        // 全量替换：解析结果里的 image/file/audio 都在；text 条目（附件内容上下文）在下面按文件重算。
        for (const auto& part : editedParts) {
            if (part.type != "text") parts.append(part);
        }
        QStringList   failedFiles;
        QStringList   binaryFiles;
        const QString fileContext = buildFileContext(parts, failedFiles, binaryFiles);
        if (!binaryFiles.isEmpty())
            showToast(QString("%1 个附件不是有效的 UTF-8 文本，未发送").arg(binaryFiles.size()).toStdString());
        if (!failedFiles.isEmpty()) {
            warn("编辑附件未发送给模型: {}", failedFiles.join("、").toStdString());
            showToast(QString("%1 个附件未发送，请检查权限或大小").arg(failedFiles.size()).toStdString());
        }
        if (!fileContext.isEmpty()) {
            MessagePart contextPart;
            contextPart.type = "text";
            contextPart.text = fileContext;
            parts.prepend(contextPart);
        }
    } else {
        // 旧语义：保留原行里的非图片部分（附件内容上下文 + 文件/音频），只替换用户正文与图片。
        bool droppedUserText = false;
        for (const auto& part : msgs[index].parts) {
            if (part.type == "image_url") continue; // 图片由编辑界面传来的集合决定
            if (part.type == "text" && !droppedUserText && part.text == msgs[index].content) {
                droppedUserText = true;
                continue;
            }
            parts.append(part);
        }
        for (const auto& part : editedParts) {
            if (part.type == "image_url") parts.append(part);
        }
    }

    if (hasPdf(parts) && !getCapPdf()) {
        emit errorOccurred(pdfUnsupportedMessage());
        return;
    }

    // 图片落盘：data URL → 本会话附件目录；只带 localPath 的原样保留。
    const QString attachmentRoot = QFileInfo(sessionsFilePath()).absolutePath();
    const QString currentId      = m_sessionManager.currentSessionId();
    QStringList   imageWarnings;
    persistInlineImages(attachmentRoot, currentId, parts, &imageWarnings);
    for (const auto& w : imageWarnings) warn("{}", w.toStdString());

    const bool hadImage =
        std::any_of(parts.cbegin(), parts.cend(), [](const MessagePart& part) { return part.type == "image_url"; });
    const bool hasAnyAttachment = std::any_of(parts.cbegin(), parts.cend(), [this](const MessagePart& part) {
        return (part.type == "text" && !part.text.isEmpty()) || part.type == "image_url" || isPdfPart(part)
            || (part.type == "input_audio" && getCapAudio() && !usesResponsesApi());
    });
    // 文字与附件都空：拒绝（编辑里“全删”等于删除消息，不走该接口）。
    if (newContent.trimmed().isEmpty() && !hasAnyAttachment) {
        emit errorOccurred("没有可发送的文字或媒体内容");
        return;
    }

    auto& target = msgs[index];
    if (newContent.isEmpty()) {
        // 空正文占位与 finishMediaMessage / QML 保持一致，行签名靠它比对。
        target.content = hadImage ? QStringLiteral("[图片]") : QStringLiteral("请阅读附件内容");
    } else {
        target.content = newContent;
    }
    target.parts = parts;
    if (!newContent.isEmpty() && !target.parts.isEmpty()) {
        MessagePart textPart;
        textPart.type = "text";
        textPart.text = newContent;
        target.parts.prepend(textPart);
    }
    msgs.resize(index + 1);

    if (auto* session = m_sessionManager.currentSession()) {
        session->contextSummary = {};
        session->updatedAt      = QDateTime::currentDateTime().toString(Qt::ISODate);
    }
    saveSessions();
    emit messagesChanged();
    // 图片被删/替换后，旧附件文件（sha256 命名）不再被任何消息引用 → 清理孤儿文件。
    pruneSessionAttachments(currentId);

    // 编辑用户消息后重新请求。
    if (msgs[index].role != "user") return;

    makeApiRequest(buildApiMessagesFromHistory());
}

void ChatBot::truncateHistory(int index) {
    if (!m_sessionManager.truncateHistory(index)) return;
    saveSessions();
    emit messagesChanged();
    // 被截断消息的附件不再被引用 → 清理本会话孤儿附件（#21-3）。
    pruneSessionAttachments(m_sessionManager.currentSessionId());
}

void ChatBot::deleteMessage(int index) {
    if (!m_sessionManager.deleteMessage(index)) return;
    saveSessions();
    emit messagesChanged();
    // 删除消息后清理不再被引用的附件文件（#21-3）。
    pruneSessionAttachments(m_sessionManager.currentSessionId());
}

void ChatBot::regenerateMessage(int index) {
    auto& msgs = currentMessages();
    if (index < 0 || index >= msgs.size()) return;
    if (msgs[index].role != "assistant") {
        error("只能重新生成 AI 消息，索引 {} 处的消息不是 AI 消息", index);
        return;
    }

    const int userMessageIndex = m_sessionManager.findRegenerateUserIndex(index);
    if (userMessageIndex == -1) {
        error("找不到对应于 AI 消息的用户消息，索引: {}", index);
        return;
    }

    if (hasPdf(msgs[userMessageIndex].parts) && !getCapPdf()) {
        emit errorOccurred(pdfUnsupportedMessage());
        return;
    }

    m_sessionManager.truncateHistory(userMessageIndex + 1);
    saveSessions();
    emit messagesChanged();
    // 重新生成会截断后续回答（含生成的图片）→ 清理不再被引用的附件（#21-3）。
    pruneSessionAttachments(m_sessionManager.currentSessionId());

    makeApiRequest(buildApiMessagesFromHistory());
}

// -----------------------------------------------------------------------
// clearHistory / saveMessages
// -----------------------------------------------------------------------

void ChatBot::clearHistory() {
    cancelRequest();

    m_sessionManager.clearCurrentMessages();
    m_toolTracker.clearStates();
    m_responseMessageId.clear();
    saveSessions();
    emit messagesChanged();
    // 清空历史后本会话附件目录里已无引用 → 全部清理（#21-3）。
    pruneSessionAttachments(m_sessionManager.currentSessionId());
}

// 中止 shell 调用，只发信号不写历史
void ChatBot::abortPendingShellExecs(const QString& reason) {
    m_shellExecutor.abortPending(reason);
}

void ChatBot::cancelRequest() {
    m_cancelled = true;
    ++m_requestSeq;
    abortActiveReplies();
    finishOutstandingTools("cancelled", "已取消");
    abortPendingShellExecs("用户取消了请求");
    m_toolTracker.setFlushScheduled(false);

    persistPartialResponse();
    m_streamSession.reset(usesResponsesApi(), false);
    saveSessions();

    // 补齐本轮未完成的工具调用结果
    resolvePendingToolCalls("本次请求已中断，该工具调用已取消。");

    emit requestCancelled();
}

bool ChatBot::resetService() {
    if (m_resetting) {
        warn("resetService: 正在重置中，忽略重复调用");
        return false;
    }
    m_resetting = true;
    info("开始重置 AI 服务");

    // 1) 先让所有在途网络/工具/Shell 回调失效：递增 requestSeq，并打开 cancelled 标志。
    m_cancelled = true;
    ++m_requestSeq;

    // 2) 取消活动网络请求（abortActiveReplies 内部先取副本/清表，再 disconnect→abort→deleteLater，
    //    不会在迭代中 re-enter finished 回调）。
    abortActiveReplies();

    // 3) pending tool call 落终态（只更新 toolStates/UI；不把 tool 结果写进历史）。
    //    publishTool 内部会在需要时保存一次会话，这里不再额外 saveSessions。
    finishOutstandingTools("cancelled", "AI 服务已重置");

    // 4) 终止 Shell（活动/排队/待确认全部取消）；其结果提交因 requestSeq/批次已变会被丢弃。
    abortAllShellExecs("AI 服务已重置，Shell 执行已取消");

    // 5) 只 persist 一次已流出的部分回答；必须在清空流式缓冲之前（否则部分内容丢失）。
    persistPartialResponse();

    // 6) 清空流式/工具调用的临时状态；不 touch m_sessions/currentMessages（保留历史与已保存消息）。
    m_toolTracker.clearAll();
    m_streamSession.reset(usesResponsesApi(), false);
    m_streamSession.clearStreamEndEmitted();
    m_responseMessageId.clear();
    m_responseSessionId.clear();
    m_cancelled = false;
    m_modelCatalog.clearLastError();

    // 7) 重读 AI 配置：复用 reloadConfig 的路径（applyAiConfigReload），不新增信号连接、不新建单例。
    bool ok = true;
    try {
        applyAiConfigReload();
    } catch (const std::exception& error) {
        ok = false;
        warn("resetService: 重新读取 AI 配置失败: {}", error.what());
    } catch (...) {
        ok = false;
        warn("resetService: 重新读取 AI 配置失败（未知异常）");
    }

    m_resetting = false;
    emit messagesChanged();
    if (ok) {
        info("AI 服务已重置（会话历史保留）");
        showToast("AI 服务已重置");
        emit requestCancelled(); // 让页面退出“生成中/等待中”状态
    } else {
        showToast("重置失败：配置读取异常，请检查后重试");
    }
    return ok;
}

void ChatBot::saveMessages() {
    QString saveDir = "/userdisk/Music/AI/Saved";
    QDir    dir(saveDir);
    if (!dir.exists()) dir.mkpath(saveDir);

    QString fileName = "chat_" + QDateTime::currentDateTime().toString("yyyyMMdd_hhmmss") + ".md";
    QString savePath = saveDir + "/" + fileName;

    QFile file(savePath);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        error("无法打开文件进行写入: {}", savePath.toStdString());
        emit errorOccurred("保存聊天记录失败\n路径: " + savePath + "\n请检查磁盘空间或目录权限");
        return;
    }

    QTextStream out(&file);
    out.setCodec("UTF-8");
    out << formatSessionMessagesMarkdown(
        currentMessages(),
        QDateTime::currentDateTime().toString("yyyy-MM-dd hh:mm:ss")
    );
    file.close();
    showToast("保存成功");
}

// -----------------------------------------------------------------------
// getMessages（QML property getter）
// -----------------------------------------------------------------------

QVariantList ChatBot::getMessages() const { return m_sessionManager.currentMessagesVariant(); }

// -----------------------------------------------------------------------
// Getters / Setters
// -----------------------------------------------------------------------

QString ChatBot::getApiKey() const { return m_apiKey; }

void ChatBot::setApiKey(const QString& key) {
    if (m_apiKey == key) return;
    m_apiKey = key;
    invalidateBalance();
    emit apiKeyChanged();
}

QString ChatBot::getApiEndpoint() const { return m_apiEndpoint; }

void ChatBot::setApiEndpoint(const QString& endpoint) {
    if (m_apiEndpoint == endpoint) return;
    m_apiEndpoint = endpoint;
    invalidateBalance();
    emit apiEndpointChanged();
    emit activeModelCapabilitiesChanged();
}

QString ChatBot::getModel() const { return m_model; }

QString ChatBot::getApiProtocol() const { return m_apiProtocol; }

void ChatBot::setModel(const QString& model) {
    if (m_model == model) return;
    m_model = model;
    emit modelChanged();
    emit activeModelCapabilitiesChanged();
}

qreal ChatBot::getTemperature() const { return m_temperature; }

void ChatBot::setTemperature(qreal temp) {
    if (m_temperature == temp) return;
    m_temperature = temp;
    emit temperatureChanged();
}

QString ChatBot::getDefaultPrompt() const { return m_defaultPrompt; }

void ChatBot::setDefaultPrompt(const QString& prompt) {
    if (m_defaultPrompt == prompt) return;
    m_defaultPrompt = prompt;
    emit defaultPromptChanged();
}

bool ChatBot::getIsStreaming() const { return m_isStreaming; }

void ChatBot::setIsStreaming(bool streaming) {
    if (m_isStreaming == streaming) return;
    m_isStreaming = streaming;
    auto& config  = mod::Config::getInstance();
    json  aiCfg   = config.read("ai");
    if (aiCfg.is_null()) aiCfg = json::object();
    // 顶层与 chatbot 下都写一份
    aiCfg["streaming"] = streaming;
    if (!aiCfg.contains("chatbot") || !aiCfg["chatbot"].is_object()) aiCfg["chatbot"] = json::object();
    aiCfg["chatbot"]["streaming"] = streaming;
    config.write("ai", aiCfg, true);
    emit isStreamingChanged();
}

void ChatBot::setProxyVisionModelId(const QString& v) {
    if (m_proxyVisionModelId == v) return;
    m_proxyVisionModelId = v;
    emit proxyVisionSettingsChanged();
}

void ChatBot::setProxyVisionPrompt(const QString& v) {
    if (m_proxyVisionPrompt == v) return;
    m_proxyVisionPrompt = v;
    emit proxyVisionSettingsChanged();
}

// -----------------------------------------------------------------------
// 多模型管理
// -----------------------------------------------------------------------

void ChatBot::initModels() {
    json aiCfg = mod::Config::getInstance().read("ai");
    if (!aiCfg.is_object()) aiCfg = json::object();

    ModelCatalog::DefaultModelSeed seed;
    seed.id          = m_model.toStdString();
    seed.endpoint    = m_apiEndpoint.toStdString();
    seed.apiKey      = m_apiKey.toStdString();
    seed.modelId     = m_model.toStdString();
    seed.temperature = m_temperature;

    std::map<std::string, std::string> warnings;
    const bool                         created = m_modelCatalog.initFromAiConfig(aiCfg, seed, &warnings);
    if (created) info("创建默认模型配置");
    for (const auto& entry : warnings) {
        warn("模型 {} 的自定义请求体参数已忽略：{}", entry.first, entry.second);
    }
    if (created) saveModels();

    if (const json* active = m_modelCatalog.activeModel()) {
        applyModelConfig(*active);
    }
}

void ChatBot::saveModels() {
    json aiCfg = mod::Config::getInstance().read("ai");
    m_modelCatalog.writeToAiConfig(aiCfg);
    mod::Config::getInstance().write("ai", aiCfg);
}

void ChatBot::setReasoningEffort(const QString& effort) {
    static const QStringList allowed = {
        QString(),                QStringLiteral("none"), QStringLiteral("minimal"), QStringLiteral("low"),
        QStringLiteral("medium"), QStringLiteral("high"), QStringLiteral("xhigh"),
    };
    if (!allowed.contains(effort)) {
        warn("忽略非法的 reasoningEffort: {}", effort.toStdString());
        return;
    }
    if (m_reasoningEffort == effort) return;
    m_reasoningEffort = effort;
    if (m_modelCatalog.setActiveReasoningEffort(effort.toStdString())) saveModels();
    emit reasoningEffortChanged();
    info("活动模型的 reasoningEffort 已设为: {}", effort.toStdString());
}

void ChatBot::applyModelConfig(const json& modelObj) {
    const ActiveModelConfig cfg = parseActiveModelConfig(modelObj);

    const QString previousEndpoint = m_apiEndpoint;
    const QString previousKey      = m_apiKey;
    m_apiEndpoint                  = QString::fromStdString(cfg.endpoint);
    m_apiKey                       = QString::fromStdString(cfg.apiKey);
    if (m_apiEndpoint != previousEndpoint || m_apiKey != previousKey) invalidateBalance();
    m_model                   = QString::fromStdString(cfg.modelId);
    m_apiProtocol             = QString::fromStdString(cfg.apiProtocol);
    m_temperature             = cfg.temperature;
    m_extraParams             = cfg.extraParams;
    m_maxContextSize          = cfg.maxContextSize;
    m_reasoningEffort         = QString::fromStdString(cfg.reasoningEffort);
    m_nativeWebSearchEnabled  = cfg.nativeWebSearchEnabled;
    m_nativeWebSearchProvider = QString::fromStdString(cfg.nativeWebSearchProvider);
    m_deepseekAdapter         = cfg.deepseekAdapter;

    const QString oldProxyVisionModelId = m_proxyVisionModelId;
    const QString oldProxyVisionPrompt  = m_proxyVisionPrompt;
    m_proxyVisionModelId                = QString::fromStdString(cfg.proxyVisionModelId);
    m_proxyVisionPrompt                 = QString::fromStdString(cfg.proxyVisionPrompt);

    m_capText            = cfg.capText;
    m_capVision          = cfg.capVision;
    m_capAudio           = cfg.capAudio;
    m_capToolCall        = cfg.capToolCall;
    m_capReasoning       = cfg.capReasoning;
    m_capImageGeneration = cfg.capImageGeneration;
    m_capPdf             = cfg.capPdf;
    m_capNativeWebTools  = cfg.capNativeWebTools;
    m_capFileParsing     = cfg.capFileParsing;
    m_capReadUrl         = cfg.capReadUrl;
    m_capSessionTitle    = cfg.capSessionTitle;
    m_capMetaMarker      = cfg.capMetaMarker;
    emit activeModelCapabilitiesChanged();
    emit reasoningEffortChanged();
    if (oldProxyVisionModelId != m_proxyVisionModelId || oldProxyVisionPrompt != m_proxyVisionPrompt)
        emit proxyVisionSettingsChanged();
}

QString ChatBot::getModels() { return QString::fromStdString(m_modelCatalog.modelsJson()); }

QString ChatBot::getModelSummaries() { return QString::fromStdString(m_modelCatalog.modelSummariesJson()); }

QString ChatBot::getModelDetail(const QString& modelId) {
    return QString::fromStdString(m_modelCatalog.modelDetailJson(modelId.toStdString()));
}

bool ChatBot::addModel(const QString& modelJson) {
    const auto result = m_modelCatalog.upsertModelJson(modelJson.toStdString());
    if (!result.ok) {
        warn("添加模型失败：{}", result.error);
        return false;
    }

    if (result.activeAffected) {
        if (const json* active = m_modelCatalog.activeModel()) {
            applyModelConfig(*active);
            emit apiEndpointChanged();
            emit apiKeyChanged();
            emit modelChanged();
            emit apiProtocolChanged();
            emit temperatureChanged();
        }
    }

    saveModels();
    emit modelsChanged();
    info("模型已{}: {}", result.updated ? "更新" : "添加", result.modelId);
    return true;
}

bool ChatBot::removeModel(const QString& modelId) {
    const std::string id     = modelId.toStdString();
    const auto        result = m_modelCatalog.removeModel(id);
    if (!result.ok) {
        warn("删除模型失败：id={} ({})", id, result.error);
        return false;
    }

    if (result.activeChanged && result.hasNextActive) {
        if (const json* active = m_modelCatalog.activeModel()) {
            applyModelConfig(*active);
            emit apiEndpointChanged();
            emit apiKeyChanged();
            emit modelChanged();
            emit apiProtocolChanged();
            emit temperatureChanged();
        }
    }
    if (m_proxyVisionModelId == modelId) {
        m_proxyVisionModelId.clear();
        emit proxyVisionSettingsChanged();
    }
    saveModels();
    emit modelsChanged();
    info("模型已删除: {}", id);
    return true;
}

bool ChatBot::setActiveModel(const QString& modelId) {
    const std::string id = modelId.toStdString();
    if (!m_modelCatalog.setActiveModel(id)) {
        warn("切换模型失败：未找到 id={}", id);
        return false;
    }
    if (const json* active = m_modelCatalog.activeModel()) applyModelConfig(*active);
    saveModels();
    emit modelsChanged();
    emit apiEndpointChanged();
    emit apiKeyChanged();
    emit modelChanged();
    emit apiProtocolChanged();
    emit temperatureChanged();
    info("活动模型已切换为: {}", id);
    return true;
}

QString ChatBot::getActiveModel() { return QString::fromStdString(m_modelCatalog.activeModelJson()); }

QString ChatBot::getActiveModelId() { return QString::fromStdString(m_modelCatalog.activeModelId()); }

QString ChatBot::getLastModelError() { return QString::fromStdString(m_modelCatalog.lastError()); }

int ChatBot::extraParamsMaxBytes() { return kModelExtraParamsMaxBytes; }

bool ChatBot::loadModelsFile() {
    initModels();
    emit modelsChanged();
    return true;
}

// -----------------------------------------------------------------------
// 多提示词管理
// -----------------------------------------------------------------------

void ChatBot::initPrompts() {
    const json aiCfg = mod::Config::getInstance().read("ai");
    if (m_promptCatalog.initFromAiConfig(aiCfg, m_defaultPrompt.toStdString())) {
        info("创建默认提示词配置");
        savePrompts();
    }

    std::string activeContent;
    if (m_promptCatalog.findActiveContent(&activeContent)) {
        const QString old = m_defaultPrompt;
        m_defaultPrompt   = QString::fromStdString(activeContent);
        if (old != m_defaultPrompt) emit defaultPromptChanged();
    }
}

void ChatBot::savePrompts() {
    json aiCfg = mod::Config::getInstance().read("ai");
    m_promptCatalog.writeToAiConfig(aiCfg);
    mod::Config::getInstance().write("ai", aiCfg);
}

QString ChatBot::getPrompts() { return QString::fromStdString(m_promptCatalog.promptsJson()); }

bool ChatBot::addPrompt(const QString& promptJson) {
    const auto result = m_promptCatalog.upsertPromptJson(promptJson.toStdString());
    if (!result.ok) {
        warn("添加提示词失败：缺少必填字段 (id, name) 或 JSON 无效");
        return false;
    }
    savePrompts();
    emit promptsChanged();
    info("提示词已{}: {}", result.updated ? "更新" : "添加", result.promptId);
    return true;
}

bool ChatBot::removePrompt(const QString& promptId) {
    const std::string id     = promptId.toStdString();
    const auto        result = m_promptCatalog.removePrompt(id);
    if (!result.ok) {
        warn("删除提示词失败：未找到 id={}", id);
        return false;
    }
    if (result.activeChanged) {
        const QString old = m_defaultPrompt;
        m_defaultPrompt   = QString::fromStdString(result.newActiveContent);
        if (old != m_defaultPrompt) emit defaultPromptChanged();
    }
    savePrompts();
    emit promptsChanged();
    info("提示词已删除: {}", id);
    return true;
}

bool ChatBot::setActivePrompt(const QString& promptId) {
    const std::string id     = promptId.toStdString();
    const auto        result = m_promptCatalog.setActivePrompt(id);
    if (!result.ok) {
        warn("切换提示词失败：未找到 id={}", id);
        return false;
    }
    const QString old = m_defaultPrompt;
    m_defaultPrompt   = QString::fromStdString(result.activeContent);
    if (old != m_defaultPrompt) emit defaultPromptChanged();
    savePrompts();
    emit promptsChanged();
    info("活动提示词已切换为: {}", id);
    return true;
}

QString ChatBot::getActivePrompt() { return QString::fromStdString(m_promptCatalog.activePromptJson()); }

// -----------------------------------------------------------------------
// 多会话管理
// -----------------------------------------------------------------------

json ChatBot::autoTitleConfig() const {
    const auto ai = mod::Config::getInstance().read("ai");
    if (!ai.is_object() || !ai.contains("auto_title") || !ai["auto_title"].is_object()) return json::object();
    return ai["auto_title"];
}

bool ChatBot::getAutoTitleEnabled() const { return autoTitleEnabledFromConfig(autoTitleConfig()); }

QString ChatBot::getAutoTitleModelId() const { return autoTitleModelIdFromConfig(autoTitleConfig()); }

int ChatBot::getAutoTitleFrequency() const { return autoTitleFrequencyFromConfig(autoTitleConfig()); }

void ChatBot::setAutoTitleConfig(const char* key, const json& value) {
    auto ai = mod::Config::getInstance().read("ai");
    if (!ai.is_object()) return;
    auto cfg         = autoTitleConfig();
    cfg[key]         = value;
    ai["auto_title"] = cfg;
    if (mod::Config::getInstance().write("ai", ai, true)) {
        cancelTitleRequest();
        emit autoTitleSettingsChanged();
    }
}

void ChatBot::setAutoTitleEnabled(bool enabled) { setAutoTitleConfig("enabled", enabled); }
void ChatBot::setAutoTitleModelId(const QString& id) {
    // 原生标题生效期间“标题模型”被冻结为 DeepSeek 原生：这里直接忽略写入，
    // 保证解冻后 ai.auto_title.modelId 仍是用户原来的选择（不是被冻结期覆盖的值）。
    if (getDeepseekSessionTitleActive()) {
        info("忽略标题模型修改：当前由 DeepSeek 原生标题接管（保留原选择）");
        return;
    }
    setAutoTitleConfig("modelId", id.toStdString());
}
void ChatBot::setAutoTitleFrequency(int frequency) {
    setAutoTitleConfig("frequency", normalizeAutoTitleFrequency(frequency));
}

void ChatBot::cancelTitleRequest() { m_autoTitleService.cancel(this); }

void ChatBot::completedRound() {
    const QString sessionId = m_sessionManager.currentSessionId();
    auto*         session   = m_sessionManager.findSession(sessionId);
    if (m_cancelled || m_responseSessionId != sessionId || !session) return;

    const bool hasActiveTools = m_toolTracker.hasBatch() || m_toolTracker.hasActiveNonServerTool();
    const auto result         = recordCompletedRound(
        *session,
        m_responseMessageId,
        hasActiveTools,
        getDeepseekSessionTitleActive(),
        m_autoTitleService.hasNativeTitleRequested(sessionId)
    );
    if (!result.counted) {
        if (result.userId.isEmpty()) {
            debug("Round not counted: session={} 找不到用户消息或尚未完成", sessionId.toStdString());
        } else {
            debug(
                "Round not counted: session={} 该用户消息已计过轮次 (user={})",
                sessionId.toStdString(),
                result.userId.toStdString()
            );
        }
        return;
    }
    if (result.fallbackTitleApplied) emit sessionsChanged();

    saveSessions();
    const int seq = m_requestSeq;
    info(
        "Round completed: session={}, round={}, frequency={}, user={}",
        sessionId.toStdString(),
        result.completedRounds,
        getAutoTitleFrequency(),
        result.userId.toStdString()
    );
    QTimer::singleShot(0, this, [this, sessionId, seq] { requestAutoTitle(sessionId, seq); });
}

void ChatBot::requestAutoTitle(const QString& sessionId, int requestSeq) {
    m_autoTitleService.requestIfDue(this, sessionId, requestSeq);
}

QString ChatBot::getCurrentSessionId() { return m_sessionManager.currentSessionId(); }

QString ChatBot::getSessions() { return m_sessionManager.sessionsJson(); }

bool ChatBot::switchSession(const QString& sessionId) {
    if (!m_sessionManager.contains(sessionId)) {
        warn("切换会话失败：未找到 id={}", sessionId.toStdString());
        return false;
    }
    if (m_sessionManager.currentSessionId() == sessionId) return true;

    // 先收尾旧会话进行中的请求与工具调用
    cancelTitleRequest();
    if (hasActiveWork()) cancelRequest();

    m_sessionManager.switchSession(sessionId);
    saveSessions();
    emit messagesChanged();
    emit sessionSwitched(sessionId);
    // 用量统计跟着会话走：切换到该会话自己的累计值（没有记录就是 0）。
    emit usageStatsChanged();
    // #21-3：切会话后后台预热该会话历史图片缓存。
    if (const auto* session = m_sessionManager.findSession(sessionId)) warmAttachmentCache(*session);
    info("已切换到会话: {}", sessionId.toStdString());
    return true;
}

QString ChatBot::createSession(const QString& title) {
    const auto* existing = m_sessionManager.currentSession();
    if (existing && existing->messages.isEmpty()) {
        cancelRequest();
        // 复用同一个空会话开新对话：用量统计同样归零（“新会话”语义）。
        m_usageTracker.removeSession(existing->id);
        emit usageStatsChanged();
        return existing->id;
    }
    cancelTitleRequest();
    if (hasActiveWork()) cancelRequest();

    const CreateSessionResult created = m_sessionManager.createSession(title);
    // 新会话从零开始统计用量。
    m_usageTracker.removeSession(created.id);
    saveSessions();
    emit messagesChanged();
    emit sessionsChanged();
    emit sessionSwitched(created.id);
    emit usageStatsChanged();
    info("已创建新会话: {} ({})", created.title.toStdString(), created.id.toStdString());
    return created.id;
}

bool ChatBot::deleteSession(const QString& sessionId) {
    const bool isCurrent = (sessionId == m_sessionManager.currentSessionId());
    if (isCurrent) {
        cancelTitleRequest();
        // 删除当前会话前先收尾进行中的请求
        if (hasActiveWork()) cancelRequest();
    }

    const DeleteSessionResult result = m_sessionManager.deleteSession(sessionId);
    if (!result.ok) {
        warn("删除会话失败：未找到 id={}", sessionId.toStdString());
        return false;
    }
    m_usageTracker.removeSession(sessionId);
    AttachmentManager::removeSession(QFileInfo(sessionsFilePath()).absolutePath(), sessionId);
    if (result.wasCurrent) {
        cancelTitleRequest();
        emit messagesChanged();
        emit sessionSwitched(result.newCurrentId);
    }
    emit usageStatsChanged();
    saveSessions();
    emit sessionsChanged();
    info("已删除会话: {}", sessionId.toStdString());
    return true;
}

bool ChatBot::setSessionPreviewTitle(const QString& sessionId, const QString& newTitle) {
    if (!m_sessionManager.setPreviewTitle(sessionId, newTitle)) return false;
    if (QCoreApplication::instance()) m_saveTimer->start();
    emit sessionsChanged();
    return true;
}

bool ChatBot::renameSession(const QString& sessionId, const QString& newTitle) {
    if (!m_sessionManager.contains(sessionId)) {
        warn("重命名会话失败：未找到 id={}", sessionId.toStdString());
        return false;
    }
    if (newTitle.trimmed().isEmpty()) return false;
    if (sessionId == m_sessionManager.currentSessionId()) cancelTitleRequest();
    if (!m_sessionManager.renameSession(sessionId, newTitle)) return false;
    saveSessions();
    emit sessionsChanged();
    info("会话已重命名: {} -> {}", sessionId.toStdString(), newTitle.toStdString());
    return true;
}

QVariantList ChatBot::getSessionMessages(const QString& sessionId) {
    return m_sessionManager.sessionMessagesVariant(sessionId);
}

// -----------------------------------------------------------------------
// 网络搜索（厂商 / Tavily / DeepSeek）
// -----------------------------------------------------------------------

void ChatBot::initSearch() {
    json aiCfg = mod::Config::getInstance().read("ai");
    if (aiCfg.is_null() || !aiCfg.is_object()) return;

    bool migrated = false;
    m_webSearch.initFromAiConfig(aiCfg, &migrated);
    if (migrated) {
        saveSearchConfig();
        info("已迁移旧的 Tavily 配置到 ai.search");
    }

    emit searchConfigChanged();
    emit tavilyConfigChanged();
    info(
        "网络搜索配置已加载, provider={}, enabled={}, configured={}",
        m_webSearch.provider().toStdString(),
        m_webSearch.enabled(),
        searchConfigured()
    );
}

void ChatBot::saveSearchConfig() {
    json aiCfg = mod::Config::getInstance().read("ai");
    m_webSearch.writeToAiConfig(aiCfg);
    mod::Config::getInstance().write("ai", aiCfg, true);
}

bool ChatBot::searchConfigured() const { return m_webSearch.configured(m_apiKey); }

bool ChatBot::getNativeSearchActive() const {
    // DeepSeek 原生联网工具同样接管上层搜索服务：开启后上层「搜索服务」冻结为「DeepSeek 原生」，
    // 用户原来的 provider 选择只保留在配置里、不做任何改写，所以切回别的模型或关掉该能力就自动解冻。
    // 适配生效时只认“模型原生联网工具”这一个开关，避免残留的 nativeWebSearchEnabled 造成假冻结。
    if (deepseekAdapterActive()) return m_capNativeWebTools;
    return usesResponsesApi() && m_nativeWebSearchEnabled;
}

// -----------------------------------------------------------------------
// DeepSeek 官方 API 适配
// -----------------------------------------------------------------------

bool ChatBot::deepseekAdapterActive() const {
    return isDeepSeekAdapterActive(m_deepseekAdapter, m_apiEndpoint);
}

bool ChatBot::getDeepseekAdapterActive() const { return deepseekAdapterActive(); }
bool ChatBot::getDeepseekWebToolsActive() const { return deepseekAdapterActive() && m_capNativeWebTools; }
bool ChatBot::getDeepseekSessionTitleActive() const { return deepseekAdapterActive() && m_capSessionTitle; }
bool ChatBot::getFileParsingActive() const { return deepseekAdapterActive() && m_capFileParsing; }

bool ChatBot::deepseekCitationStrippingActive() const {
    // 只有联网工具/阅读链接的回答才需要剥内联角标；普通模型（含数学、数组内容）行为保持不变。
    return deepseekAdapterActive() && (m_capNativeWebTools || m_capReadUrl);
}

QString ChatBot::sanitizeAnswerText(const QString& text) const {
    if (text.isEmpty() || !deepseekCitationStrippingActive()) return text;
    return stripInlineCitationMarkers(text);
}

bool ChatBot::nativeTitleRequestWanted() const {
    const QString sessionId = m_sessionManager.currentSessionId();
    const auto*   session   = m_sessionManager.findSession(sessionId);
    if (!session) return false;
    return m_autoTitleService.isNativeTitleWanted(sessionId, *session, getDeepseekSessionTitleActive());
}

void ChatBot::applyNativeSessionTitle(const QString& title) {
    auto* session = m_sessionManager.currentSession();
    if (!session || !applyNativeSessionTitleToSession(*session, title)) return;
    saveSessions();
    emit sessionsChanged();
    info("已应用 DeepSeek 原生会话标题: {}", session->title.toStdString());
}

void ChatBot::setNativeSearchEnabled(bool v) {
    if (!m_webSearch.setNativeEnabled(v)) return;
    saveSearchConfig();
    emit searchConfigChanged();
}

bool ChatBot::searchToolAvailable() const {
    // 厂商搜索接管当前模型的搜索；保留外部服务配置，供切回其他模型时使用。
    return !getNativeSearchActive() && m_capToolCall && m_webSearch.enabled() && searchConfigured();
}

void ChatBot::setSearchProvider(const QString& provider) {
    // 上层「搜索服务」被模型原生联网工具冻结期间忽略切换（UI 也不可点选），
    // 这样解冻后 ai.search.provider 仍是用户原来的选择，不需要备份/还原。
    if (getDeepseekWebToolsActive()) {
        info("忽略搜索服务切换：当前由 DeepSeek 原生联网工具接管（保留原选择）");
        return;
    }
    if (!m_webSearch.setProvider(provider)) return;
    saveSearchConfig();
    emit searchConfigChanged();
    emit tavilyConfigChanged();
}

void ChatBot::setSearchEnabled(bool v) {
    if (!m_webSearch.setEnabled(v)) return;
    saveSearchConfig();
    emit searchConfigChanged();
    emit tavilyConfigChanged();
}

void ChatBot::setSearchCount(int count) {
    if (!m_webSearch.setCount(count)) return;
    saveSearchConfig();
    emit searchConfigChanged();
    emit tavilyConfigChanged();
}

// 旧属性：只映射 Tavily，保留给旧版资源库
void ChatBot::setTavilyEnabled(bool v) {
    m_webSearch.setTavilyEnabled(v);
    saveSearchConfig();
    emit searchConfigChanged();
    emit tavilyConfigChanged();
}

QString ChatBot::getSearchConfig() { return m_webSearch.configJson(); }

void ChatBot::setSearchConfig(const QString& configJson) {
    if (!m_webSearch.applyConfigJson(configJson)) return;
    saveSearchConfig();
    emit searchConfigChanged();
    emit tavilyConfigChanged();
    info("网络搜索配置已保存");
}

QString ChatBot::getTavilyConfig() { return m_webSearch.tavilyConfigJson(); }

void ChatBot::setTavilyConfig(const QString& configJson) {
    if (!m_webSearch.applyTavilyConfigJson(configJson)) return;
    saveSearchConfig();
    emit searchConfigChanged();
    emit tavilyConfigChanged();
    info("Tavily 配置已保存");
}

void ChatBot::dispatchToolCalls(const QString& toolCallsJson) {
    if (m_cancelled) return;
    const auto doc = QJsonDocument::fromJson(toolCallsJson.toUtf8());
    if (!doc.isArray()) {
        finishOutstandingTools("error", "工具调用格式无效");
        emit toolCallReceived(toolCallsJson);
        emit errorOccurred("工具调用格式无效，本次没有执行");
        return;
    }
    m_toolTracker.clearBatch();
    QSet<QString> invalidIds;
    auto          calls = ToolCallTracker::repairToolCallIds(doc.array(), m_responseMessageId, &invalidIds);
    // Register every entry before any synchronous rejection can resolve the batch.
    for (int i = 0; i < calls.size(); ++i) {
        const auto call = calls[i].toObject();
        const auto id   = call["id"].toString();
        prepareTool(i, call);
        m_toolTracker.registerBatchEntry(id, call["function"].toObject()["name"].toString());
    }
    // Store repaired IDs only locally and in the API's own tool_calls field.
    const QString currentSessionId = m_sessionManager.currentSessionId();
    m_sessionManager.updateMessageToolCallsAndStates(
        currentSessionId,
        m_responseMessageId,
        QString::fromUtf8(QJsonDocument(calls).toJson(QJsonDocument::Compact)),
        m_toolTracker.states()
    );
    emit toolCallReceived(toolCallsJson);
    const ToolCallDispatchContext dispatchCtx{
        m_toolsEnabled,
        m_capToolCall,
        searchToolAvailable(),
        getShellToolEnabled(),
        shellPolicyConfig(),
    };
    for (const auto& value : calls) {
        if (m_cancelled) break;
        const auto call     = value.toObject();
        const auto id       = call["id"].toString();
        const auto decision = evaluateToolCallDispatch(dispatchCtx, call, invalidIds.contains(id));
        switch (decision.action) {
        case ToolCallDispatchAction::Reject:
            if (decision.isShell && !decision.shellDecision.reason.empty()) {
                warn(
                    "Shell 策略拒绝 [{}], mode={}, code={}, reason={}",
                    decision.id.toStdString(),
                    mod::shell::toolModeName(m_shellExecutor.mode()),
                    mod::shell::decisionCodeName(decision.shellDecision.code),
                    decision.shellDecision.reason
                );
            }
            updateTool(decision.id, "error", decision.failure, decision.failure);
            submitToolResultBatched(decision.id, decision.name, decision.failure);
            if (decision.isShell)
                emit shellCommandFinished(decision.id, false, decision.failure, decision.rawArguments);
            break;
        case ToolCallDispatchAction::WebSearch:
            executeWebSearch(decision.id, decision.argument);
            break;
        case ToolCallDispatchAction::ShellConfirm:
            // 只有 confirm 模式逐条询问；其余开启模式直接执行或拒绝。
            m_shellExecutor.addPending(decision.id, decision.argument);
            break;
        case ToolCallDispatchAction::ShellAutoEnqueue: {
            // 无需逐条确认：策略放行后入队，仍受并发/超时/输出/取消约束。
            updateTool(
                decision.id,
                "pending",
                "自动执行（" + getShellMode() + "）：" + QString::fromStdString(decision.shellDecision.summary),
                decision.argument
            );
            QueuedShellExec request;
            request.toolCallId = decision.id;
            request.command    = decision.argument;
            request.sessionId  = currentSessionId;
            request.batchId    = m_responseMessageId;
            request.requestSeq = m_requestSeq;
            request.automatic  = true;
            info(
                "Shell automatic 放行 [{}], code={}, summary={}",
                decision.id.toStdString(),
                mod::shell::decisionCodeName(decision.shellDecision.code),
                decision.shellDecision.summary
            );
            m_shellExecutor.enqueue(request);
            break;
        }
        }
    }
    // All unavailable calls still have results and a visible terminal state.
    saveSessions();
    if (calls.isEmpty()) {
        finishOutstandingTools("error", "工具调用为空");
        emit errorOccurred("工具调用为空，本次没有执行");
    }
}

void ChatBot::executeWebSearch(const QString& toolCallId, const QString& query) {
    m_webSearch.execute(this, toolCallId, query);
}


// -----------------------------------------------------------------------
// Shell Tool
// -----------------------------------------------------------------------

void ChatBot::initShellTool() {
    m_shellExecutor.initFromAiConfig(mod::Config::getInstance().read("ai"));
}

void ChatBot::persistShellToolConfig() {
    json aiCfg = mod::Config::getInstance().read("ai");
    m_shellExecutor.writeToAiConfig(aiCfg);
    if (!mod::Config::getInstance().write("ai", aiCfg, true)) {
        warn("Shell tool 配置写入失败（ai 配置节不可写），本次修改仅保留在内存中");
    }
}

mod::shell::PolicyConfig ChatBot::shellPolicyConfig() const { return m_shellExecutor.policyConfig(); }

QString ChatBot::auditShellCommand(const QString& command) { return m_shellExecutor.auditCommand(command); }

void ChatBot::setShellToolEnabled(bool v) {
    // 旧接口只映射到 confirm：要 automatic 必须显式 setShellMode("automatic")。
    setShellMode(v ? "confirm" : "off");
}

void ChatBot::setShellMode(const QString& mode) {
    if (m_shellExecutor.setMode(mode)) persistShellToolConfig();
}

QString ChatBot::getShellToolConfig() { return m_shellExecutor.configJson(); }

void ChatBot::setShellToolConfig(const QString& configJson) {
    m_shellExecutor.applyConfigJson(configJson);
    persistShellToolConfig();
}

void ChatBot::approveShellCommand(const QString& toolCallId) {
    m_shellExecutor.approve(toolCallId, m_sessionManager.currentSessionId(), m_responseMessageId, m_requestSeq);
}

void ChatBot::denyShellCommand(const QString& toolCallId) { m_shellExecutor.deny(toolCallId); }

bool ChatBot::isShellRequestCurrent(const QueuedShellExec& request) const {
    return request.requestSeq == m_requestSeq && request.sessionId == m_sessionManager.currentSessionId()
        && request.batchId == m_responseMessageId;
}

void ChatBot::abortAllShellExecs(const QString& reason) { m_shellExecutor.abortAll(reason); }


// -----------------------------------------------------------------------
// 数学公式渲染
// -----------------------------------------------------------------------

QString ChatBot::getMathServerPath() const { return m_mathRuntime ? m_mathRuntime->path() : QString(); }
bool ChatBot::getMathRenderEnabled() const { return m_mathRuntime && m_mathRuntime->enabled(); }
bool ChatBot::getMathServerInstalled() const { return m_mathRuntime && m_mathRuntime->installed(); }
QString ChatBot::getMathServerStatus() const { return m_mathRuntime ? m_mathRuntime->status() : QString(); }
bool ChatBot::getMathServerRunning() const { return m_mathRuntime && m_mathRuntime->running(); }

bool ChatBot::startMathServer() { return m_mathRuntime && m_mathRuntime->start(); }
bool ChatBot::startManagedMathServer() { return startMathServer(); }
void ChatBot::initMathRender() {
    if (!m_mathRuntime) {
        m_mathRuntime = new MathServerRuntime(mod::util::getUpdateDirectory() + "/active/mathjax/mathjax-server",
            [](const QJsonObject& settings) {
                auto aiCfg = mod::Config::getInstance().read("ai");
                if (!aiCfg.is_object()) aiCfg = json::object();
                aiCfg["math_render"] = json::parse(QJsonDocument(settings).toJson(QJsonDocument::Compact).toStdString());
                return mod::Config::getInstance().write("ai", std::move(aiCfg), true);
            }, this);
        m_mathRuntime->changed = [this]() { emit mathServerStateChanged(); };
        m_mathRuntime->selectionChanged = [this]() { emit mathRenderConfigChanged(); };
        m_mathRuntime->failed = [this](const QString& reason) {
            warn("Formula renderer: {}", reason.toStdString());
            emit errorOccurred(reason);
        };
    }
    const auto aiCfg = mod::Config::getInstance().read("ai");
    QJsonObject settings;
    if (aiCfg.is_object() && aiCfg.contains("math_render") && aiCfg["math_render"].is_object())
        settings = QJsonDocument::fromJson(QByteArray::fromStdString(aiCfg["math_render"].dump())).object();
    m_mathRuntime->load(settings);
    // 公式服务冷启动要拉起 Node/MathJax 并做字体探测；用户打开 AI 页再启动的话，
    // 第一条公式经常正好撞上启动窗口。只在用户已启用公式渲染时，于界面稳定后预热。
    if (getMathRenderEnabled() && m_mathRuntime->installed()) {
        QTimer::singleShot(4000, this, [this]() {
            if (m_mathRuntime && getMathRenderEnabled() && m_mathRuntime->installed() && !m_mathRuntime->running())
                startMathServer();
        });
    }
    info("Math render config loaded, enabled={}, path={}", getMathRenderEnabled(), getMathServerPath().toStdString());
}

void ChatBot::setMathRenderEnabled(bool value) {
    if (!m_mathRuntime || !m_mathRuntime->setEnabled(value)) return;
    if (value) startMathServer();
}

void ChatBot::setBubbleRenderMode(const QString& mode) {
    if (mode != "full" && mode != "basic" && mode != "plain") return;
    if (m_bubbleRenderMode == mode) return;

    m_bubbleRenderMode = mode;
    json aiCfg         = mod::Config::getInstance().read("ai");
    if (aiCfg.is_null()) aiCfg = json::object();
    aiCfg["bubble_render_mode"] = mode.toStdString();
    mod::Config::getInstance().write("ai", aiCfg, true);
    emit bubbleRenderModeChanged();
}

QString ChatBot::getMathRenderConfig() {
    return m_mathRuntime ? QString::fromUtf8(QJsonDocument(m_mathRuntime->config()).toJson(QJsonDocument::Indented)) : "{}";
}

void ChatBot::setMathRenderConfig(const QString& configJson) {
    const auto document = QJsonDocument::fromJson(configJson.toUtf8());
    if (!document.isObject() || !m_mathRuntime || !m_mathRuntime->update(document.object())) return;
    if (getMathRenderEnabled()) startMathServer();
}

} // namespace mod::chatbot
