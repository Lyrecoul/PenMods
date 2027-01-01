// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "chatbot/Backend.h"

#include "chatbot/ActiveModelState.h"
#include "chatbot/AttachmentManager.h"
#include "chatbot/AttachmentPipeline.h"
#include "chatbot/AutoTitleService.h"
#include "chatbot/BalanceClient.h"
#include "chatbot/ContextCompactor.h"
#include "chatbot/HttpRequestRunner.h"
#include "chatbot/MarkdownParser.h"
#include "chatbot/MathServerRuntime.h"
#include "chatbot/MessageComposer.h"
#include "chatbot/ModelCatalog.h"
#include "chatbot/ModelConfig.h"
#include "chatbot/PdfAttachmentResolver.h"
#include "chatbot/PromptCatalog.h"
#include "chatbot/RequestBuilder.h"
#include "chatbot/SessionManager.h"
#include "chatbot/StreamSession.h"
#include "chatbot/ToolCoordinator.h"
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
#include <QSaveFile>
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
    return m_usageTracker.usageStats(m_sessionManager.currentSessionId(), m_activeModel.maxContextSize());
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

    if (html) {
        // QTextDocument/QFont are GUI-thread-only; never call markdownToHtml() on m_markdownPool.
        QPointer<ChatBot> guard(this);
        QMetaObject::invokeMethod(
            this,
            [guard, markdown, requestId]() {
                if (!guard) return;
                {
                    QMutexLocker lock(&guard->m_markdownRequestsMutex);
                    if (!guard->m_markdownRequests.remove(requestId)) return;
                }
                const QString rendered = guard->markdownToHtml(markdown);
                emit guard->markdownHtmlParsed(requestId, rendered);
            },
            Qt::QueuedConnection
        );
        return;
    }

    QPointer<ChatBot> guard(this);
    m_markdownPool.start(
        makeMarkdownTask([guard, markdown, requestId]() {
            if (!guard) return;
            {
                QMutexLocker lock(&guard->m_markdownRequestsMutex);
                if (!guard->m_markdownRequests.contains(requestId)) return;
            }

            const QString blocksJson =
                QString::fromUtf8(QJsonDocument(MarkdownParser::parse(markdown)).toJson(QJsonDocument::Compact));
            if (!guard) return;
            {
                QMutexLocker lock(&guard->m_markdownRequestsMutex);
                if (!guard->m_markdownRequests.remove(requestId)) return;
            }
            QMetaObject::invokeMethod(
                guard.data(),
                [guard, requestId, blocksJson]() {
                    if (!guard) return;
                    emit guard->markdownParsed(requestId, blocksJson);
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
  m_temperature(0.7),
  m_defaultPrompt("你是一个有用的助手，使用中文回复用户的问题。"),
  m_isStreaming(true),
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
        if (m_mathRuntime) {
            connect(
                QCoreApplication::instance(),
                &QCoreApplication::aboutToQuit,
                m_mathRuntime,
                &MathServerRuntime::stop,
                Qt::UniqueConnection
            );
        }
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
    searchCallbacks.fallbackApiKey = [this]() { return m_activeModel.apiKey(); };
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
        return spec.endpoint == m_activeModel.apiEndpoint() && spec.model == m_activeModel.model()
            && spec.protocol == m_activeModel.apiProtocol() && spec.apiKey == m_activeModel.apiKey()
            && spec.transport == pdfTransport();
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
    balanceCallbacks.currentEndpoint = [this]() { return m_activeModel.apiEndpoint(); };
    balanceCallbacks.currentApiKey   = [this]() { return m_activeModel.apiKey(); };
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
            m_activeModel.apiEndpoint(),
            m_activeModel.apiKey(),
            m_activeModel.model(),
            m_activeModel.maxContextSize(),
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
    streamCallbacks.onFinishIncompleteTools  = [this]() { m_toolCoordinator.finishIncompleteStreamTools(); };
    streamCallbacks.hasToolStates            = [this]() { return m_toolCoordinator.hasStates(); };
    streamCallbacks.onError                  = [this](const QString& err) { emit errorOccurred(err); };
    streamCallbacks.onStreamEnd              = [this]() { emit streamEnd(); };
    streamCallbacks.logInfo                  = [this](const std::string& msg) { info("{}", msg); };
    streamCallbacks.logWarn                  = [this](const std::string& msg) { warn("{}", msg); };
    m_streamSession.setCallbacks(std::move(streamCallbacks));

    ToolCoordinator::Callbacks toolCallbacks;
    toolCallbacks.isCancelled           = [this]() { return m_cancelled; };
    toolCallbacks.currentSessionId      = [this]() { return m_sessionManager.currentSessionId(); };
    toolCallbacks.responseSessionId     = [this]() { return m_responseSessionId; };
    toolCallbacks.responseMessageId     = [this]() { return m_responseMessageId; };
    toolCallbacks.requestSeq            = [this]() { return m_requestSeq; };
    toolCallbacks.streamBufferLength    = [this]() { return m_streamSession.streamBuffer().size(); };
    toolCallbacks.reasoningBufferLength = [this]() { return m_streamSession.reasoningBuffer().size(); };
    toolCallbacks.findMessageOffsets    = [this](const QString& sid, const QString& mid, int* ans, int* rsn) {
        return m_sessionManager.findMessageOffsets(sid, mid, ans, rsn);
    };
    toolCallbacks.syncMessageToolStates = [this](const QString& sid, const QString& mid, const QVariantList& st) {
        return m_sessionManager.updateMessageToolStates(sid, mid, st);
    };
    toolCallbacks.syncMessageToolCallsAndStates =
        [this](const QString& sid, const QString& mid, const QString& callsJson, const QVariantList& st) {
            return m_sessionManager.updateMessageToolCallsAndStates(sid, mid, callsJson, st);
        };
    toolCallbacks.commitToolResults =
        [this](const QVector<ToolCallEntry>& entries, bool emitBatchFlushed, bool makeFollowUpRequest) {
            for (const auto& entry : entries) {
                MessageData toolMsg;
                toolMsg.role       = QStringLiteral("tool");
                toolMsg.toolCallId = entry.id;
                toolMsg.content    = entry.result;
                currentMessages().append(toolMsg);
            }
            const QJsonArray apiMessages = makeFollowUpRequest ? buildApiMessagesFromHistory() : QJsonArray{};
            if (auto* session = m_sessionManager.currentSession()) {
                session->updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
            }
            saveSessions();
            emit messagesChanged();
            if (emitBatchFlushed) emit toolBatchFlushed();
            if (makeFollowUpRequest) makeApiRequest(apiMessages);
        };
    toolCallbacks.saveSessions        = [this]() { saveSessions(); };
    toolCallbacks.onToolStateChanged  = [this](const QVariantMap& st) { emit toolStateChanged(st); };
    toolCallbacks.onToolStatesChanged = [this]() { emit toolStatesChanged(); };
    toolCallbacks.onToolCallReceived  = [this](const QString& tc) { emit toolCallReceived(tc); };
    toolCallbacks.onError             = [this](const QString& err) { emit errorOccurred(err); };
    toolCallbacks.onExecuteWebSearch  = [this](const QString& id, const QString& q) { executeWebSearch(id, q); };
    toolCallbacks.onShellAddPending   = [this](const QString& id, const QString& cmd) {
        m_shellExecutor.addPending(id, cmd);
    };
    toolCallbacks.onShellAutoEnqueue =
        [this](const QString& id, const QString& cmd, const QString& sid, const QString& batchId, int seq) {
            QueuedShellExec request;
            request.toolCallId = id;
            request.command    = cmd;
            request.sessionId  = sid;
            request.batchId    = batchId;
            request.requestSeq = seq;
            request.automatic  = true;
            m_shellExecutor.enqueue(request);
        };
    toolCallbacks.onShellCommandFinished =
        [this](const QString& id, bool ok, const QString& summary, const QString& rawArgs) {
            emit shellCommandFinished(id, ok, summary, rawArgs);
        };
    toolCallbacks.logInfo = [this](const std::string& msg) { info("{}", msg); };
    toolCallbacks.logWarn = [this](const std::string& msg) { warn("{}", msg); };
    m_toolCoordinator.setCallbacks(std::move(toolCallbacks));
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
        {m_activeModel.capVision(), getCapAudio(), AttachmentManager::requestUrl},
        userText,
        userParts
    );
}

QJsonArray ChatBot::buildApiMessagesFromHistory() {
    return mod::chatbot::buildApiMessagesFromHistory(
        currentMessages(),
        m_defaultPrompt,
        {m_activeModel.capVision(), getCapAudio(), AttachmentManager::requestUrl}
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

bool ChatBot::isAvailable() { return !m_activeModel.apiKey().isEmpty(); }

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

    OutgoingMediaOptions opts;
    opts.capPdf            = getCapPdf();
    opts.fileParsingActive = getFileParsingActive();
    opts.capAudio          = getCapAudio();
    opts.usesResponsesApi  = usesResponsesApi();
    opts.capVision         = m_activeModel.capVision();
    opts.hasVisionProxy    = !m_activeModel.proxyVisionModelId().isEmpty();

    OutgoingMediaPrep prep = prepareOutgoingMedia(mediaParts, opts);
    if (!prep.ok) {
        emit errorOccurred(prep.error);
        return;
    }
    if (prep.droppedAudioCount > 0) {
        showToast(QString("当前模型不支持音频，已忽略 %1 个音频附件").arg(prep.droppedAudioCount).toStdString());
    }
    if (!prep.binaryFiles.isEmpty()) {
        showToast(QString("%1 个附件不是有效的 UTF-8 文本，未发送").arg(prep.binaryFiles.size()).toStdString());
    }
    if (!prep.failedFiles.isEmpty()) {
        warn("附件未发送给模型: {}", prep.failedFiles.join("、").toStdString());
        showToast(QString("%1 个附件未发送，请检查权限或大小").arg(prep.failedFiles.size()).toStdString());
    }
    if (prep.delegateToVisionProxy) {
        const int     requestSeq = ++m_requestSeq;
        const QString sessionId  = m_sessionManager.currentSessionId();

        abortActiveReplies();
        m_cancelled = false;
        emit proxyVisionStarted();
        callVisionProxy(message, prep.parts, sessionId, requestSeq);
        return;
    }
    if (prep.strippedImagesWithoutVision) {
        showToast("当前模型不支持视觉，已仅发送文字");
    }

    finishMediaMessage(message, prep.parts, message, m_sessionManager.currentSessionId());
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

    const QString      attachmentRoot = QFileInfo(sessionsFilePath()).absolutePath();
    ComposedSendResult composed       = composeSentUserMessage(
        message,
        parts,
        effectiveMessage,
        localOnlyParts,
        attachmentRoot,
        sessionId,
        getCapPdf()
    );
    for (const auto& w : composed.imageWarnings) warn("保存图片附件失败: {}", w.toStdString());
    if (!composed.ok) {
        emit errorOccurred(composed.error);
        return;
    }

    // Build API messages from the original unpersisted parts (before inline image URLs are moved to disk).
    const QJsonArray apiMessages = buildApiMessages(session->messages, composed.requestText, parts);

    session->messages.append(std::move(composed.userMessage));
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
    const std::string proxyId = m_activeModel.proxyVisionModelId().toStdString();
    m_visionProxy.analyze(
        this,
        proxyId,
        m_modelCatalog.findModel(proxyId),
        m_activeModel.proxyVisionPrompt(),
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
    message.toolStates = m_toolCoordinator.states();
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
    if (!m_streamSession.hasBufferedContent() && !m_toolCoordinator.hasStates()) return;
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
    return m_toolCoordinator.collectToolStates(currentMessages(), hasForegroundReplies());
}

void ChatBot::publishTool(QVariantMap state) { m_toolCoordinator.publishTool(std::move(state)); }

void ChatBot::prepareTool(int index, const QJsonObject& call) { m_toolCoordinator.prepareTool(index, call); }

void ChatBot::updateTool(const QString& callId, const QString& status, const QString& text, const QString& result) {
    m_toolCoordinator.updateTool(callId, status, text, result);
}

void ChatBot::finishOutstandingTools(const QString& status, const QString& reason) {
    m_toolCoordinator.finishOutstanding(status, reason);
}

void ChatBot::updateServerTool(const QJsonObject& item, const QString& status) {
    m_toolCoordinator.updateServerTool(item, status);
}

void ChatBot::submitToolResult(const QString& toolCallId, const QString& toolName, const QString& result) {
    Q_UNUSED(toolName);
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
    m_toolCoordinator.submitResultBatched(this, toolCallId, result);
}

// 把尚未落库的工具调用结果补进历史
void ChatBot::resolvePendingToolCalls(const QString& reason) { m_toolCoordinator.resolvePending(reason); }

// -----------------------------------------------------------------------
// Responses API conversion
// -----------------------------------------------------------------------

bool ChatBot::usesResponsesApi() const { return m_activeModel.usesResponsesApi(); }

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
    return hasForegroundReplies() || m_toolCoordinator.hasBatch() || m_shellExecutor.hasPending()
        || m_shellExecutor.hasActive() || m_shellExecutor.hasQueued();
}

PdfTransport ChatBot::pdfTransport() const { return m_activeModel.pdfTransport(); }

bool ChatBot::getCapPdf() const { return m_activeModel.capPdf(); }

void ChatBot::makeApiRequest(const QJsonArray& messages) {
    // 递增序列号使旧请求的回调自动失效
    int seq = ++m_requestSeq;

    abortActiveReplies();

    m_cancelled         = false;
    m_responseMessageId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    m_responseSessionId = m_sessionManager.currentSessionId();
    m_toolCoordinator.beginRequest();
    m_streamSession.beginRequest(usesResponsesApi());

    // 用量统计：清空本轮暂存快照和计时；对外数值保持上一轮完成值
    // （生成过程中查看用量显示的是上一轮缓存/速率，不会跳 0），本轮成功完成后再提交。
    m_usageTracker.beginRequest();

    if (m_activeModel.apiKey().isEmpty()) {
        emit errorOccurred("API 密钥未设置\n请进入「设置」页面配置有效的 API 密钥后重试");
        return;
    }

    PdfAttachmentResolver::RequestSpec spec;
    spec.messages  = messages;
    spec.transport = pdfTransport();
    spec.endpoint  = m_activeModel.apiEndpoint();
    spec.model     = m_activeModel.model();
    spec.protocol  = m_activeModel.apiProtocol();
    spec.apiKey    = m_activeModel.apiKey();
    spec.seq       = seq;
    m_pdfResolver.resolve(this, std::move(spec));
}

void ChatBot::postApiRequest(const QJsonArray& messages, int seq, bool hasPdf) {
    const bool deepseekAdapter    = deepseekAdapterActive();
    const bool requestNativeTitle = nativeTitleRequestWanted();

    const ChatRequestOptions opts = m_activeModel.buildChatRequestOptions(
        m_isStreaming,
        m_toolsEnabled,
        m_webSearch.nativeEnabled(),
        m_webSearch.enabled(),
        searchConfigured(),
        getShellToolEnabled(),
        m_shellExecutor.mode(),
        requestNativeTitle,
        hasPdf
    );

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
    input.endpoint         = m_activeModel.apiEndpoint();
    input.apiKey           = m_activeModel.apiKey();
    input.model            = m_activeModel.model();
    input.seq              = seq;
    input.maxContextSize   = m_activeModel.maxContextSize();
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

void ChatBot::logCachePrefix(const QJsonObject& requestBody) {
    const QJsonArray wireMessages = requestBody.value(usesResponsesApi() ? "input" : "messages").toArray();
    const PrefixDiff diff         = m_prefixTracker.observe(
        m_sessionManager.currentSessionId(),
        m_activeModel.apiProtocol() + QLatin1Char('|') + m_activeModel.model(),
        wireMessages,
        requestBody.value(QLatin1String("tools"))
    );
    const bool expectedRewrite = m_prefixRewriteExpected;
    m_prefixRewriteExpected    = false;

    const PrefixDiffLog formatted = formatPrefixDiffLog(diff, expectedRewrite);
    switch (formatted.level) {
    case PrefixLogLevel::Debug:
        debug("{}", formatted.message);
        break;
    case PrefixLogLevel::Info:
        info("{}", formatted.message);
        break;
    case PrefixLogLevel::Warn:
        warn("{}", formatted.message);
        break;
    }
}

void ChatBot::sendApiRequest(const QJsonObject& requestBody, int seq, bool restrictRedirect, bool requestNativeTitle) {
    QJsonDocument requestDoc(requestBody);
    QByteArray    requestData = requestDoc.toJson(QJsonDocument::Compact);
    debug(
        "发送 API 请求: model={}, messages={}, payload={} bytes",
        m_activeModel.model().toStdString(),
        requestBody.value(usesResponsesApi() ? "input" : "messages").toArray().size(),
        requestData.size()
    );

    // 历史结构摘要，只含计数/协议/模型 id（不含密钥与正文）：接口回 400 时和错误详情
    // 一起写日志，用来区分"本地历史损坏"还是"参数/能力不被该模型接受"。
    m_streamSession.setLastRequestFacts(buildRequestFacts(
        requestBody,
        m_activeModel.model(),
        usesResponsesApi(),
        requestData.size(),
        m_streamSession.lastSanitizeRepairs()
    ));

    // 前缀指纹（只读诊断）：逐条比较与上次请求的短哈希，日志说明本轮前缀能复用多少、
    // 从第几条开始失效。开销是每条消息一次短哈希（超长 base64 会折叠），不影响请求内容。
    logCachePrefix(requestBody);

    HttpRequestOptions reqOpts;
    reqOpts.contentType    = QStringLiteral("application/json");
    reqOpts.bearerToken    = m_activeModel.apiKey().toUtf8();
    reqOpts.redirectPolicy = restrictRedirect ? QNetworkRequest::SameOriginRedirectPolicy
                                              : QNetworkRequest::NoLessSafeRedirectPolicy;
    QNetworkReply* reply =
        m_networkManager->post(HttpRequestRunner::buildRequest(QUrl(m_activeModel.apiEndpoint()), reqOpts), requestData);
    if (requestNativeTitle) m_autoTitleService.markNativeTitleRequested(m_sessionManager.currentSessionId());
    reply->setProperty("penmodsNativeTitleRequested", requestNativeTitle);
    m_httpRunner.track(reply, false);

    // 流式与非流式都要发 streamStart：QML 用它复位 streamThrottle（endProcessed 等），
    // 否则一次流式回复之后再发非流式请求时 messageReceived 会被 endProcessed 挡住，
    // 回复不显示。注意非流式路径不发 streamEnd，只有 finishStream() 会发。
    emit streamStart();

    // Capture protocol/stream flags at launch so mid-flight config edits cannot corrupt active reply handling.
    const bool   isStream    = m_isStreaming;
    const bool   isResponses = usesResponsesApi();
    constexpr qint64 kMaxNonStreamBytes = 8 * 1024 * 1024;
    constexpr int    kIdleTimeoutMs     = 90000;

    auto bodyBuffer = std::make_shared<QByteArray>();
    auto tooLarge   = std::make_shared<bool>(false);
    auto timedOut   = std::make_shared<bool>(false);

    auto* watchdog = new QTimer(reply);
    watchdog->setSingleShot(true);
    watchdog->setInterval(kIdleTimeoutMs);
    connect(watchdog, &QTimer::timeout, reply, [reply, timedOut]() {
        *timedOut = true;
        reply->abort();
    });
    watchdog->start();

    if (!isStream) {
        reply->setReadBufferSize(kMaxNonStreamBytes + 1);
    }

    connect(reply, &QNetworkReply::finished, this, [this, reply, seq, isStream, isResponses, watchdog, bodyBuffer, tooLarge, timedOut]() {
        watchdog->stop();
        if (seq != m_requestSeq) {
            m_httpRunner.untrack(reply);
            reply->deleteLater();
            return;
        }
        if (isStream) {
            const QByteArray trailing = reply->readAll();
            if (!trailing.isEmpty()) m_streamSession.feedChunk(trailing);
        } else {
            const QByteArray trailing = reply->readAll();
            if (*tooLarge || bodyBuffer->size() + trailing.size() > kMaxNonStreamBytes) {
                *tooLarge = true;
            } else {
                bodyBuffer->append(trailing);
            }
        }
        m_httpRunner.untrack(reply);
        if (!isStream && (*tooLarge || *timedOut)) {
            StreamSession::ReplyOutcome outcome;
            outcome.isStream             = false;
            outcome.usesResponsesApi     = isResponses;
            outcome.error                = QNetworkReply::TimeoutError;
            outcome.httpStatus           = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            outcome.errorString          = *timedOut ? QStringLiteral("请求超时（长时间未收到响应）")
                                                     : QStringLiteral("响应体超过 8 MiB 上限");
            outcome.nativeTitleRequested = reply->property("penmodsNativeTitleRequested").toBool();
            reply->deleteLater();
            m_streamSession.handleFinished(outcome);
            return;
        }
        if (!isStream) {
            reply->setProperty("penmodsBufferedBody", *bodyBuffer);
        }
        handleNetworkReply(reply, isStream, isResponses);
    });

    if (isStream) {
        m_streamSession.beginStream(isResponses, requestNativeTitle);
        connect(reply, &QNetworkReply::readyRead, this, [this, reply, seq, watchdog]() {
            if (seq != m_requestSeq) return;
            const QByteArray chunk = reply->readAll();
            if (!chunk.isEmpty()) {
                watchdog->start();
                m_streamSession.feedChunk(chunk);
            }
        });
    } else {
        connect(reply, &QNetworkReply::readyRead, this, [this, reply, seq, watchdog, bodyBuffer, tooLarge]() {
            if (seq != m_requestSeq) return;
            const QByteArray chunk = reply->readAll();
            if (!chunk.isEmpty()) watchdog->start();
            if (*tooLarge || bodyBuffer->size() + chunk.size() > kMaxNonStreamBytes) {
                *tooLarge = true;
                reply->abort();
                return;
            }
            bodyBuffer->append(chunk);
        });
    }
}

// -----------------------------------------------------------------------
// handleNetworkReply
// -----------------------------------------------------------------------

void ChatBot::handleNetworkReply(QNetworkReply* reply, bool isStream, bool isResponses) {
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
    outcome.usesResponsesApi     = isResponses;
    outcome.nativeTitleRequested = reply->property("penmodsNativeTitleRequested").toBool();
    if (!isStream) {
        const QVariant buffered = reply->property("penmodsBufferedBody");
        outcome.body            = buffered.isValid() ? buffered.toByteArray() : reply->readAll();
    } else if (outcome.error != QNetworkReply::NoError) {
        outcome.body = reply->readAll();
    }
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

    const QString      attachmentRoot = QFileInfo(sessionsFilePath()).absolutePath();
    const QString      currentId      = m_sessionManager.currentSessionId();
    ComposedEditResult composed       = composeEditedUserMessage(
        msgs[index],
        newContent,
        editedParts,
        fullReplace,
        attachmentRoot,
        currentId,
        getCapPdf(),
        getCapAudio(),
        usesResponsesApi()
    );
    if (!composed.binaryFiles.isEmpty()) {
        showToast(QString("%1 个附件不是有效的 UTF-8 文本，未发送").arg(composed.binaryFiles.size()).toStdString());
    }
    if (!composed.failedFiles.isEmpty()) {
        warn("编辑附件未发送给模型: {}", composed.failedFiles.join("、").toStdString());
        showToast(QString("%1 个附件未发送，请检查权限或大小").arg(composed.failedFiles.size()).toStdString());
    }
    for (const auto& w : composed.imageWarnings) warn("{}", w.toStdString());
    if (!composed.ok) {
        emit errorOccurred(composed.error);
        return;
    }

    msgs[index] = std::move(composed.updatedMessage);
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
    m_toolCoordinator.clearStates();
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
    m_toolCoordinator.setFlushScheduled(false);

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

    // 6) 清空流式/工具调用的临时状态；不 touch 会话历史（保留历史与已保存消息）。
    m_toolCoordinator.clearAll();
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

    QSaveFile file(savePath);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        error("无法打开文件进行写入: {}", savePath.toStdString());
        emit errorOccurred("保存聊天记录失败\n路径: " + savePath + "\n请检查磁盘空间或目录权限");
        return;
    }

    const QByteArray markdown = formatSessionMessagesMarkdown(
                                    currentMessages(),
                                    QDateTime::currentDateTime().toString("yyyy-MM-dd hh:mm:ss")
    )
                                    .toUtf8();
    if (file.write(markdown) != markdown.size() || !file.commit()) {
        error("保存聊天记录失败: {}", savePath.toStdString());
        emit errorOccurred("保存聊天记录失败\n路径: " + savePath + "\n请检查磁盘空间或目录权限");
        return;
    }
    showToast("保存成功");
}

// -----------------------------------------------------------------------
// getMessages（QML property getter）
// -----------------------------------------------------------------------

QVariantList ChatBot::getMessages() const { return m_sessionManager.currentMessagesVariant(); }

// -----------------------------------------------------------------------
// Getters / Setters
// -----------------------------------------------------------------------

QString ChatBot::getApiKey() const { return m_activeModel.apiKey(); }

void ChatBot::setApiKey(const QString& key) {
    if (!m_activeModel.setApiKey(key)) return;
    invalidateBalance();
    emit apiKeyChanged();
}

QString ChatBot::getApiEndpoint() const { return m_activeModel.apiEndpoint(); }

void ChatBot::setApiEndpoint(const QString& endpoint) {
    if (!m_activeModel.setApiEndpoint(endpoint)) return;
    invalidateBalance();
    emit apiEndpointChanged();
    emit activeModelCapabilitiesChanged();
}

QString ChatBot::getModel() const { return m_activeModel.model(); }

QString ChatBot::getApiProtocol() const { return m_activeModel.apiProtocol(); }

void ChatBot::setModel(const QString& model) {
    if (!m_activeModel.setModel(model)) return;
    emit modelChanged();
    emit activeModelCapabilitiesChanged();
}

qreal ChatBot::getTemperature() const { return m_temperature; }

void ChatBot::setTemperature(qreal temp) {
    if (m_temperature == temp) return;
    m_temperature = temp;
    m_activeModel.setTemperature(temp);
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
    if (!m_activeModel.setProxyVisionModelId(v)) return;
    emit proxyVisionSettingsChanged();
}

void ChatBot::setProxyVisionPrompt(const QString& v) {
    if (!m_activeModel.setProxyVisionPrompt(v)) return;
    emit proxyVisionSettingsChanged();
}

// -----------------------------------------------------------------------
// 多模型管理
// -----------------------------------------------------------------------

void ChatBot::initModels() {
    json aiCfg = mod::Config::getInstance().read("ai");
    if (!aiCfg.is_object()) aiCfg = json::object();

    ModelCatalog::DefaultModelSeed seed;
    seed.id          = m_activeModel.model().toStdString();
    seed.endpoint    = m_activeModel.apiEndpoint().toStdString();
    seed.apiKey      = m_activeModel.apiKey().toStdString();
    seed.modelId     = m_activeModel.model().toStdString();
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
    if (!ActiveModelState::isValidReasoningEffort(effort)) {
        warn("忽略非法的 reasoningEffort: {}", effort.toStdString());
        return;
    }
    if (!m_activeModel.setReasoningEffort(effort)) return;
    if (m_modelCatalog.setActiveReasoningEffort(effort.toStdString())) saveModels();
    emit reasoningEffortChanged();
    info("活动模型的 reasoningEffort 已设为: {}", effort.toStdString());
}

void ChatBot::applyModelConfig(const json& modelObj) {
    const auto applied = m_activeModel.applyModelConfig(modelObj);
    m_temperature      = m_activeModel.temperature();
    if (applied.accountChanged) invalidateBalance();
    emit activeModelCapabilitiesChanged();
    emit reasoningEffortChanged();
    if (applied.proxyVisionChanged) emit proxyVisionSettingsChanged();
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
    if (m_activeModel.clearProxyVisionModelIdIfMatches(modelId)) {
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

    const bool hasActiveTools = m_toolCoordinator.hasBatch() || m_toolCoordinator.hasActiveNonServerTool();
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

bool ChatBot::searchConfigured() const { return m_webSearch.configured(m_activeModel.apiKey()); }

bool ChatBot::getNativeSearchActive() const { return m_activeModel.nativeSearchActive(); }

// -----------------------------------------------------------------------
// DeepSeek 官方 API 适配
// -----------------------------------------------------------------------

bool ChatBot::deepseekAdapterActive() const { return m_activeModel.deepseekAdapterActive(); }

bool ChatBot::getDeepseekAdapterActive() const { return m_activeModel.deepseekAdapterActive(); }
bool ChatBot::getDeepseekWebToolsActive() const { return m_activeModel.deepseekWebToolsActive(); }
bool ChatBot::getDeepseekSessionTitleActive() const { return m_activeModel.deepseekSessionTitleActive(); }
bool ChatBot::getFileParsingActive() const { return m_activeModel.fileParsingActive(); }

bool ChatBot::deepseekCitationStrippingActive() const { return m_activeModel.deepseekCitationStrippingActive(); }

QString ChatBot::sanitizeAnswerText(const QString& text) const { return m_activeModel.sanitizeAnswerText(text); }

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
    return m_activeModel.searchToolAvailable(m_webSearch.enabled(), searchConfigured());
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
    const ToolCallDispatchContext dispatchCtx{
        m_toolsEnabled,
        m_activeModel.capToolCall(),
        searchToolAvailable(),
        getShellToolEnabled(),
        shellPolicyConfig(),
    };
    m_toolCoordinator.dispatchToolCalls(this, toolCallsJson, dispatchCtx, getShellMode());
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
    // 公式服务冷启动要拉起 Node/MathJax 并做字体探测；仅在 QCoreApplication 就绪后于界面稳定后预热，
    // 避免 BeforeMain 阶段调用 QTimer::singleShot。
    if (getMathRenderEnabled() && m_mathRuntime->installed()) {
        auto scheduleWarmup = [this]() {
            QTimer::singleShot(4000, this, [this]() {
                if (m_mathRuntime && getMathRenderEnabled() && m_mathRuntime->installed() && !m_mathRuntime->running())
                    startMathServer();
            });
        };
        if (QCoreApplication::instance()) {
            scheduleWarmup();
        } else {
            connect(&Event::getInstance(), &Event::uiCompleted, this, scheduleWarmup);
        }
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
