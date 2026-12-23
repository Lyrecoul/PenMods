// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "chatbot/Backend.h"

#include "chatbot/AttachmentManager.h"
#include "chatbot/HttpRequestRunner.h"
#include "chatbot/MarkdownParser.h"
#include "chatbot/MathServerRuntime.h"
#include "chatbot/MessageSanitizer.h"
#include "chatbot/ModelCatalog.h"
#include "chatbot/ModelConfig.h"
#include "chatbot/RequestBuilder.h"
#include "chatbot/SessionCodec.h"
#include "chatbot/StreamParser.h"
#include "chatbot/StreamText.h"
#include "chatbot/UsageTracker.h"
#include "chatbot/WebSearchService.h"
#include "common/Event.h"
#include "common/Utils.h"
#include "common/service/Logger.h"
#include "common/util/System.h"
#include "mod/Config.h"
#include "mod/Mod.h"
#include "shell/ShellCommandPolicy.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHttpMultiPart>
#include <QHttpPart>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMimeDatabase>
#include <QMutexLocker>
#include <QNetworkReply>
#include <QPointer>
#include <QProcess>
#include <signal.h>
#include <unistd.h>
#include <QProcessEnvironment>
#include <QQmlContext>
#include <QRegularExpression>
#include <QRunnable>
#include <QSaveFile>
#include <QTemporaryDir>
#include <QTextDocument>
#include <QTextCodec>
#include <QTextStream>
#include <QTimer>
#include <QUrl>
#include <QUuid>

#include <type_traits>
#include <utility>

#include <signal.h>
#include <sys/types.h>

#include <algorithm>
#include <cctype>
#include <climits>
#include <cmath>
#include <exception>
#include <set>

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
    return m_usageTracker.usageStats(m_currentSessionId, m_maxContextSize);
}

QString ChatBot::balanceEndpoint() const { return deriveBalanceEndpoint(m_apiEndpoint); }

QString ChatBot::formatBalance(const QByteArray& body) const { return formatBalanceResponse(body); }

void ChatBot::invalidateBalance() {
    bool changed = false;
    if (m_balanceReply) {
        QNetworkReply* reply = m_balanceReply;
        m_balanceReply       = nullptr;
        m_httpRunner.cancel(reply, this);
        changed = true;
    }
    m_balanceReplyKey.clear();
    if (m_balanceLoading) {
        m_balanceLoading = false;
        changed          = true;
    }
    if (m_balanceText != QStringLiteral("未获取到")) {
        m_balanceText = QStringLiteral("未获取到");
        changed       = true;
    }
    if (changed) emit balanceChanged();
}

void ChatBot::refreshBalance() {
    const QString url = balanceEndpoint();
    if (url.isEmpty() || m_apiKey.isEmpty()) {
        invalidateBalance();
        return;
    }

    const QString account = url + QLatin1Char('\n') + m_apiKey;
    if (m_balanceReply) {
        if (m_balanceReplyKey == account) return; // 同一账号已有一次查询在途
        // 账号切换后旧查询的结果不能发布，也不能挡住新账号的刷新。
        invalidateBalance();
    }

    // 余额只是展示信息：响应体必须在解析前限长，避免异常网关把整页内容读进内存。
    constexpr qint64 kMaxBalanceBytes = 16 * 1024;
    HttpRequestOptions opts;
    opts.bearerToken    = m_apiKey.toUtf8();
    opts.acceptJson     = true;
    opts.redirectPolicy = QNetworkRequest::NoLessSafeRedirectPolicy;
    opts.timeoutMs      = 10000;
    opts.maxBytes       = kMaxBalanceBytes;
    opts.auxiliary      = true;

    m_balanceLoading = true;
    emit balanceChanged();
    m_balanceReplyKey = account;
    m_balanceReply    = m_httpRunner.get(
        this,
        QUrl(url),
        opts,
        [this, url, key = m_apiKey](const HttpResponse& resp) {
            m_balanceReply = nullptr;
            m_balanceReplyKey.clear();
            m_balanceLoading = false;
            const bool sameAccount = url == balanceEndpoint() && key == m_apiKey;
            const auto validity    = evaluateReplyValidity({
                true,
                false,
                false,
                0,
                0,
                false,
                QString(),
                QString(),
                resp.timedOut,
                resp.tooLarge,
                resp.error == QNetworkReply::NoError
            });
            const bool    ok   = sameAccount && validity == ReplyValidity::Valid;
            const QString text = ok ? formatBalance(resp.body) : QString();
            if (!sameAccount) {
                // 请求期间账号已切换：丢弃旧结果，展示值保持“未获取到”。
                m_balanceText = QStringLiteral("未获取到");
                emit balanceChanged();
                return;
            }
            // 失败静默：界面显示“未获取到”，日志最多留一条 debug（不含密钥/响应体）。
            if (!ok) debug("余额查询失败: {}", resp.tooLarge ? "响应体超过上限" : resp.errorString.toStdString());
            m_balanceText = text.isEmpty() ? QStringLiteral("未获取到") : text;
            emit balanceChanged();
        }
    );
}

void ChatBot::noteFirstToken() { m_usageTracker.noteFirstToken(); }

void ChatBot::stageApiUsage(const QJsonObject& usage) { m_usageTracker.stage(usage); }

void ChatBot::commitApiUsage() {
    const QString usageSessionId = m_responseSessionId.isEmpty() ? m_currentSessionId : m_responseSessionId;
    const auto    committed      = m_usageTracker.commit(usageSessionId);
    if (committed.sessionUpdated && usageSessionId == m_currentSessionId) emit usageStatsChanged();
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
  m_currentStreamBuffer(""),
  m_webSearch(&m_httpRunner) {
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
// 消息序列化（OpenAI 格式）
// -----------------------------------------------------------------------

QJsonObject ChatBot::messageToJson(const MessageData& msg) const {
    QJsonObject obj;
    obj["role"] = msg.role;

    if (msg.role == "tool") {
        // tool 消息只按规范带 tool_call_id/content；缺 id 的条目会在
        // normalizeToolMessageSequence 里作为孤立结果丢弃（历史本身不动）。
        obj["tool_call_id"] = msg.toolCallId.trimmed();
        obj["content"]      = normalizedToolContent(QJsonValue(msg.content), nullptr);
        return obj;
    }

    if (!msg.toolCallsJson.isEmpty()) {
        const QJsonDocument tcDoc = QJsonDocument::fromJson(msg.toolCallsJson.toUtf8());
        if (tcDoc.isArray()) {
            int              repaired = 0;
            const QJsonArray calls    = normalizedToolCalls(tcDoc.array(), &repaired);
            // 空数组不是合法的 tool_calls 字段值：部分网关会对 "tool_calls": [] 直接 400。
            if (!calls.isEmpty()) obj["tool_calls"] = calls;
        }
    }

    if (msg.isMultimodal() && msg.role == "user") {
        QJsonArray contentArr;
        for (const auto& part : msg.parts) {
            // 活动模型不支持视觉时不发历史里的图（视觉代理下原图仅本地查看，发给文字模型会被拒）。
            if (part.type == "file" && part.mimeType != "application/pdf") continue;
            if (part.type == "image_url" && !m_capVision) continue;
            if (part.type == "input_audio" && !getCapAudio()) continue;
            QJsonObject p;
            p["type"] = part.type;
            if (part.type == "text") {
                p["text"] = part.text;
            } else if (part.type == "file") {
                // Internal reference. Resolve it to the active provider's PDF format before POSTing.
                p = {{"type", "penmods_pdf"}, {"path", part.localPath}, {"filename", part.name}};
            } else if (part.type == "image_url") {
                const QString url = AttachmentManager::requestUrl(part);
                // 附件被删/搬走后 requestUrl 返回空串，发空 url 会让本会话后续每条请求都 400，宁可少发。
                if (url.isEmpty()) continue;
                QJsonObject imgUrl;
                imgUrl["url"]  = url;
                p["image_url"] = imgUrl;
            } else if (part.type == "input_audio") {
                QJsonObject audio;
                audio["data"]    = part.data;
                audio["format"]  = part.format;
                p["input_audio"] = audio;
            }
            contentArr.append(p);
        }
        obj["content"] = contentArr.isEmpty() ? QJsonValue(msg.content) : QJsonValue(contentArr);
    } else {
        obj["content"] = msg.content;
    }

    return obj;
}

// -----------------------------------------------------------------------
// 构建 API messages 数组
// -----------------------------------------------------------------------

QJsonArray ChatBot::buildApiMessages(
    const QVector<MessageData>& history,
    const QString&              userText,
    const QVector<MessagePart>& userParts
) {
    QJsonArray messages;

    // system prompt
    QJsonObject sysMsg;
    sysMsg["role"]    = "system";
    sysMsg["content"] = m_defaultPrompt;
    messages.append(sysMsg);

    // history
    for (const auto& msg : history) {
        if (msg.role == "assistant" && msg.content.isEmpty() && msg.toolCallsJson.isEmpty() && msg.parts.isEmpty())
            continue;
        messages.append(messageToJson(msg));
    }

    // new user message
    MessageData userMsg;
    userMsg.role  = "user";
    userMsg.parts = userParts;
    if (userParts.isEmpty()) {
        userMsg.content = userText;
    } else {
        // prepend text part if userText is non-empty
        if (!userText.isEmpty()) {
            MessagePart textPart;
            textPart.type = "text";
            textPart.text = userText;
            userMsg.parts.prepend(textPart);
        }
    }
    messages.append(messageToJson(userMsg));

    return messages;
}

QJsonArray ChatBot::buildApiMessagesFromHistory() {
    QJsonArray  apiMessages;
    QJsonObject sysMsg;
    sysMsg["role"]    = "system";
    sysMsg["content"] = m_defaultPrompt;
    apiMessages.append(sysMsg);
    for (const auto& msg : currentMessages()) {
        if (msg.role == "assistant" && msg.content.isEmpty() && msg.toolCallsJson.isEmpty() && msg.parts.isEmpty())
            continue;
        apiMessages.append(messageToJson(msg));
    }
    return apiMessages;
}

// -----------------------------------------------------------------------
// 会话辅助
// -----------------------------------------------------------------------

QVector<MessageData>&       ChatBot::currentMessages() { return m_sessions[m_currentSessionId].messages; }
const QVector<MessageData>& ChatBot::currentMessages() const {
    auto it = m_sessions.find(m_currentSessionId);
    Q_ASSERT(it != m_sessions.end());
    return it->messages;
}

void ChatBot::ensureCurrentSession() {
    if (m_currentSessionId.isEmpty() || !m_sessions.contains(m_currentSessionId)) {
        if (m_sessions.isEmpty()) {
            createSession("新对话");
        } else {
            m_currentSessionId = m_sessions.firstKey();
        }
    }
}

QString ChatBot::sessionsFilePath() {
    if (m_sessionsPath.isEmpty()) {
        m_sessionsPath =
            QString::fromStdString((mod::util::getStateDirectory() + "sessions.json").toStdString());
    }
    return m_sessionsPath;
}

// -----------------------------------------------------------------------
// 序列化 / 反序列化 MessageData ↔ JSON（sessions.json）
// -----------------------------------------------------------------------

// -----------------------------------------------------------------------
// 保存 sessions.json
// -----------------------------------------------------------------------

// QVector can detach on a non-const read. Compare values before treating a new backing store as a conversation edit.
static bool sameConversation(const QVector<MessageData>& left, const QVector<MessageData>& right) {
    if (left.size() != right.size()) return false;
    if (left.constData() == right.constData()) return true;
    for (int i = 0; i < left.size(); ++i) {
        const auto& a = left[i];
        const auto& b = right[i];
        if (a.messageId != b.messageId || a.role != b.role || a.content != b.content || a.reasoning != b.reasoning
            || a.toolCallId != b.toolCallId || a.toolCallsJson != b.toolCallsJson || a.toolStates != b.toolStates
            || a.parts.size() != b.parts.size())
            return false;
        for (int j = 0; j < a.parts.size(); ++j) {
            const auto& p = a.parts[j];
            const auto& q = b.parts[j];
            if (p.type != q.type || p.text != q.text || p.url != q.url || p.data != q.data || p.format != q.format
                || p.localPath != q.localPath || p.name != q.name || p.mimeType != q.mimeType
                || p.language != q.language || p.size != q.size)
                return false;
        }
    }
    return true;
}

namespace {

// 历史列表展示的"实际对话消息数"：只统计用户消息和带正文/附件的 AI 回答。
// role=tool 的工具结果与只承载 tool_calls 的 assistant 行是协议脚手架，一次工具批次就能
// 顶出好几条；按它们计数会让长会话的数字虚高，历史列表也就反映不出真实的对话轮次。
int conversationMessageCount(const QVector<MessageData>& messages) {
    int count = 0;
    for (const auto& message : messages) {
        if (message.role == "user") {
            ++count;
        } else if (message.role == "assistant") {
            if (!message.content.trimmed().isEmpty() || !message.parts.isEmpty()) ++count;
        }
    }
    return count;
}

} // namespace

void ChatBot::saveSessions() {
    bool changed = false;
    for (auto it = m_sessions.begin(); it != m_sessions.end(); ++it) {
        const auto old = m_observedMessages.constFind(it.key());
        if (old == m_observedMessages.constEnd() ? !it->messages.isEmpty()
                                                 : !sameConversation(old.value(), it->messages)) {
            it->lastConversationAt = QDateTime::currentDateTime().toString(Qt::ISODate);
            changed                = true;
        }
        m_observedMessages[it.key()] = it->messages;
    }
    if (changed) emit sessionsChanged();
    m_sessionsDirty = true;
    // Before QCoreApplication exists, there is no timer dispatcher.
    if (!QCoreApplication::instance()) return;
    m_saveTimer->start();
}

void ChatBot::flushSessions() {
    m_saveTimer->stop();
    if (!m_sessionsDirty || m_sessionSaveRunning) return;
    m_sessionsDirty      = false;
    m_sessionSaveRunning = true;
    // Qt containers are implicitly shared: no JSON conversion or history walk on the UI thread.
    const auto snapshot = m_sessions;
    const auto activeId = m_currentSessionId;
    const auto path     = sessionsFilePath();
    m_sessionSavePool.start(new MarkdownTask([this, snapshot, activeId, path] {
        const bool ok = m_sessionStore.write(snapshot, activeId, path);
        QMetaObject::invokeMethod(
            this,
            [this, ok] {
                m_sessionSaveRunning = false;
                if (!ok) m_sessionsDirty = true;
                if (m_sessionsDirty) m_saveTimer->start();
            },
            Qt::QueuedConnection
        );
    }));
}

bool ChatBot::finishSessionSaves() {
    m_saveTimer->stop();
    m_sessionSavePool.waitForDone();
    // Completion callbacks need the event loop; shutdown drains synchronously instead.
    m_sessionSaveRunning = false;
    // Retry the latest snapshot even if a worker failed before its queued completion was delivered.
    const bool ok = m_sessionStore.write(m_sessions, m_currentSessionId, sessionsFilePath());
    if (ok) m_sessionsDirty = false;
    return ok;
}

// -----------------------------------------------------------------------
// 加载 sessions.json
// -----------------------------------------------------------------------

void ChatBot::initSessions() {
    const SessionStoreLoadResult loaded = loadSessionStore(sessionsFilePath());
    for (const QString& w : loaded.warnings) warn("{}", w.toStdString());
    if (loaded.gcBlocked) m_sessionStore.setGcBlocked();
    if (loaded.readFailed) m_sessionStore.setReadFailed();
    for (const QString& retained : loaded.retainedFiles) m_sessionStore.retain(retained);

    if (!loaded.error.isEmpty()) {
        warn(
            "会话加载失败: {}{}",
            loaded.error.toStdString(),
            loaded.splitStore ? "，已暂停保存以保护原始记录" : "，使用默认配置"
        );
    } else {
        for (auto it = loaded.sessions.constBegin(); it != loaded.sessions.constEnd(); ++it) {
            m_observedMessages[it.key()] = it.value().messages;
            m_sessions.insert(it.key(), it.value());
        }
        for (auto it = loaded.sessionFiles.constBegin(); it != loaded.sessionFiles.constEnd(); ++it)
            m_sessionStore.recordFile(it.key(), it.value());
        if (!loaded.activeSessionId.isEmpty()) m_currentSessionId = loaded.activeSessionId;

        info("已加载 {} 个会话", m_sessions.size());
        int totalHistory = 0;
        for (auto it = m_sessions.constBegin(); it != m_sessions.constEnd(); ++it) {
            const auto& messages = it.value().messages;
            totalHistory += static_cast<int>(messages.size());
            if (messages.size() <= 100) continue;
            info(
                "会话 {}: 历史 {} 条（界面显示 {} 条对话），未受旧版 100 条上限影响",
                it.value().id.toStdString(),
                messages.size(),
                conversationMessageCount(messages)
            );
        }
        info("会话历史共 {} 条（保存/加载均不截断，压缩只改请求体）", totalHistory);
        if (!m_sessionStore.retainedFiles().isEmpty())
            warn("有 {} 个会话文件没能完整加载，原文件已保留", m_sessionStore.retainedFiles().size());
    }

    ensureCurrentSession();
    if (!m_sessions.contains(m_currentSessionId)) {
        m_currentSessionId = createSession("新对话");
    }
    // Migrate the legacy file without modifying it; the first successful index commit activates the new store.
    m_sessionsDirty = true;
    connect(&Event::getInstance(), &Event::beforeUiInitialization, this, [this](QQuickView&, QQmlContext*) {
        if (m_sessionsDirty) m_saveTimer->start();
    });
    if (loaded.historySanitized) saveSessions();
    // #21-3：后台预热当前会话历史图片的 data URL 缓存，避免首次请求在 UI 线程读大图。
    if (m_sessions.contains(m_currentSessionId)) warmAttachmentCache(m_sessions[m_currentSessionId]);
}

bool ChatBot::isAvailable() { return !m_apiKey.isEmpty(); }

namespace {

constexpr qint64 MAX_FILE_CONTEXT_BYTES = 1024 * 1024;
constexpr qint64 kMaxPdfBytes = 9LL * 1024 * 1024;
constexpr int kMaxCachedPdfIds = 128;
constexpr int kMaxDeepSeekPdfCount = 20;
constexpr qint64 kMaxDeepSeekUploadBytes = 2 * kMaxPdfBytes;
constexpr int kMaxDeepSeekUploads = 8;
const auto kPdfUnsupported = QStringLiteral("当前模型不支持 PDF 附件，请切换到支持 PDF 的模型或移除附件");

bool isPdfName(const QString& name) {
    return QFileInfo(name).suffix().compare(QLatin1String("pdf"), Qt::CaseInsensitive) == 0;
}

bool isPdfPart(const MessagePart& part) { return part.type == "file" && part.mimeType == "application/pdf"; }

QString pdfFileError(const QFileInfo& info, QFile& file) {
    if (!info.isAbsolute() || !info.isFile() || !info.isReadable() || !file.open(QIODevice::ReadOnly))
        return QStringLiteral("PDF 附件不可读：%1").arg(info.fileName());
    if (file.size() > kMaxPdfBytes)
        return QStringLiteral("PDF 附件过大（上限 9 MiB）：%1").arg(info.fileName());
    if (!file.peek(1024).contains("%PDF-"))
        return QStringLiteral("无效的 PDF 附件：%1").arg(info.fileName());
    return {};
}

QByteArray readPdf(const QString& path, QString& error) {
    QFile file(path);
    const QFileInfo info(path);
    error = pdfFileError(info, file);
    if (!error.isEmpty()) return {};
    QByteArray bytes = file.read(kMaxPdfBytes + 1);
    if (file.error() == QFile::NoError && bytes.size() == file.size() && bytes.size() <= kMaxPdfBytes)
        return bytes;
    error = QStringLiteral("PDF 附件读取失败或超过 9 MiB：%1").arg(info.fileName());
    return {};
}

bool hasPdf(const QVector<MessagePart>& parts) {
    return std::any_of(parts.cbegin(), parts.cend(), isPdfPart);
}

// 文本附件扩展名白名单。QML 通过 C++ 接口取用；文件内容仍须在发送前验证。
const QStringList& textAttachmentExtensionsList() {
    static const QStringList kExtensions = {"txt", "md",  "markdown", "json", "py",   "js",   "ts",
                                            "qml", "cpp", "h",        "c",    "java", "html", "htm",
                                            "css", "xml", "yaml",     "yml",  "ini",  "log",  "csv"};
    return kExtensions;
}

bool isTextAttachmentName(const QString& name) {
    const QString suffix = QFileInfo(name).suffix().toLower();
    return !suffix.isEmpty() && textAttachmentExtensionsList().contains(suffix);
}

QString buildFileContext(
    const QVector<MessagePart>& parts,
    QStringList&                failedFiles,
    QStringList&                binaryFiles
) {
    QString context;
    qint64  totalBytes = 0;
    QTextCodec* utf8 = QTextCodec::codecForName("UTF-8");
    for (const auto& part : parts) {
        if (part.type != "file" || isPdfPart(part)) continue;

        const QFileInfo info(part.localPath);
        if (!info.isAbsolute() || !info.isFile() || !info.isReadable() || info.size() > MAX_FILE_CONTEXT_BYTES
            || totalBytes + info.size() > MAX_FILE_CONTEXT_BYTES) {
            failedFiles.append(part.name.isEmpty() ? info.fileName() : part.name);
            continue;
        }

        QFile file(info.absoluteFilePath());
        if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
            failedFiles.append(part.name.isEmpty() ? info.fileName() : part.name);
            continue;
        }
        const QByteArray data = file.read(MAX_FILE_CONTEXT_BYTES + 1);
        if (file.error() != QFile::NoError || data.size() > MAX_FILE_CONTEXT_BYTES
            || totalBytes + data.size() > MAX_FILE_CONTEXT_BYTES) {
            failedFiles.append(part.name.isEmpty() ? info.fileName() : part.name);
            continue;
        }
        QTextCodec::ConverterState state;
        const QString text = utf8->toUnicode(data.constData(), data.size(), &state);
        if (data.contains('\0') || data.left(1024).contains("%PDF-") || state.invalidChars || state.remainingChars) {
            binaryFiles.append(part.name.isEmpty() ? info.fileName() : part.name);
            continue;
        }
        totalBytes += data.size();
        context    += QString("---\n## 文件: %1\n```%2\n%3\n```\n\n")
                          .arg(info.absoluteFilePath(), part.language, text);
    }
    return context.isEmpty() ? QString() : "用户引用了以下文件作为上下文：\n\n" + context;
}

} // namespace

// -----------------------------------------------------------------------
// sendMessage（纯文本，兼容旧接口）
// -----------------------------------------------------------------------

void ChatBot::sendMessage(const QString& message, const QString& fileRefs) {
    // 旧文件引用格式也走同一套附件校验和发送流程。
    if (!fileRefs.isEmpty()) {
        QJsonDocument doc = QJsonDocument::fromJson(fileRefs.toUtf8());
        if (doc.isArray() && !doc.array().isEmpty()) {
            QJsonArray attachmentParts;
            for (const auto& fileVal : doc.array()) {
                auto file = fileVal.toObject();
                const auto path = file.take("path");
                file["type"] = "file";
                file["localPath"] = path;
                attachmentParts.append(file);
            }
            const auto media = QJsonDocument(attachmentParts).toJson(QJsonDocument::Compact);
            sendMessageWithMedia(message, QString::fromUtf8(media));
            return;
        }
    }

    const QJsonArray apiMessages = buildApiMessages(currentMessages(), message);

    // 记录用户消息
    MessageData userMsg;
    userMsg.role    = "user";
    userMsg.content = message;
    currentMessages().append(userMsg);

    m_sessions[m_currentSessionId].updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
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
    if (isPdfName(fileName)) return getCapPdf();
    return getFileParsingActive() || isTextAttachmentName(fileName);
}

// 把 QML 传来的 mediaParts JSON 解析成有序 MessagePart 列表：
//   - image_url: 支持 data URL / http(s) URL / 仅 localPath（不要求在 QML 里读文件转 base64）；
//   - file: PDF 按模型能力和文件头检查，其它文件按扩展名预检并在构建文本上下文时检查内容；
//   - input_audio: base64 data + format；
// 校验单图 9 MiB、总媒体 12 MiB；按 canonical localPath 去重；保持原顺序。
QVector<MessagePart>
ChatBot::parseAttachmentParts(const QString& mediaParts, QString* error, bool* hasReplacementAttachments) const {
    QVector<MessagePart> parts;
    if (error) error->clear();
    if (hasReplacementAttachments) *hasReplacementAttachments = false;

    const QString trimmed = mediaParts.trimmed();
    if (trimmed.isEmpty() || trimmed == "[]") return parts;
    if (trimmed.size() > AttachmentManager::kMaxMediaJsonBytes) {
        if (error) *error = QStringLiteral("媒体附件总大小超出上限（12 MiB），请减少附件后再试");
        return {};
    }

    QJsonParseError     parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(trimmed.toUtf8(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isArray()) {
        if (error) *error = QStringLiteral("附件数据格式错误");
        return {};
    }

    qint64        mediaDataChars = 0;
    QSet<QString> seenPaths;
    QStringList   unsupportedNames;

    for (const auto& val : doc.array()) {
        const QJsonObject obj  = val.toObject();
        const QString     type = obj["type"].toString();

        if (type == "image_url") {
            MessagePart part;
            part.type      = "image_url";
            part.url       = obj["url"].toString();
            part.localPath = obj["localPath"].toString();
            part.name      = obj["name"].toString();
            part.mimeType  = obj["mimeType"].toString();

            if (part.url.startsWith("data:", Qt::CaseInsensitive)) {
                const int     separator = part.url.indexOf(',');
                const QString header    = separator > 5 ? part.url.mid(5, separator - 5) : QString();
                const QString mime      = header.section(';', 0, 0).toLower();
                if (mime != "image/jpeg" && mime != "image/png" && mime != "image/webp" && mime != "image/gif") {
                    if (error)
                        *error = QStringLiteral("不支持的图片格式：%1").arg(part.name.isEmpty() ? mime : part.name);
                    return {};
                }
                if (part.mimeType.isEmpty()) part.mimeType = mime;
                if (separator > 5) {
                    // base64 长度估算二进制大小（不在 UI 线程解码大图；落盘时还会精确检查）。
                    const qint64 base64Chars = part.url.size() - separator - 1;
                    const qint64 approxBytes = (base64Chars / 4) * 3;
                    if (approxBytes > AttachmentManager::kMaxImageBytes) {
                        if (error)
                            *error = QStringLiteral("图片过大（单张上限 9 MiB）：%1")
                                         .arg(part.name.isEmpty() ? QStringLiteral("图片") : part.name);
                        return {};
                    }
                    part.size = approxBytes;
                }
                mediaDataChars += part.url.size();
            } else if (part.url.isEmpty() && !part.localPath.isEmpty()) {
                const QFileInfo info(part.localPath);
                if (!info.isAbsolute() || !info.isFile() || !info.isReadable()) {
                    if (error) *error = QStringLiteral("图片附件不可读：%1").arg(info.fileName());
                    return {};
                }
                if (info.size() <= 0 || info.size() > AttachmentManager::kMaxImageBytes) {
                    if (error) *error = QStringLiteral("图片过大（单张上限 9 MiB）：%1").arg(info.fileName());
                    return {};
                }
                if (part.mimeType.isEmpty())
                    part.mimeType =
                        QMimeDatabase().mimeTypeForFile(part.localPath, QMimeDatabase::MatchExtension).name();
                if (!part.mimeType.startsWith("image/")) {
                    if (error) *error = QStringLiteral("不支持的图片格式：%1").arg(info.fileName());
                    return {};
                }
                if (part.name.isEmpty()) part.name = info.fileName();
                part.size = info.size();
                const QString canonical =
                    info.canonicalFilePath().isEmpty() ? info.absoluteFilePath() : info.canonicalFilePath();
                if (seenPaths.contains(canonical)) continue;
                seenPaths.insert(canonical);
            } else if (part.url.isEmpty()) {
                continue; // 没有数据也没有路径：忽略这个空图
            } else if (part.name.isEmpty()) {
                part.name = part.url.section('/', -1);
            }
            if (mediaDataChars > AttachmentManager::kMaxMediaJsonBytes) {
                if (error) *error = QStringLiteral("媒体附件总大小超出上限（12 MiB），请减少附件后再试");
                return {};
            }
            parts.append(part);
        } else if (type == "file") {
            MessagePart part;
            part.type      = "file";
            part.localPath = obj["localPath"].toString();
            part.name      = obj["name"].toString();
            part.mimeType  = obj["mimeType"].toString("text/plain");
            part.language  = obj["language"].toString();
            if (part.localPath.isEmpty()) continue;
            const QFileInfo info(part.localPath);
            if (!info.isAbsolute() || !info.isFile() || !info.isReadable()) {
                if (error)
                    *error = QStringLiteral("附件不可读：%1").arg(part.name.isEmpty() ? info.fileName() : part.name);
                return {};
            }
            if (part.name.isEmpty()) part.name = info.fileName();
            const bool pdf = isPdfName(info.fileName()) || isPdfName(part.name) || part.mimeType == "application/pdf";
            if (pdf) {
                if (!getCapPdf()) {
                    if (error) *error = kPdfUnsupported;
                    return {};
                }
                part.mimeType = QStringLiteral("application/pdf");
                part.language.clear();
                QFile file(part.localPath);
                const QString pdfError = pdfFileError(info, file);
                if (!pdfError.isEmpty()) {
                    if (error) *error = pdfError;
                    return {};
                }
            } else {
                if (!attachmentExtensionAllowed(info.fileName())) {
                    unsupportedNames.append(part.name);
                    continue;
                }
                part.mimeType = QStringLiteral("text/plain");
            }
            const QString canonical =
                info.canonicalFilePath().isEmpty() ? info.absoluteFilePath() : info.canonicalFilePath();
            if (seenPaths.contains(canonical)) continue;
            seenPaths.insert(canonical);
            part.size = info.size();
            if (hasReplacementAttachments) *hasReplacementAttachments = true;
            parts.append(part);
        } else if (type == "input_audio") {
            MessagePart part;
            part.type   = "input_audio";
            part.data   = obj["data"].toString();
            part.format = obj["format"].toString("mp3");
            part.name   = obj["name"].toString("音频");
            if (part.data.isEmpty()) continue;
            mediaDataChars += part.data.size();
            if (hasReplacementAttachments) *hasReplacementAttachments = true;
            parts.append(part);
        } else if (type == "text") {
            MessagePart part;
            part.type = "text";
            part.text = obj["text"].toString();
            if (part.text.isEmpty()) continue;
            parts.append(part);
        } else {
            unsupportedNames.append(type);
        }
    }

    if (!unsupportedNames.isEmpty()) {
        if (error) *error = QStringLiteral("不支持的附件类型：%1").arg(unsupportedNames.mid(0, 3).join("、"));
        return {};
    }
    return parts;
}

// 收集一个会话所有消息 parts 里引用的附件绝对路径（删除消息后的孤儿清理用）。
QSet<QString> ChatBot::referencedAttachmentPaths(const SessionData& session) const {
    QSet<QString> paths;
    for (const auto& msg : session.messages) {
        for (const auto& part : msg.parts) {
            if (part.localPath.isEmpty()) continue;
            const QFileInfo info(part.localPath);
            if (!info.isAbsolute()) continue;
            paths.insert(info.absoluteFilePath());
        }
    }
    return paths;
}

void ChatBot::pruneSessionAttachments(const QString& sessionId) {
    if (!m_sessions.contains(sessionId)) return;
    AttachmentManager::pruneSession(
        QFileInfo(sessionsFilePath()).absolutePath(),
        sessionId,
        referencedAttachmentPaths(m_sessions[sessionId])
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
    QVector<MessagePart> parts = parseAttachmentParts(mediaParts, &parseError, &hasReplacementAttachments);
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
            const QString sessionId  = m_currentSessionId;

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

    finishMediaMessage(message, parts, message, m_currentSessionId);
}

void ChatBot::finishMediaMessage(
    const QString&              message,
    const QVector<MessagePart>& parts,
    const QString&              effectiveMessage,
    const QString&              sessionId,
    const QVector<MessagePart>& localOnlyParts
) {
    if (m_cancelled || sessionId != m_currentSessionId || !m_sessions.contains(sessionId)) {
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
        emit errorOccurred(kPdfUnsupported);
        return;
    }
    const QString requestText = (includesPdf && effectiveMessage.trimmed().isEmpty())
        ? QStringLiteral("请阅读附件内容") : effectiveMessage;

    QJsonArray apiMessages = buildApiMessages(m_sessions[sessionId].messages, requestText, parts);

    // 内嵌图片先落盘为附件，不写入历史
    QVector<MessagePart> historyParts   = parts;
    const QString        attachmentRoot = QFileInfo(sessionsFilePath()).absolutePath();
    for (auto& part : historyParts) {
        if (part.type != "image_url" || !part.url.startsWith("data:", Qt::CaseInsensitive)) continue;
        QString attachmentError;
        if (!AttachmentManager::persistImage(attachmentRoot, sessionId, part, &attachmentError)) {
            warn("保存图片附件失败: {}", attachmentError.toStdString());
            part.localPath.clear();
        }
        part.url.clear();
    }
    historyParts.erase(
        std::remove_if(
            historyParts.begin(),
            historyParts.end(),
            [](const MessagePart& part) {
                return part.type == "image_url" && part.url.isEmpty() && part.localPath.isEmpty();
            }
        ),
        historyParts.end()
    );

    // 视觉代理路径：原图不进这一轮请求，但必须落盘进历史，否则气泡里的图在轮末按历史重建时
    // 会消失（发给模型时由 messageToJson 按"活动模型不支持视觉"跳过）。
    for (const auto& part : persistUserImages(localOnlyParts, sessionId)) historyParts.append(part);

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
    auto& messages = m_sessions[sessionId].messages;
    messages.append(userMsg);

    m_sessions[sessionId].updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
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
    std::string proxyId = m_proxyVisionModelId.toStdString();

    const json* proxyModelPtr = m_modelCatalog.findModel(proxyId);
    const json  proxyModel    = proxyModelPtr ? *proxyModelPtr : json();
    if (proxyModel.empty() || !proxyModel.contains("endpoint") || !proxyModel["endpoint"].is_string()
        || !proxyModel.contains("modelId") || !proxyModel["modelId"].is_string()
        || (proxyModel.contains("apiKey") && !proxyModel["apiKey"].is_string())) {
        warn("代理视觉模型未找到: {}", proxyId);
        QVector<MessagePart> fallbackParts = parts;
        fallbackParts.erase(
            std::remove_if(
                fallbackParts.begin(),
                fallbackParts.end(),
                [](const MessagePart& p) { return p.type == "image_url"; }
            ),
            fallbackParts.end()
        );
        showToast("视觉代理模型配置无效，已仅发送文字");
        emit proxyVisionCompleted(QString());
        // 末参数 = 仅本地查看的原图：代理失败也要让用户能点开自己发的图
        finishMediaMessage(message, fallbackParts, "[图片分析失败]\n" + message, sessionId, parts);
        return;
    }

    QString proxyEndpoint = QString::fromStdString(proxyModel.value("endpoint", ""));
    QString proxyApiKey   = QString::fromStdString(proxyModel.value("apiKey", ""));
    QString proxyModelId  = QString::fromStdString(proxyModel.value("modelId", ""));

    bool isAnthropic = proxyEndpoint.contains("/messages");

    // 构造请求体
    QJsonArray  messages;
    QJsonObject userMsg;
    userMsg["role"] = "user";

    if (isAnthropic) {
        QJsonArray contentArray;
        for (const auto& p : parts) {
            if (p.type == "image_url") {
                QString base64Data = AttachmentManager::requestUrl(p);
                QString mediaType  = "image/jpeg";
                if (base64Data.startsWith("data:image/jpeg;base64,")) base64Data = base64Data.mid(23);
                else if (base64Data.startsWith("data:image/png;base64,")) {
                    base64Data = base64Data.mid(22);
                    mediaType  = "image/png";
                } else {
                    warn("Anthropic 视觉代理仅支持 data URL 图片");
                    continue;
                }

                QJsonObject imgObj;
                imgObj["type"] = "image";
                QJsonObject source;
                source["type"]       = "base64";
                source["media_type"] = mediaType;
                source["data"]       = base64Data;
                imgObj["source"]     = source;
                contentArray.append(imgObj);
            }
        }
        QJsonObject textObj;
        textObj["type"] = "text";
        textObj["text"] = m_proxyVisionPrompt;
        contentArray.append(textObj);
        userMsg["content"] = contentArray;
    } else {
        QJsonArray contentArray;
        for (const auto& p : parts) {
            if (p.type == "image_url") {
                QJsonObject imgObj;
                imgObj["type"] = "image_url";
                QJsonObject imgUrl;
                const QString imageUrl = AttachmentManager::requestUrl(p);
                if (imageUrl.isEmpty()) continue;
                imgUrl["url"]       = imageUrl;
                imgObj["image_url"] = imgUrl;
                contentArray.append(imgObj);
            }
        }
        QJsonObject textObj;
        textObj["type"] = "text";
        textObj["text"] = m_proxyVisionPrompt;
        contentArray.append(textObj);
        userMsg["content"] = contentArray;
    }
    messages.append(userMsg);

    QJsonObject requestBody;
    requestBody["model"]    = proxyModelId;
    requestBody["messages"] = messages;
    requestBody["stream"]   = false;
    if (isAnthropic) requestBody["max_tokens"] = 4096;
    if (proxyModel.contains("temperature") && proxyModel["temperature"].is_number())
        requestBody["temperature"] = proxyModel["temperature"].get<double>();

    QJsonDocument jsonDoc(requestBody);
    QByteArray    data = jsonDoc.toJson();

    QUrl            proxyUrl(proxyEndpoint);
    HttpRequestOptions opts;
    opts.contentType = QStringLiteral("application/json");
    opts.timeoutMs   = 30000;
    if (isAnthropic) opts.anthropicApiKey = proxyApiKey.toUtf8();
    else if (!proxyApiKey.isEmpty()) opts.bearerToken = proxyApiKey.toUtf8();

    info(
        "调用视觉代理模型 {} ({} {}): {}",
        proxyId,
        isAnthropic ? "Anthropic" : "OpenAI",
        proxyEndpoint.toStdString(),
        m_proxyVisionPrompt.left(30).toStdString()
    );

    m_httpRunner.post(
        this,
        proxyUrl,
        data,
        opts,
        [this, requestSeq, sessionId, message, parts, isAnthropic](const HttpResponse& resp) {
            if (requestSeq != m_requestSeq || m_cancelled) return;

            const QByteArray responseData = resp.body;
            QString          description;
            QString          failureReason;

            if (resp.error != QNetworkReply::NoError) {
                failureReason = resp.timedOut ? QStringLiteral("请求超时") : resp.errorString;
            } else {
            QJsonParseError parseError;
            QJsonDocument   responseDoc = QJsonDocument::fromJson(responseData, &parseError);
            if (parseError.error != QJsonParseError::NoError || !responseDoc.isObject()) {
                failureReason = "响应不是有效的 JSON";
            } else {
                QJsonObject responseJson = responseDoc.object();
                if (responseJson["error"].isObject()) {
                    failureReason = responseJson["error"].toObject()["message"].toString("服务返回错误");
                } else if (isAnthropic) {
                    QJsonArray content = responseJson["content"].toArray();
                    for (const auto& item : content) {
                        QJsonObject block = item.toObject();
                        if (block["type"].toString() == "text") description += block["text"].toString();
                    }
                    if (description.isEmpty()) failureReason = "响应中没有文本内容";
                } else {
                    QJsonArray choices = responseJson["choices"].toArray();
                    if (choices.isEmpty()) {
                        failureReason = "响应中没有 choices";
                    } else {
                        QJsonValue content = choices.first().toObject()["message"].toObject()["content"];
                        if (content.isString()) description = content.toString();
                        else if (content.isArray()) {
                            for (const auto& item : content.toArray()) {
                                QJsonObject block = item.toObject();
                                if (block["type"].toString() == "text") description += block["text"].toString();
                            }
                        }
                        if (description.isEmpty()) failureReason = "响应中没有文本内容";
                    }
                }
            }
        }

        QVector<MessagePart> nextParts = parts;
        nextParts.erase(
            std::remove_if(
                nextParts.begin(),
                nextParts.end(),
                [](const MessagePart& p) { return p.type == "image_url"; }
            ),
            nextParts.end()
        );

        QString effectiveMessage;
        if (failureReason.isEmpty()) {
            description      = description.trimmed();
            effectiveMessage = "[图片描述]\n" + description + "\n\n[用户消息]\n" + message;
            info("视觉代理模型返回 {} 个字符", description.length());
            emit proxyVisionCompleted(description);
        } else {
            warn("视觉代理模型调用失败: {}", failureReason.toStdString());
            showToast("视觉代理模型调用失败，已仅发送文字");
            effectiveMessage = "[图片分析失败]\n" + message;
            emit proxyVisionCompleted(QString());
        }

        // 末参数 = 仍带 data URL 的原图，落盘后进历史（见 persistUserImages）。
        finishMediaMessage(message, nextParts, effectiveMessage, sessionId, parts);
    });
}

// -----------------------------------------------------------------------
// submitToolResult：将工具调用结果提交给模型
// -----------------------------------------------------------------------

// Display state is scoped to a response and session, independently of API call IDs.
void ChatBot::attachResponseMetadata(MessageData& message) const {
    message.messageId  = m_responseMessageId;
    message.toolStates = m_toolTracker.states();
}

void ChatBot::persistPartialResponse() {
    if (m_responseMessageId.isEmpty() || m_responseSessionId != m_currentSessionId) return;
    for (const auto& message : currentMessages())
        if (message.messageId == m_responseMessageId) return;
    if (m_currentStreamBuffer.isEmpty() && m_currentReasoningBuffer.isEmpty() && !m_toolTracker.hasStates()) return;
    MessageData message;
    message.role      = "assistant";
    message.content   = sanitizeAnswerText(m_currentStreamBuffer);
    message.reasoning = m_currentReasoningBuffer;
    attachResponseMetadata(message);
    currentMessages().append(message);
    saveSessions();
    emit messagesChanged();
}

QVariantList ChatBot::getToolStates() const {
    QVariantList states;
    for (const auto& message : currentMessages()) states += message.toolStates;
    if (m_responseSessionId == m_currentSessionId && (hasForegroundReplies() || m_toolTracker.hasBatch())) {
        for (const auto& value : m_toolTracker.states()) {
            bool found = false;
            for (const auto& stored : states) found |= stored.toMap().value("key") == value.toMap().value("key");
            if (!found) states.append(value);
        }
    }
    return states;
}

void ChatBot::publishTool(QVariantMap state) {
    if (m_responseSessionId != m_currentSessionId) return;
    int answerOffset    = m_currentStreamBuffer.size();
    int reasoningOffset = m_currentReasoningBuffer.size();
    if (!m_toolTracker.hasStates()) {
        // Non-streaming local calls are published after their assistant message
        // is saved, without going through the streaming text buffers.
        for (const auto& message : currentMessages()) {
            if (message.messageId != m_responseMessageId) continue;
            answerOffset    = message.content.size();
            reasoningOffset = message.reasoning.size();
            break;
        }
    }
    QVariantMap published;
    bool        terminal = false;
    if (!m_toolTracker.publishState(std::move(state), answerOffset, reasoningOffset, &published, &terminal)) {
        return;
    }
    bool persisted = false;
    for (auto& message : currentMessages()) {
        if (message.messageId != m_responseMessageId) continue;
        message.toolStates = m_toolTracker.states();
        persisted          = true;
        break;
    }
    // Save terminal states before a continuation can fail or the page is reopened.
    if (persisted && terminal) saveSessions();
    emit toolStateChanged(published);
    emit toolStatesChanged();
}

void ChatBot::prepareTool(int index, const json& call) {
    const auto fn = call.contains("function") && call["function"].is_object() ? call["function"] : json::object();
    const auto name = fn.contains("name") && fn["name"].is_string()
        ? QString::fromStdString(fn["name"].get<std::string>()) : QString();
    const auto arguments = fn.contains("arguments") && fn["arguments"].is_string()
        ? QString::fromStdString(fn["arguments"].get<std::string>()) : QString();
    const auto callId = QString::fromStdString(call.value("id", ""));
    publishTool(m_toolTracker.buildPreparedState(index, callId, name, arguments, m_responseMessageId, m_currentSessionId));
}

void ChatBot::updateTool(const QString& callId, const QString& status, const QString& text, const QString& result) {
    if (m_responseSessionId != m_currentSessionId) return;
    int answerOffset    = m_currentStreamBuffer.size();
    int reasoningOffset = m_currentReasoningBuffer.size();
    if (!m_toolTracker.hasStates()) {
        for (const auto& message : currentMessages()) {
            if (message.messageId != m_responseMessageId) continue;
            answerOffset    = message.content.size();
            reasoningOffset = message.reasoning.size();
            break;
        }
    }
    QVariantMap published;
    bool        terminal = false;
    if (!m_toolTracker.updateState(callId, status, text, result, answerOffset, reasoningOffset, &published, &terminal)) {
        return;
    }
    bool persisted = false;
    for (auto& message : currentMessages()) {
        if (message.messageId != m_responseMessageId) continue;
        message.toolStates = m_toolTracker.states();
        persisted          = true;
        break;
    }
    if (persisted && terminal) saveSessions();
    emit toolStateChanged(published);
    emit toolStatesChanged();
}

void ChatBot::finishOutstandingTools(const QString& status, const QString& reason) {
    if (m_responseSessionId != m_currentSessionId) return;
    bool       anyTerminal = false;
    const auto updated     = m_toolTracker.finishOutstanding(
        status,
        reason,
        m_currentStreamBuffer.size(),
        m_currentReasoningBuffer.size(),
        &anyTerminal
    );
    if (updated.isEmpty()) return;
    bool persisted = false;
    for (auto& message : currentMessages()) {
        if (message.messageId != m_responseMessageId) continue;
        message.toolStates = m_toolTracker.states();
        persisted          = true;
        break;
    }
    if (persisted && anyTerminal) saveSessions();
    for (const auto& state : updated) emit toolStateChanged(state);
    emit toolStatesChanged();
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
                 {"batchId", m_responseMessageId}, {"sessionId", m_currentSessionId},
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

    m_sessions[m_currentSessionId].updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
    saveSessions();
    emit messagesChanged();

    makeApiRequest(apiMessages);
}

void ChatBot::submitToolResultBatched(const QString& toolCallId, const QString& toolName, const QString& result) {
    Q_UNUSED(toolName);
    if (!m_toolTracker.submitResult(toolCallId, result)) return;
    if (!m_toolTracker.flushScheduled()) {
        m_toolTracker.setFlushScheduled(true);
        const auto batch = m_responseMessageId;
        const auto session = m_currentSessionId;
        const auto seq = m_requestSeq;
        QTimer::singleShot(0, this, [this, batch, session, seq]() {
            if (seq != m_requestSeq || batch != m_responseMessageId || session != m_currentSessionId) return;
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

    m_sessions[m_currentSessionId].updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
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

    m_sessions[m_currentSessionId].updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
    saveSessions();
    emit messagesChanged();
}

// -----------------------------------------------------------------------
// Responses API conversion
// -----------------------------------------------------------------------

bool ChatBot::usesResponsesApi() const { return m_apiProtocol == "responses"; }

QJsonArray ChatBot::messagesToResponsesInput(const QJsonArray& messages) const {
    return mod::chatbot::messagesToResponsesInput(messages);
}

QVector<MessagePart> ChatBot::persistGeneratedImages(const QJsonArray& output) {
    QVector<MessagePart> parts;
    const QString        rootPath = QFileInfo(sessionsFilePath()).absolutePath();
    for (const QJsonValue& itemValue : output) {
        const QJsonObject item = itemValue.toObject();
        if (item["type"].toString() != "image_generation_call") continue;

        const QString result = item["result"].toString();
        if (result.isEmpty()) continue;

        MessagePart part;
        part.type = "image_url";
        part.url  = "data:image/png;base64," + result;
        part.name = "生成图片.png";
        QString attachmentError;
        if (!AttachmentManager::persistImage(rootPath, m_currentSessionId, part, &attachmentError)) {
            warn("保存生成图片失败: {}", attachmentError.toStdString());
            continue;
        }
        part.url.clear();
        parts.append(part);
    }
    return parts;
}

// 视觉代理路径专用：原图落盘成会话附件供本地查看。落盘规则与 finishMediaMessage 一致
// （同目录、sha256 命名，幂等）。验证：sessions.json 该条 user 消息 parts 有 localPath、url 空、无 data:image。
QVector<MessagePart> ChatBot::persistUserImages(const QVector<MessagePart>& parts, const QString& sessionId) {
    QVector<MessagePart> persisted;
    if (parts.isEmpty()) return persisted;

    const QString attachmentRoot = QFileInfo(sessionsFilePath()).absolutePath();
    for (const auto& source : parts) {
        if (source.type != "image_url") continue;

        MessagePart part = source;
        if (part.url.startsWith("data:", Qt::CaseInsensitive)) {
            QString attachmentError;
            if (!AttachmentManager::persistImage(attachmentRoot, sessionId, part, &attachmentError)) {
                warn("保存图片附件失败: {}", attachmentError.toStdString());
                continue;
            }
            part.url.clear();
        }
        // HTTP 图片没有本地路径，查看器只认本地文件（ImageManager::openAbsolute），给了也必然失败。
        if (part.localPath.isEmpty()) continue;
        persisted.append(part);
    }
    return persisted;
}

QVariantList ChatBot::attachmentVariants(const QVector<MessagePart>& parts) const {
    QVariantList variants;
    for (const auto& part : parts) {
        QVariantMap attachment;
        attachment["type"]      = part.type;
        attachment["localPath"] = part.localPath;
        attachment["source"]    = QUrl::fromLocalFile(part.localPath).toString();
        attachment["name"]      = part.name;
        attachment["mimeType"]  = part.mimeType;
        attachment["size"]      = part.size;
        variants.append(attachment);
    }
    return variants;
}

// -----------------------------------------------------------------------
// makeApiRequest：构建请求体并发送
// -----------------------------------------------------------------------

void ChatBot::abortActiveReplies() {
    cancelTitleRequest();
    const QList<QNetworkReply*> replies = m_httpRunner.abortAll(this);
    const bool balanceCancelled = m_balanceReply && replies.contains(m_balanceReply);
    if (balanceCancelled) {
        m_balanceReply    = nullptr;
        m_balanceReplyKey.clear();
        m_balanceLoading = false;
        emit balanceChanged();
    }
}

bool ChatBot::hasForegroundReplies() const {
    return m_httpRunner.hasForegroundReplies();
}

void ChatBot::finishStream(bool success) {
    if (m_streamEndEmitted) return;
    flushEmbeddedContent();
    // An unsuccessful terminal event/EOF still owns the text already shown to the user.
    if (!success) persistPartialResponse();
    if (success && !m_cancelled) completedRound();
    // Client tools continue after this response; only unfinished server tools end here.
    const auto states = m_toolTracker.states();
    for (const auto& value : states) {
        auto state = value.toMap();
        if (state.value("server").toBool() && state.value("state").toString() == "running") {
            state["state"] = "error";
            state["text"] = "服务器工具执行未完成";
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
        state["text"] = "工具调用未完成，本次没有执行";
        publishTool(state);
    }
    m_streamEndEmitted = true;
    emit streamEnd();
}

void ChatBot::emitContentChunk(const QString& content) {
    if (content.isEmpty()) return;

    // Some providers embed reasoning inside content.
    m_embeddedContentBuffer += content;
    while (!m_embeddedContentBuffer.isEmpty()) {
        m_embeddedContentBuffer = normalizeThinkTags(m_embeddedContentBuffer);

        if (m_embeddedReasoningActive) {
            const TagMatch close = findEarliestThinkTag(m_embeddedContentBuffer, true);
            if (close.pos < 0) {
                // 尾部可能是半个标签，留给下一个分片
                const int keep     = retainForPossibleTag(m_embeddedContentBuffer);
                const int emitSize = m_embeddedContentBuffer.size() - keep;
                if (emitSize <= 0) return;
                const QString reasoning = m_embeddedContentBuffer.left(emitSize);
                m_embeddedContentBuffer.remove(0, emitSize);
                appendReasoningChunk(reasoning);
                return;
            }
            if (close.pos > 0) appendReasoningChunk(m_embeddedContentBuffer.left(close.pos));
            m_embeddedContentBuffer.remove(0, close.pos + close.length);
            m_embeddedReasoningActive = false;
            continue;
        }

        const TagMatch open = findEarliestThinkTag(m_embeddedContentBuffer, false);
        if (open.pos < 0) {
            // Retain a possible partial tag for the next chunk.
            const int keep     = retainForPossibleTag(m_embeddedContentBuffer);
            const int emitSize = m_embeddedContentBuffer.size() - keep;
            if (emitSize <= 0) return;
            const QString answer = m_embeddedContentBuffer.left(emitSize);
            m_embeddedContentBuffer.remove(0, emitSize);
            appendAnswerChunk(answer);
            return;
        }

        if (open.pos > 0) {
            appendAnswerChunk(m_embeddedContentBuffer.left(open.pos));
            m_embeddedContentBuffer.remove(0, open.pos);
        }

        // 可能是更长标签的前缀，先等下一个分片
        const QString candidate = m_embeddedContentBuffer.left(open.length);
        if (candidate.size() == m_embeddedContentBuffer.size() && couldExtendThinkTag(candidate)) return;

        m_embeddedContentBuffer.remove(0, open.length);
        m_embeddedReasoningActive = true;
    }
}

void ChatBot::appendReasoningChunk(const QString& text) {
    if (text.isEmpty()) return;
    noteFirstToken();
    m_currentReasoningBuffer += text;
    emit reasoningChunk(text);
}

void ChatBot::appendAnswerChunk(const QString& text) {
    if (text.isEmpty()) return;
    noteFirstToken();
    m_currentStreamBuffer += text;
    emit streamChunk(text);
}

// 用完整正文重新拆分思维链与正文
void ChatBot::reclassifyFinalAnswer() {
    if (m_currentStreamBuffer.isEmpty()) return;
    // 已有独立思维链字段时不再归并
    if (!m_currentReasoningBuffer.isEmpty()) return;

    const EmbeddedContent finalSplit = splitEmbeddedContent(m_currentStreamBuffer);
    if (finalSplit.reasoning.isEmpty()) return;

    info("收尾时从正文中拆出 {} 字的思维链", finalSplit.reasoning.size());
    m_currentReasoningBuffer = finalSplit.reasoning;
    m_currentStreamBuffer    = finalSplit.answer;
}

void ChatBot::flushEmbeddedContent() {
    if (m_embeddedContentBuffer.isEmpty()) return;
    QString remaining = normalizeThinkTags(m_embeddedContentBuffer);
    m_embeddedContentBuffer.clear();

    // 流停在完整开标签后时按思维链收尾
    if (!m_embeddedReasoningActive) {
        const TagMatch open = findEarliestThinkTag(remaining, false);
        if (open.pos >= 0 && remaining.size() == open.pos + open.length) {
            if (open.pos > 0) appendAnswerChunk(remaining.left(open.pos));
            remaining.clear();
            m_embeddedReasoningActive = true;
        }
    }

    if (m_embeddedReasoningActive) {
        appendReasoningChunk(remaining);
        return;
    }
    if (isTruncatedThinkTag(remaining)) return;
    appendAnswerChunk(remaining);
}

struct ChatBot::PdfRequest {
    QJsonArray messages;
    QVector<QPair<int, int>> positions;
    int latestUser = -1;
    int seq = 0;
    PdfTransport transport = PdfTransport::Unsupported;
    QString endpoint;
    QString model;
    QString protocol;
    QString apiKey;
    int next = 0;
    qint64 inlineBytes = 0;
    int deepseekCount = 0;
    qint64 uploadedBytes = 0;
    int uploads = 0;
    bool omittedOlder = false;
    QString uploadedId;
    QString uploadError;

    void replaceCurrent(const QJsonObject& part) {
        const auto [messageIndex, partIndex] = positions.at(next++);
        auto message = messages.at(messageIndex).toObject();
        auto parts = message["content"].toArray();
        if (part.isEmpty()) parts.removeAt(partIndex);
        else parts.replace(partIndex, part);
        message["content"] = parts.isEmpty() ? QJsonValue(QStringLiteral("[PDF 附件未发送]")) : QJsonValue(parts);
        messages.replace(messageIndex, message);
    }
};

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

    m_cancelled        = false;
    m_streamEndEmitted = false;
    m_streamProtocolCompleted = false;
    m_responseMessageId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    m_responseSessionId = m_currentSessionId;
    m_toolTracker.clearStates();
    m_toolTracker.setFlushScheduled(false);
    resetStreamState();
    m_lastSanitizeRepairs = 0; // 本轮请求的本地清洗计数，postApiRequest 会重新写入

    // 用量统计：清空本轮暂存快照和计时；对外数值保持上一轮完成值
    // （生成过程中查看用量显示的是上一轮缓存/速率，不会跳 0），本轮成功完成后再提交。
    m_usageTracker.beginRequest();

    if (m_apiKey.isEmpty()) {
        emit errorOccurred("API 密钥未设置\n请进入「设置」页面配置有效的 API 密钥后重试");
        return;
    }

    // Prefer recent PDF references if the request reaches a provider or device limit.
    // Reverse part order keeps the remaining positions stable when omitting an old reference.
    QVector<QPair<int, int>> pdfPositions;
    int latestUser = -1;
    for (int i = messages.size() - 1; i >= 0; --i) {
        const auto message = messages.at(i).toObject();
        if (message["role"].toString() != "user") continue;
        if (latestUser < 0) latestUser = i;
        const auto parts = message["content"].toArray();
        for (int j = parts.size() - 1; j >= 0; --j) {
            if (parts.at(j).toObject()["type"].toString() == "penmods_pdf") pdfPositions.append(qMakePair(i, j));
        }
    }
    if (pdfPositions.isEmpty()) {
        postApiRequest(messages, seq, false);
        return;
    }
    auto request = std::make_shared<PdfRequest>();
    request->messages = messages;
    request->positions = std::move(pdfPositions);
    request->latestUser = latestUser;
    request->seq = seq;
    request->transport = pdfTransport();
    request->endpoint = m_apiEndpoint;
    request->model = m_model;
    request->protocol = m_apiProtocol;
    request->apiKey = m_apiKey;
    resolvePdfAttachments(request);
}

void ChatBot::resolvePdfAttachments(const std::shared_ptr<PdfRequest>& request) {
    if (request->seq != m_requestSeq || m_cancelled) return;
    if (request->endpoint != m_apiEndpoint || request->model != m_model || request->protocol != m_apiProtocol
        || request->apiKey != m_apiKey || request->transport != pdfTransport()) {
        emit errorOccurred("处理 PDF 附件期间模型配置已更改，请重试");
        return;
    }

    while (request->next < request->positions.size()) {
        const auto [messageIndex, partIndex] = request->positions.at(request->next);
        const auto message = request->messages.at(messageIndex).toObject();
        const auto ref = message["content"].toArray().at(partIndex).toObject();
        const QString path = ref["path"].toString();
        QString error = std::exchange(request->uploadError, {});
        QString fileId = std::exchange(request->uploadedId, {});
        QJsonObject wirePart;

        if (request->transport == PdfTransport::Unsupported) {
            error = kPdfUnsupported;
        } else if (request->transport == PdfTransport::Inline) {
            const qint64 remaining = kMaxPdfBytes - request->inlineBytes;
            const QByteArray bytes = QFileInfo(path).size() <= remaining ? readPdf(path, error) : QByteArray();
            if (error.isEmpty() && (bytes.isEmpty() || bytes.size() > remaining))
                error = QStringLiteral("PDF 附件总大小超出单次请求上限（9 MiB）");
            if (error.isEmpty()) {
                QString name = QFileInfo(ref["filename"].toString()).fileName();
                if (!isPdfName(name)) name = QStringLiteral("document.pdf");
                const auto data = QStringLiteral("data:application/pdf;base64,") + QString::fromLatin1(bytes.toBase64());
                wirePart = {{"type", "file"}, {"file", QJsonObject{{"filename", name}, {"file_data", data}}}};
                request->inlineBytes += bytes.size();
            }
        } else if (request->deepseekCount >= kMaxDeepSeekPdfCount) {
            error = QStringLiteral("DeepSeek 单次请求最多引用 20 个 PDF");
        } else if (error.isEmpty()) {
            if (fileId.isEmpty()) {
                const QByteArray bytes = readPdf(path, error);
                if (error.isEmpty()) {
                    QCryptographicHash hash(QCryptographicHash::Sha256);
                    hash.addData(request->apiKey.toUtf8());
                    hash.addData("\0", 1);
                    hash.addData(bytes);
                    const QByteArray cacheKey = hash.result();
                    const auto cached = m_parsedPdfs.constFind(cacheKey);
                    const qint64 now = QDateTime::currentSecsSinceEpoch();
                    if (cached != m_parsedPdfs.cend() && !cached->id.isEmpty() && cached->expiresAt > now + 60) {
                        fileId = cached->id;
                    } else if (messageIndex != request->latestUser && cached != m_parsedPdfs.cend()
                               && cached->id.isEmpty() && cached->expiresAt > now) {
                        error = QStringLiteral("历史中的 DeepSeek PDF 解析失败");
                    } else if (request->uploads >= kMaxDeepSeekUploads
                               || request->uploadedBytes + bytes.size() > kMaxDeepSeekUploadBytes) {
                        error = QStringLiteral("DeepSeek PDF 超出本次上传上限（8 个文件，合计 18 MiB）");
                    } else {
                        ++request->uploads;
                        request->uploadedBytes += bytes.size();
                        uploadDeepSeekPdf(request, path, bytes, cacheKey);
                        return;
                    }
                }
            }
            if (!fileId.isEmpty()) {
                const QJsonObject file{{"file_id", fileId}};
                // DeepSeek Chat Completions uses a top-level file_id. Responses
                // unwraps the intermediate OpenAI file object to an input_file.
                wirePart = request->protocol == "responses"
                    ? QJsonObject{{"type", "file"}, {"file", file}}
                    : QJsonObject{{"type", "file"}, {"file_id", fileId}};
                ++request->deepseekCount;
            }
        }

        if (!error.isEmpty()) {
            if (messageIndex == request->latestUser) {
                emit errorOccurred(error);
                return;
            }
            request->omittedOlder = true;
        }
        request->replaceCurrent(wirePart);
    }

    if (request->omittedOlder)
        showToast("历史中的部分 PDF 附件未发送，请检查模型能力、附件路径或大小");
    postApiRequest(request->messages, request->seq, request->inlineBytes > 0 || request->deepseekCount > 0);
}

void ChatBot::uploadDeepSeekPdf(const std::shared_ptr<PdfRequest>& request, const QString& path,
                               const QByteArray& bytes, const QByteArray& cacheKey) {
    auto* multipart = new QHttpMultiPart(QHttpMultiPart::FormDataType);
    auto appendField = [multipart](const QByteArray& name, const QByteArray& value) {
        QHttpPart field;
        field.setRawHeader("Content-Disposition", "form-data; name=\"" + name + '"');
        field.setBody(value);
        multipart->append(field);
    };
    // DeepSeek requires the purpose field first. Limit remote retention to one day.
    appendField("purpose", "text_recognition");
    appendField("expires_after[anchor]", "created_at");
    appendField("expires_after[seconds]", "86400");
    QHttpPart document;
    document.setRawHeader("Content-Disposition", "form-data; name=\"file\"; filename=\"document.pdf\"");
    document.setRawHeader("Content-Type", "application/pdf");
    document.setBody(bytes);
    multipart->append(document);

    HttpRequestOptions opts;
    opts.bearerToken    = request->apiKey.toUtf8();
    opts.redirectPolicy = QNetworkRequest::ManualRedirectPolicy;
    opts.timeoutMs      = 250000;
    const QString filename = QFileInfo(path).fileName();
    m_httpRunner.postMultipart(
        this,
        QUrl(QStringLiteral("https://api.deepseek.com/files")),
        multipart,
        opts,
        [this, request, cacheKey, filename](const HttpResponse& resp) {
            if (request->seq != m_requestSeq || m_cancelled) return;
            const int     status = resp.httpStatus;
            const auto    body   = QJsonDocument::fromJson(resp.body).object();
            const QString id     = body["id"].toString();
            if (!m_parsedPdfs.contains(cacheKey) && m_parsedPdfs.size() >= kMaxCachedPdfIds)
                m_parsedPdfs.erase(m_parsedPdfs.begin());
            if (resp.error == QNetworkReply::NoError && status >= 200 && status < 300 && id.startsWith("file-api-")) {
                const qint64 expiresAt      = body["expires_at"].toVariant().toLongLong();
                const qint64 fallbackExpiry = QDateTime::currentSecsSinceEpoch() + 3600;
                m_parsedPdfs.insert(cacheKey, {id, expiresAt > 0 ? expiresAt : fallbackExpiry});
                request->uploadedId = id;
            } else {
                // A failed historical document must not cause a paid upload attempt on every turn.
                m_parsedPdfs.insert(cacheKey, {QString(), QDateTime::currentSecsSinceEpoch() + 3600});
                QString reason = body["error"].toObject()["message"].toString().left(240);
                if (reason.isEmpty()) reason = resp.errorString;
                request->uploadError = QStringLiteral("DeepSeek 无法解析 PDF %1：%2").arg(filename, reason);
            }
            resolvePdfAttachments(request);
        }
    );
}

struct ChatBot::ContextRequest {
    QJsonObject          body;
    ContextCompaction    plan;
    QVector<MessageData> conversation;
    QString              sessionId;
    QString              endpoint;
    QString              key;
    QString              model;
    int                  seq;
    int                  maxTokens;
    bool                 responses;
    bool                 streaming;
    bool                 restrictRedirect;
    bool                 nativeTitle;
    bool                 summaryStarted = false;
    bool                 replayFits     = false;
};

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
    m_lastSanitizeRepairs        = built.sanitizeRepairs;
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

    QJsonObject requestBody = std::move(built.body);

    const auto session = m_sessions.constFind(m_currentSessionId);
    // 历史不设上限、也不会因为压缩而丢：压缩只重写上面这份 requestBody 副本，
    // session.messages 必须逐字节保持原样（列表/详情/重新生成都读它）。这里记下条数，
    // 下面任何分支都不允许改动它——将来若有人把压缩做成"删历史"，日志会立刻指出来。
    const int historyCountBeforeCompaction =
        session == m_sessions.constEnd() ? 0 : static_cast<int>(session->messages.size());
    auto plan = prepareContext(requestBody, usesResponsesApi(), m_maxContextSize,
                               session == m_sessions.constEnd() ? ContextSummary{} : session->contextSummary);
    if (session != m_sessions.constEnd()
        && static_cast<int>(session->messages.size()) != historyCountBeforeCompaction) {
        error(
            "上下文压缩过程中会话历史条数发生变化: {} -> {}，已取消本次请求（历史应完整保留）",
            historyCountBeforeCompaction,
            session->messages.size()
        );
        emit errorOccurred("上下文压缩异常，本次请求已取消；对话历史未被改动。");
        return;
    }
    if (plan.status == ContextCompaction::TooLarge
        || (plan.status == ContextCompaction::Compact && session == m_sessions.constEnd() && !plan.fallbackFits)) {
        emit errorOccurred("估算上下文超出模型设置的 Token 上限。请缩短当前输入或调高上限。");
        return;
    }
    if (plan.status == ContextCompaction::Compact && session != m_sessions.constEnd()) {
        // 压缩规模写进日志：回答变慢或命中率下降时，先确认是不是压缩变频繁了
        // （每压缩一次，压缩后的主请求从 system 之后都要重新计费一次）。
        info(
            "[Cache] 上下文压缩触发：把较早的 {} 条消息换成摘要，保留 {} 条（含 system）",
            plan.summary.coveredItems,
            plan.retainedInput.size()
        );
        auto request = std::make_shared<ContextRequest>(ContextRequest{
            std::move(requestBody), std::move(plan), session->messages, m_currentSessionId, m_apiEndpoint, m_apiKey,
            m_model, seq, m_maxContextSize, usesResponsesApi(), m_isStreaming, hasPdf || deepseekAdapter,
            requestNativeTitle
        });
        showToast("正在压缩较早的对话");
        requestContextSummary(request);
        return;
    }
    sendApiRequest(requestBody, seq, hasPdf || deepseekAdapter, requestNativeTitle);
}

// 前缀指纹日志：缓存只认"与上次请求字节一致的前缀"。命中率异常时要能一眼看出是从第几条
// 消息开始失效、原因是 system prompt / 工具定义变了，还是历史被改写（压缩、编辑、重发）。
// 只打条数、估算 token 和 8 位短哈希，不含任何消息正文，也不影响请求内容。
// 写成成员函数是因为 info/warn/debug 来自 ChatBot 继承的 Logger（spdlog::logger），
// 匿名命名空间的自由函数里没有这些名字。
void ChatBot::logCachePrefix(const QJsonObject& requestBody) {
    const QJsonArray wireMessages = requestBody.value(usesResponsesApi() ? "input" : "messages").toArray();
    const PrefixDiff diff         = m_prefixTracker.observe(
        m_currentSessionId,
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

// 压缩前先让模型把"较早的对话"总结成摘要。这里的关键是**摘要请求本身要复用主请求的前缀**：
// replayInput 是上一次主请求的真实开头（system + 旧摘要 + 本次要压缩的区间），我们只在它末尾
// 追加一条 user 指令。服务端上下文缓存按前缀命中，于是这次调用几乎全部是缓存读，只有指令和
// 输出是新 token；旧实现另起 system prompt 重新发整段历史，压缩越频繁浪费越大（首轮压缩可能
// 要把整个窗口重新计费一次），而且分块合并会发多次请求。参考 dsh-compaction-basic 的
// "Summarization reuses the provider's warm prefix" 设计。
void ChatBot::requestContextSummary(const std::shared_ptr<ContextRequest>& context) {
    QJsonObject body;

    if (!context->summaryStarted) {
        context->summaryStarted = true;
        const auto replay = buildContextSummaryReplayRequest(
            context->body,
            context->plan,
            context->responses,
            context->maxTokens
        );
        if (replay.skippedServerTools) {
            info(
                "[Cache] 摘要请求未复用工具定义：含服务端工具 {} 个，避免压缩期间触发联网/生图",
                replay.skippedToolsCount
            );
        }
        if (replay.ok) {
            context->replayFits = true;
            body                = std::move(replay.body);
            info(
                "[Cache] 上下文压缩：摘要请求复用主请求前缀 {} 条（估算 {} tok），输出上限 {} tok",
                context->plan.replayInput.size(),
                replay.prefixTokens,
                context->plan.outputTokens
            );
        } else if (!context->plan.replayInput.isEmpty()) {
            info(
                "[Cache] 上下文压缩：复用前缀超出上下文预算（{} 条，估算 {} tok），改用分块摘要",
                context->plan.replayInput.size(),
                replay.prefixTokens
            );
        }
    }

    if (!context->replayFits) {
        if (context->plan.chunks.isEmpty()) {
            handleContextSummaryFailure(*context);
            return;
        }
        const QString chunk = context->plan.chunks.takeFirst();
        if (!buildContextSummaryChunkRequest(
                context->body,
                context->plan.summary.text,
                chunk,
                context->plan.outputTokens,
                context->responses,
                context->maxTokens,
                &body
            )) {
            info("[Cache] 上下文压缩：摘要请求仍超出上下文预算，放弃本次压缩");
            handleContextSummaryFailure(*context);
            return;
        }
        info(
            "[Cache] 上下文压缩：分块摘要，剩余 {} 块（本块估算 {} tok）",
            context->plan.chunks.size(),
            estimateContextTokens(QJsonValue(chunk))
        );
    }

    constexpr qint64 maxReplyBytes = 128 * 1024;
    HttpRequestOptions opts;
    opts.contentType    = QStringLiteral("application/json");
    opts.bearerToken    = context->key.toUtf8();
    opts.redirectPolicy = QNetworkRequest::SameOriginRedirectPolicy;
    opts.timeoutMs      = 45000;
    opts.maxBytes       = maxReplyBytes;
    m_httpRunner.post(
        this,
        QUrl(context->endpoint),
        QJsonDocument(body).toJson(QJsonDocument::Compact),
        opts,
        [this, context](const HttpResponse& resp) {
            const bool ok       = !resp.timedOut && !resp.tooLarge && resp.error == QNetworkReply::NoError;
            const auto response = ok ? QJsonDocument::fromJson(resp.body).object() : QJsonObject{};
            if (m_cancelled || context->seq != m_requestSeq || context->sessionId != m_currentSessionId) return;
        const auto session = m_sessions.constFind(context->sessionId);
        if (session == m_sessions.constEnd() || !sameConversation(session->messages, context->conversation)
            || context->endpoint != m_apiEndpoint || context->key != m_apiKey || context->model != m_model
            || context->maxTokens != m_maxContextSize || context->responses != usesResponsesApi()
            || context->streaming != m_isStreaming) {
            emit errorOccurred("压缩期间对话或模型设置已更改，请重试。");
            return;
        }

        if (response.value("usage").isObject()) {
            const auto parsed = parseUsageTokens(response.value("usage").toObject());
            const double rate =
                parsed.input > 0 ? 100.0 * static_cast<double>(parsed.cached) / static_cast<double>(parsed.input) : 0.0;
            info("[Cache] 压缩摘要请求: 缓存 {}/{} tokens ({:.1f}%)", parsed.cached, parsed.input, rate);
        }

        context->plan.summary.text = extractContextSummaryText(response, context->responses);
        if (!context->plan.summary.text.isEmpty()) {
            // 分块摘要逐块推进，全部完成后才把合并摘要写回主请求。
            if (!context->replayFits && !context->plan.chunks.isEmpty()) {
                requestContextSummary(context);
                return;
            }
            if (applyContextSummary(context->body, context->responses, context->maxTokens, context->plan)) {
                m_sessions[context->sessionId].contextSummary = context->plan.summary;
                saveSessions();
                // 压缩后主请求的前缀必然重建（摘要换了），前缀日志里标成"预期"，不当成异常。
                m_prefixRewriteExpected = true;
                sendApiRequest(context->body, context->seq, context->restrictRedirect, context->nativeTitle);
                return;
            }
        }
        handleContextSummaryFailure(*context);
    });
}

void ChatBot::handleContextSummaryFailure(const ContextRequest& context) {
    if (!context.plan.fallbackFits) {
        emit errorOccurred("上下文压缩失败。请重试，或缩短当前输入。");
        return;
    }
    showToast("上下文压缩未完成，本次使用现有上下文");
    sendApiRequest(context.body, context.seq, context.restrictRedirect, context.nativeTitle);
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
    m_lastRequestFacts = buildRequestFacts(
        requestBody,
        m_model,
        usesResponsesApi(),
        requestData.size(),
        m_lastSanitizeRepairs
    );

    // 前缀指纹（只读诊断）：逐条比较与上次请求的短哈希，日志说明本轮前缀能复用多少、
    // 从第几条开始失效。开销是每条消息一次短哈希（超长 base64 会折叠），不影响请求内容。
    logCachePrefix(requestBody);

    HttpRequestOptions reqOpts;
    reqOpts.contentType    = QStringLiteral("application/json");
    reqOpts.bearerToken    = m_apiKey.toUtf8();
    reqOpts.redirectPolicy = restrictRedirect ? QNetworkRequest::SameOriginRedirectPolicy
                                              : QNetworkRequest::NoLessSafeRedirectPolicy;
    QNetworkReply* reply = m_networkManager->post(HttpRequestRunner::buildRequest(QUrl(m_apiEndpoint), reqOpts), requestData);
    if (requestNativeTitle) m_nativeTitleRequested.insert(m_currentSessionId);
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
        m_streamParser.reset(
            usesResponsesApi() ? StreamProtocol::Responses : StreamProtocol::ChatCompletions,
            requestNativeTitle
        );
        connect(reply, &QNetworkReply::readyRead, this, [this, reply, seq]() {
            if (seq != m_requestSeq) return;
            const QByteArray data = reply->readAll();
            if (data.isEmpty()) return;

            const QVector<StreamEvent> events = m_streamParser.feed(data);
            for (const StreamEvent& ev : events) {
                if (m_streamEndEmitted) break;
                switch (ev.type) {
                    case StreamEventType::Usage:
                        stageApiUsage(ev.payload);
                        break;
                    case StreamEventType::NativeTitle:
                        applyNativeSessionTitle(ev.text);
                        break;
                    case StreamEventType::ContentDelta:
                        emitContentChunk(ev.text);
                        break;
                    case StreamEventType::ReasoningDelta:
                        appendReasoningChunk(ev.text);
                        break;
                    case StreamEventType::ReasoningFallback:
                        if (m_currentReasoningBuffer.isEmpty()) appendReasoningChunk(ev.text);
                        break;
                    case StreamEventType::ToolCallUpdate: {
                        const json buf = json::parse(
                            QJsonDocument(ev.payload).toJson(QJsonDocument::Compact).toStdString()
                        );
                        m_toolCallsBuffer[ev.toolIndex] = buf;
                        prepareTool(ev.toolIndex, m_toolCallsBuffer[ev.toolIndex]);
                        break;
                    }
                    case StreamEventType::ServerToolState:
                        updateServerTool(ev.payload, ev.text);
                        if (ev.hasProgress) {
                            if (ev.flag) {
                                m_serverToolCallActive = false;
                                m_serverToolCallName.clear();
                            } else {
                                m_serverToolCallActive = true;
                                m_serverToolCallName   = ev.payload["type"].toString();
                            }
                            emit toolCallProgress(ev.progressText, ev.flag);
                        }
                        break;
                    case StreamEventType::FinishReason:
                        m_streamProtocolCompleted = ev.flag;
                        break;
                    case StreamEventType::Error:
                        if (m_serverToolCallActive) {
                            emit toolCallProgress(
                                ev.flag ? QStringLiteral("服务器工具执行未完成")
                                        : QString("已完成：%1").arg(m_serverToolCallName),
                                true
                            );
                            m_serverToolCallActive = false;
                            m_serverToolCallName.clear();
                        }
                        flushEmbeddedContent();
                        m_toolCallsBuffer.clear();
                        emit errorOccurred("API 请求失败\n" + ev.text);
                        finishStream(false);
                        break;
                    case StreamEventType::Done: {
                        flushEmbeddedContent();
                        if (!m_cancelled) reclassifyFinalAnswer();
                        if (m_serverToolCallActive) {
                            emit toolCallProgress(
                                QString("已完成：%1")
                                    .arg(m_serverToolCallName.isEmpty() ? "服务器工具" : m_serverToolCallName),
                                true
                            );
                            m_serverToolCallActive = false;
                            m_serverToolCallName.clear();
                        }
                        if (!m_cancelled) {
                            if (!m_toolCallsBuffer.isEmpty()) {
                                json tcArr = json::array();
                                for (auto it = m_toolCallsBuffer.constBegin(); it != m_toolCallsBuffer.constEnd(); ++it)
                                    tcArr.push_back(it.value());
                                const QString toolCallsJson = QString::fromStdString(tcArr.dump());
                                MessageData   assistantMsg;
                                assistantMsg.role          = "assistant";
                                assistantMsg.content       = sanitizeAnswerText(m_currentStreamBuffer);
                                assistantMsg.reasoning     = m_currentReasoningBuffer;
                                assistantMsg.toolCallsJson = toolCallsJson;
                                attachResponseMetadata(assistantMsg);
                                currentMessages().append(assistantMsg);
                                m_sessions[m_currentSessionId].updatedAt =
                                    QDateTime::currentDateTime().toString(Qt::ISODate);
                                saveSessions();
                                emit messagesChanged();
                                dispatchToolCalls(toolCallsJson);
                            } else if (
                                !m_currentStreamBuffer.isEmpty() || !m_currentReasoningBuffer.isEmpty()
                                || m_toolTracker.hasStates()
                            ) {
                                MessageData assistantMsg;
                                assistantMsg.role      = "assistant";
                                assistantMsg.content   = sanitizeAnswerText(m_currentStreamBuffer);
                                assistantMsg.reasoning = m_currentReasoningBuffer;
                                attachResponseMetadata(assistantMsg);
                                currentMessages().append(assistantMsg);
                                m_sessions[m_currentSessionId].updatedAt =
                                    QDateTime::currentDateTime().toString(Qt::ISODate);
                                saveSessions();
                                emit messagesChanged();
                            }
                        }
                        m_currentStreamBuffer.clear();
                        m_currentReasoningBuffer.clear();
                        m_toolCallsBuffer.clear();
                        if (!m_cancelled) commitApiUsage();
                        finishStream(m_streamProtocolCompleted);
                        break;
                    }
                    case StreamEventType::ResponseCompleted: {
                        m_streamProtocolCompleted = true;
                        if (!m_cancelled) commitApiUsage();
                        if (m_serverToolCallActive) {
                            emit toolCallProgress(
                                QString("已完成：%1")
                                    .arg(m_serverToolCallName.isEmpty() ? "服务器工具" : m_serverToolCallName),
                                true
                            );
                            m_serverToolCallActive = false;
                            m_serverToolCallName.clear();
                        }
                        const QJsonArray& output = ev.output;
                        for (const auto& value : output) {
                            const auto item = value.toObject();
                            if (item["type"].toString().endsWith("_call") && item["type"].toString() != "function_call")
                                updateServerTool(item, item["status"].toString() == "failed" ? "error" : "done");
                        }
                        const QVector<MessagePart> generatedImages = persistGeneratedImages(output);
                        if (m_currentReasoningBuffer.isEmpty()) {
                            const QString reasoning = responseOutputReasoning(output);
                            if (!reasoning.isEmpty()) appendReasoningChunk(reasoning);
                        }
                        flushEmbeddedContent();
                        if (m_currentStreamBuffer.isEmpty()) {
                            const QString content = responseOutputText(output);
                            if (!content.isEmpty()) emitContentChunk(content);
                            flushEmbeddedContent();
                        }
                        if (m_currentStreamBuffer.isEmpty() && !generatedImages.isEmpty()) {
                            emitContentChunk("已生成图片");
                            flushEmbeddedContent();
                        }
                        QString toolCallsJson = responseOutputToolCalls(output);
                        if ((toolCallsJson.isEmpty() || toolCallsJson == "[]") && !m_toolCallsBuffer.isEmpty()) {
                            json calls = json::array();
                            for (auto it = m_toolCallsBuffer.constBegin(); it != m_toolCallsBuffer.constEnd(); ++it)
                                calls.push_back(it.value());
                            toolCallsJson = QString::fromStdString(calls.dump());
                        }
                        if (!m_cancelled && !toolCallsJson.isEmpty() && toolCallsJson != "[]") {
                            MessageData assistantMsg;
                            assistantMsg.role          = "assistant";
                            assistantMsg.content       = sanitizeAnswerText(m_currentStreamBuffer);
                            assistantMsg.reasoning     = m_currentReasoningBuffer;
                            assistantMsg.toolCallsJson = toolCallsJson;
                            assistantMsg.parts         = generatedImages;
                            attachResponseMetadata(assistantMsg);
                            currentMessages().append(assistantMsg);
                            m_sessions[m_currentSessionId].updatedAt =
                                QDateTime::currentDateTime().toString(Qt::ISODate);
                            saveSessions();
                            emit messagesChanged();
                            dispatchToolCalls(toolCallsJson);
                        } else if (
                            !m_cancelled
                            && (!m_currentStreamBuffer.isEmpty() || !m_currentReasoningBuffer.isEmpty()
                                || m_toolTracker.hasStates())
                        ) {
                            MessageData assistantMsg;
                            assistantMsg.role      = "assistant";
                            assistantMsg.content   = sanitizeAnswerText(m_currentStreamBuffer);
                            assistantMsg.reasoning = m_currentReasoningBuffer;
                            assistantMsg.parts     = generatedImages;
                            attachResponseMetadata(assistantMsg);
                            currentMessages().append(assistantMsg);
                            m_sessions[m_currentSessionId].updatedAt =
                                QDateTime::currentDateTime().toString(Qt::ISODate);
                            saveSessions();
                            emit messagesChanged();
                        }
                        if (!generatedImages.isEmpty())
                            emit imageAttachmentsReceived(attachmentVariants(generatedImages));
                        m_currentStreamBuffer.clear();
                        m_currentReasoningBuffer.clear();
                        m_toolCallsBuffer.clear();
                        finishStream(m_streamProtocolCompleted);
                        break;
                    }
                }
            }
        });
    }
}

// -----------------------------------------------------------------------
// handleNetworkReply
// -----------------------------------------------------------------------

void ChatBot::handleNetworkReply(QNetworkReply* reply, bool isStream) {
    if (isStream && m_streamEndEmitted) {
        reply->deleteLater();
        return;
    }
    if (reply->error() == QNetworkReply::NoError) {
        if (isStream) {
            flushEmbeddedContent();
            if (!m_cancelled) reclassifyFinalAnswer();
            if (!m_toolCallsBuffer.isEmpty()) {
                json tcArr = json::array();
                for (auto it = m_toolCallsBuffer.constBegin(); it != m_toolCallsBuffer.constEnd(); ++it)
                    tcArr.push_back(it.value());
                QString     toolCallsJson = QString::fromStdString(tcArr.dump());
                MessageData assistantMsg;
                assistantMsg.role = "assistant";
                if (!m_cancelled) {
                    assistantMsg.content   = m_currentStreamBuffer;
                    assistantMsg.reasoning = m_currentReasoningBuffer;
                }
                assistantMsg.toolCallsJson = toolCallsJson;
                if (!m_cancelled) {
                    attachResponseMetadata(assistantMsg);
                    currentMessages().append(assistantMsg);
                    m_sessions[m_currentSessionId].updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
                    saveSessions();
                    emit messagesChanged();
                }
                dispatchToolCalls(toolCallsJson);
            } else if (!m_currentStreamBuffer.isEmpty() || !m_currentReasoningBuffer.isEmpty() || m_toolTracker.hasStates()) {
                if (!m_cancelled) {
                    MessageData assistantMsg;
                    assistantMsg.role      = "assistant";
                    assistantMsg.content   = m_currentStreamBuffer;
                    assistantMsg.reasoning = m_currentReasoningBuffer;
                    attachResponseMetadata(assistantMsg);
                    currentMessages().append(assistantMsg);
                    m_sessions[m_currentSessionId].updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
                    saveSessions();
                    emit messagesChanged();
                }
            }
            if (m_serverToolCallActive) {
                emit toolCallProgress("服务器工具执行未完成", true);
                m_serverToolCallActive = false;
                m_serverToolCallName.clear();
            }
            if (m_streamProtocolCompleted && !m_cancelled) commitApiUsage();
            finishStream(m_streamProtocolCompleted);
        } else {
            QByteArray    response = reply->readAll();
            QJsonDocument doc      = QJsonDocument::fromJson(response);
            if (!doc.isObject()) {
                emit errorOccurred("API 响应格式错误：不是有效的 JSON 对象");
                reply->deleteLater();
                return;
            }

            QJsonObject obj = doc.object();
            if (obj["usage"].isObject()) stageApiUsage(obj["usage"].toObject());
            // 原生会话标题：非流式在顶层 title / choices[0].message.title / response.title
            if (reply->property("penmodsNativeTitleRequested").toBool()) {
                const QString nativeTitle = extractSessionTitle(obj);
                if (!nativeTitle.isEmpty()) applyNativeSessionTitle(nativeTitle);
            }
            if (usesResponsesApi()) {
                if (obj["status"].toString() != "completed") {
                    const QString detail = obj["error"].toObject()["message"].toString(
                        obj["incomplete_details"].toObject()["reason"].toString("响应未完成")
                    );
                    emit errorOccurred("API 请求失败\n" + detail);
                    m_httpRunner.untrack(reply);
                    reply->deleteLater();
                    return;
                }
                if (!m_cancelled) commitApiUsage();
                const QJsonArray           output          = obj["output"].toArray();
                for (const auto& value : output) {
                    const auto item = value.toObject();
                    if (item["type"].toString().endsWith("_call") && item["type"].toString() != "function_call")
                        updateServerTool(item, item["status"].toString() == "failed" ? "error" : "done");
                }
                const QVector<MessagePart> generatedImages = persistGeneratedImages(output);
                const QString              toolCallsJson   = responseOutputToolCalls(output);
                QString                    content         = responseOutputText(output);
                QString                    reasoning       = responseOutputReasoning(output);
                const EmbeddedContent      embedded        = splitEmbeddedContent(content);
                content                                    = sanitizeAnswerText(embedded.answer);
                if (!embedded.reasoning.isEmpty()) {
                    if (!reasoning.isEmpty()) reasoning += "\n";
                    reasoning += embedded.reasoning;
                }
                if (content.isEmpty() && !generatedImages.isEmpty()) content = "已生成图片";
                if (!m_cancelled && !reasoning.isEmpty()) emit reasoningChunk(reasoning);
                if (!m_cancelled && !toolCallsJson.isEmpty() && toolCallsJson != "[]") {
                    MessageData assistantMsg;
                    assistantMsg.role          = "assistant";
                    assistantMsg.content       = content;
                    assistantMsg.reasoning     = reasoning;
                    assistantMsg.toolCallsJson = toolCallsJson;
                    assistantMsg.parts         = generatedImages;
                    attachResponseMetadata(assistantMsg);
                    currentMessages().append(assistantMsg);
                    m_sessions[m_currentSessionId].updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
                    saveSessions();
                    emit messagesChanged();
                    dispatchToolCalls(toolCallsJson);
                } else if (!m_cancelled && (!content.isEmpty() || !reasoning.isEmpty() || m_toolTracker.hasStates())) {
                    MessageData assistantMsg;
                    assistantMsg.role      = "assistant";
                    assistantMsg.content   = content;
                    assistantMsg.reasoning = reasoning;
                    assistantMsg.parts     = generatedImages;
                    attachResponseMetadata(assistantMsg);
                    currentMessages().append(assistantMsg);
                    m_sessions[m_currentSessionId].updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
                    saveSessions();
                    completedRound();
                    emit messageReceived(content, true);
                    if (!generatedImages.isEmpty()) emit imageAttachmentsReceived(attachmentVariants(generatedImages));
                    emit messagesChanged();
                } else if (!m_cancelled) {
                    emit errorOccurred("API 响应格式错误：Responses API 未返回文本、图片或工具调用");
                }
                m_httpRunner.untrack(reply);
                reply->deleteLater();
                return;
            }
            if (!obj.contains("choices") || !obj["choices"].isArray()) {
                // 官方文档：生成中途失败时状态码仍是 200，响应体是 {"error":{...}}，没有 choices。
                // 只有确实是错误体时才展示 API 的 message；否则仍给格式错误提示（不弹原始响应体）。
                const bool hasErrorBody = obj.contains("error") || obj.contains("message") || obj.contains("detail");
                const QString reason    = hasErrorBody ? extractHttpErrorMessage(response) : QString();
                emit errorOccurred(
                    reason.isEmpty() ? QStringLiteral("API 响应格式错误：缺少 choices")
                                     : QStringLiteral("API 请求失败\n") + reason
                );
                reply->deleteLater();
                return;
            }

            QJsonArray choices = obj["choices"].toArray();
            if (choices.isEmpty()) {
                emit errorOccurred("API 响应格式错误：choices 为空");
                reply->deleteLater();
                return;
            }

            if (!m_cancelled) commitApiUsage();
            QJsonObject           choice    = choices.first().toObject();
            QJsonObject           message   = choice["message"].toObject();
            QString               reasoning = extractReasoningField(message);
            const EmbeddedContent embedded  = splitEmbeddedContent(message["content"].toString());
            if (!embedded.reasoning.isEmpty()) {
                if (!reasoning.isEmpty()) reasoning += "\n";
                reasoning += embedded.reasoning;
            }
            if (!m_cancelled && !reasoning.isEmpty()) emit reasoningChunk(reasoning);

            if (message.contains("tool_calls") && message["tool_calls"].isArray()) {
                QJsonDocument tcDoc(message["tool_calls"].toArray());
                QString       toolCallsJson = QString(tcDoc.toJson(QJsonDocument::Compact));
                MessageData   assistantMsg;
                assistantMsg.role = "assistant";
                if (!m_cancelled) {
                    assistantMsg.content   = sanitizeAnswerText(embedded.answer);
                    assistantMsg.reasoning = reasoning;
                }
                assistantMsg.toolCallsJson = toolCallsJson;
                if (!m_cancelled) {
                    attachResponseMetadata(assistantMsg);
                    currentMessages().append(assistantMsg);
                    m_sessions[m_currentSessionId].updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
                    saveSessions();
                    emit messagesChanged();
                }
                dispatchToolCalls(toolCallsJson);
            } else if (message.contains("content") && message["content"].isString()) {
                const QString content = sanitizeAnswerText(embedded.answer);
                if (!m_cancelled) {
                    MessageData assistantMsg;
                    assistantMsg.role      = "assistant";
                    assistantMsg.content   = content;
                    assistantMsg.reasoning = reasoning;
                    attachResponseMetadata(assistantMsg);
                    currentMessages().append(assistantMsg);
                    m_sessions[m_currentSessionId].updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
                    saveSessions();
                    if (choice["finish_reason"].toString() == "stop") completedRound();
                    emit messageReceived(content, true);
                    emit messagesChanged();
                }
            }
        }
    } else {
        if (reply->error() == QNetworkReply::OperationCanceledError && m_cancelled) {
            m_httpRunner.untrack(reply);
            reply->deleteLater();
            return;
        }

        if (isStream) finishStream(false);

        const int        httpStatus   = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray responseBody = reply->readAll();
        QString          detailMsg;
        const QString    formattedError = formatApiHttpError(
            httpStatus,
            reply->error(),
            reply->errorString(),
            responseBody,
            m_lastSanitizeRepairs,
            &detailMsg
        );
        if (httpStatus == 400 || httpStatus == 422) {
            warn(
                "API {} 拒绝请求: {} | 历史结构: {}",
                httpStatus,
                detailMsg.toStdString(),
                m_lastRequestFacts.toStdString()
            );
        }
        emit errorOccurred(formattedError);
    }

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
    QVector<MessagePart> edited      = parseAttachmentParts(mediaParts, &parseError, &fullReplace);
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
    QVector<MessagePart> edited                 = parseAttachmentParts(partsJson, &parseError, &hasNonImageAttachments);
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
        emit errorOccurred(kPdfUnsupported);
        return;
    }

    // 图片落盘：data URL → 本会话附件目录；只带 localPath 的原样保留。
    const QString attachmentRoot = QFileInfo(sessionsFilePath()).absolutePath();
    for (auto& part : parts) {
        if (part.type != "image_url" || !part.url.startsWith("data:", Qt::CaseInsensitive)) continue;
        QString attachmentError;
        if (!AttachmentManager::persistImage(attachmentRoot, m_currentSessionId, part, &attachmentError)) {
            warn("保存图片附件失败: {}", attachmentError.toStdString());
            part.localPath.clear();
        }
        part.url.clear();
    }
    parts.erase(
        std::remove_if(
            parts.begin(),
            parts.end(),
            [](const MessagePart& part) {
                return part.type == "image_url" && part.url.isEmpty() && part.localPath.isEmpty();
            }
        ),
        parts.end()
    );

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

    m_sessions[m_currentSessionId].contextSummary = {};
    m_sessions[m_currentSessionId].updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
    saveSessions();
    emit messagesChanged();
    // 图片被删/替换后，旧附件文件（sha256 命名）不再被任何消息引用 → 清理孤儿文件。
    pruneSessionAttachments(m_currentSessionId);

    // 编辑用户消息后重新请求。
    if (msgs[index].role != "user") return;

    QJsonArray  apiMessages;
    QJsonObject sysMsg;
    sysMsg["role"]    = "system";
    sysMsg["content"] = m_defaultPrompt;
    apiMessages.append(sysMsg);
    for (const auto& msg : msgs) apiMessages.append(messageToJson(msg));
    makeApiRequest(apiMessages);
}

void ChatBot::truncateHistory(int index) {
    auto& msgs = currentMessages();
    if (index < 0 || index >= msgs.size()) return;
    msgs.resize(index);
    m_sessions[m_currentSessionId].contextSummary = {};
    m_sessions[m_currentSessionId].updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
    saveSessions();
    emit messagesChanged();
    // 被截断消息的附件不再被引用 → 清理本会话孤儿附件（#21-3）。
    pruneSessionAttachments(m_currentSessionId);
}

void ChatBot::deleteMessage(int index) {
    auto& msgs = currentMessages();
    if (index < 0 || index >= msgs.size()) return;
    msgs.remove(index);
    m_sessions[m_currentSessionId].contextSummary = {};
    m_sessions[m_currentSessionId].updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
    saveSessions();
    emit messagesChanged();
    // 删除消息后清理不再被引用的附件文件（#21-3）。
    pruneSessionAttachments(m_currentSessionId);
}

void ChatBot::regenerateMessage(int index) {
    auto& msgs = currentMessages();
    if (index < 0 || index >= msgs.size()) return;
    if (msgs[index].role != "assistant") {
        error("只能重新生成 AI 消息，索引 {} 处的消息不是 AI 消息", index);
        return;
    }

    int userMessageIndex = -1;
    for (int i = index - 1; i >= 0; i--) {
        if (msgs[i].role == "user") {
            userMessageIndex = i;
            break;
        }
    }
    if (userMessageIndex == -1) {
        error("找不到对应于 AI 消息的用户消息，索引: {}", index);
        return;
    }

    if (hasPdf(msgs[userMessageIndex].parts) && !getCapPdf()) {
        emit errorOccurred(kPdfUnsupported);
        return;
    }

    msgs.resize(userMessageIndex + 1);
    m_sessions[m_currentSessionId].contextSummary = {};
    m_sessions[m_currentSessionId].updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
    saveSessions();
    emit messagesChanged();
    // 重新生成会截断后续回答（含生成的图片）→ 清理不再被引用的附件（#21-3）。
    pruneSessionAttachments(m_currentSessionId);

    QJsonArray  apiMessages;
    QJsonObject sysMsg;
    sysMsg["role"]    = "system";
    sysMsg["content"] = m_defaultPrompt;
    apiMessages.append(sysMsg);
    for (const auto& msg : msgs) apiMessages.append(messageToJson(msg));
    makeApiRequest(apiMessages);
}

// -----------------------------------------------------------------------
// clearHistory / saveMessages
// -----------------------------------------------------------------------

void ChatBot::clearHistory() {
    cancelRequest();

    currentMessages().clear();
    m_sessions[m_currentSessionId].contextSummary = {};
    m_toolTracker.clearStates();
    m_responseMessageId.clear();
    m_sessions[m_currentSessionId].updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
    saveSessions();
    emit messagesChanged();
    // 清空历史后本会话附件目录里已无引用 → 全部清理（#21-3）。
    pruneSessionAttachments(m_currentSessionId);
}

// 中止 shell 调用，只发信号不写历史
void ChatBot::abortPendingShellExecs(const QString& reason) {
    m_shellExecutor.abortPending(reason);
}

void ChatBot::resetStreamState() {
    m_currentStreamBuffer.clear();
    m_currentReasoningBuffer.clear();
    m_embeddedContentBuffer.clear();
    m_embeddedReasoningActive = false;
    m_streamParser.reset(
        usesResponsesApi() ? StreamProtocol::Responses : StreamProtocol::ChatCompletions,
        false
    );
    m_toolCallsBuffer.clear();
    m_serverToolCallActive = false;
    m_serverToolCallName.clear();
}

void ChatBot::cancelRequest() {
    m_cancelled = true;
    ++m_requestSeq;
    abortActiveReplies();
    finishOutstandingTools("cancelled", "已取消");
    abortPendingShellExecs("用户取消了请求");
    m_toolTracker.setFlushScheduled(false);

    persistPartialResponse();
    resetStreamState();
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
    resetStreamState();
    m_responseMessageId.clear();
    m_responseSessionId.clear();
    m_streamEndEmitted = false;
    m_cancelled        = false;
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
    out << tr("# AI 聊天记录\n");
    out << QDateTime::currentDateTime().toString("保存时间: yyyy-MM-dd hh:mm:ss") << tr("\n\n");

    for (const auto& msg : currentMessages()) {
        if (msg.role == "user")
            out << tr("我：\n") << (msg.isMultimodal() ? "[多模态消息]" : msg.content) << tr("\n\n");
        else if (msg.role == "assistant") out << tr("AI：\n") << msg.content << tr("\n\n");
    }

    file.close();
    showToast("保存成功");
}

// -----------------------------------------------------------------------
// getMessages（QML property getter）
// -----------------------------------------------------------------------

QVariantList ChatBot::getMessages() const {
    QVariantList messageList;
    if (!m_sessions.contains(m_currentSessionId)) return messageList;

    for (const auto& msg : m_sessions[m_currentSessionId].messages) {
        QVariantMap m;
        m["messageId"]     = msg.messageId;
        m["toolStates"]    = msg.toolStates;
        m["role"]          = msg.role;
        m["content"]       = msg.content;
        m["toolCallsJson"] = msg.toolCallsJson;
        m["toolCallId"]    = msg.toolCallId;
        m["reasoning"]     = msg.reasoning;
        if (msg.isMultimodal()) {
            QVariantList partsList;
            for (const auto& part : msg.parts) {
                QVariantMap pm;
                pm["type"]      = part.type;
                pm["text"]      = part.text;
                pm["url"]       = part.url;
                pm["format"]    = part.format;
                pm["localPath"] = part.localPath;
                pm["source"]    = part.localPath.isEmpty() ? part.url : QUrl::fromLocalFile(part.localPath).toString();
                pm["name"]      = part.name;
                pm["mimeType"]  = part.mimeType;
                pm["language"]  = part.language;
                pm["size"]      = part.size;
                partsList.append(pm);
            }
            m["parts"] = partsList;
        }
        messageList.append(m);
    }
    return messageList;
}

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
    json aiCfg = mod::Config::getInstance().read("ai");

    if (aiCfg.contains("prompts") && aiCfg["prompts"].is_array() && !aiCfg["prompts"].empty()) {
        m_promptsData["prompts"]        = aiCfg["prompts"];
        m_promptsData["activePromptId"] = aiCfg.value("activePromptId", "");
    } else {
        info("创建默认提示词配置");
        json defaultPrompt;
        defaultPrompt["id"]             = "default";
        defaultPrompt["name"]           = "通用助手";
        defaultPrompt["content"]        = m_defaultPrompt.toStdString();
        m_promptsData["prompts"]        = json::array({defaultPrompt});
        m_promptsData["activePromptId"] = "default";
        savePrompts();
    }

    if (m_promptsData.contains("activePromptId")) {
        std::string activeId = m_promptsData["activePromptId"];
        for (const auto& prompt : m_promptsData["prompts"]) {
            if (prompt.contains("id") && prompt["id"] == activeId) {
                QString old     = m_defaultPrompt;
                m_defaultPrompt = QString::fromStdString(prompt.value("content", ""));
                if (old != m_defaultPrompt) emit defaultPromptChanged();
                break;
            }
        }
    }
}

void ChatBot::savePrompts() {
    json aiCfg = mod::Config::getInstance().read("ai");
    if (aiCfg.is_null()) aiCfg = json::object();
    aiCfg["prompts"]        = m_promptsData["prompts"];
    aiCfg["activePromptId"] = m_promptsData.value("activePromptId", "");
    mod::Config::getInstance().write("ai", aiCfg);
}

QString ChatBot::getPrompts() { return QString::fromStdString(m_promptsData.dump(2)); }

bool ChatBot::addPrompt(const QString& promptJson) {
    QJsonDocument doc = QJsonDocument::fromJson(promptJson.toUtf8());
    if (!doc.isObject()) return false;

    QJsonObject input   = doc.object();
    std::string id      = input["id"].toString().toStdString();
    std::string name    = input["name"].toString().toStdString();
    std::string content = input["content"].toString().toStdString();

    if (id.empty() || name.empty()) {
        warn("添加提示词失败：缺少必填字段 (id, name)");
        return false;
    }

    json newPrompt;
    newPrompt["id"]      = id;
    newPrompt["name"]    = name;
    newPrompt["content"] = content;

    bool updated = false;
    for (auto& p : m_promptsData["prompts"]) {
        if (p["id"] == id) {
            p       = newPrompt;
            updated = true;
            break;
        }
    }
    if (!updated) m_promptsData["prompts"].push_back(newPrompt);

    savePrompts();
    emit promptsChanged();
    info("提示词已{}: {}", updated ? "更新" : "添加", id);
    return true;
}

bool ChatBot::removePrompt(const QString& promptId) {
    std::string id      = promptId.toStdString();
    auto&       prompts = m_promptsData["prompts"];
    for (auto it = prompts.begin(); it != prompts.end(); ++it) {
        if ((*it)["id"] == id) {
            prompts.erase(it);
            if (m_promptsData["activePromptId"] == id && !prompts.empty()) {
                m_promptsData["activePromptId"] = prompts[0]["id"];
                QString old                     = m_defaultPrompt;
                m_defaultPrompt                 = QString::fromStdString(prompts[0].value("content", ""));
                if (old != m_defaultPrompt) emit defaultPromptChanged();
            }
            savePrompts();
            emit promptsChanged();
            info("提示词已删除: {}", id);
            return true;
        }
    }
    warn("删除提示词失败：未找到 id={}", id);
    return false;
}

bool ChatBot::setActivePrompt(const QString& promptId) {
    std::string id = promptId.toStdString();
    for (const auto& p : m_promptsData["prompts"]) {
        if (p["id"] == id) {
            m_promptsData["activePromptId"] = id;
            QString old                     = m_defaultPrompt;
            m_defaultPrompt                 = QString::fromStdString(p.value("content", ""));
            if (old != m_defaultPrompt) emit defaultPromptChanged();
            savePrompts();
            emit promptsChanged();
            info("活动提示词已切换为: {}", id);
            return true;
        }
    }
    warn("切换提示词失败：未找到 id={}", id);
    return false;
}

QString ChatBot::getActivePrompt() {
    std::string activeId = m_promptsData.value("activePromptId", "");
    for (const auto& p : m_promptsData["prompts"]) {
        if (p["id"] == activeId) {
            json result        = p;
            result["isActive"] = true;
            return QString::fromStdString(result.dump(2));
        }
    }
    return "{}";
}

// -----------------------------------------------------------------------
// 多会话管理
// -----------------------------------------------------------------------

json ChatBot::autoTitleConfig() const {
    const auto ai = mod::Config::getInstance().read("ai");
    if (!ai.is_object() || !ai.contains("auto_title") || !ai["auto_title"].is_object()) return json::object();
    return ai["auto_title"];
}

bool ChatBot::getAutoTitleEnabled() const {
    const auto cfg = autoTitleConfig();
    return cfg.contains("enabled") && cfg["enabled"].is_boolean() && cfg["enabled"].get<bool>();
}

QString ChatBot::getAutoTitleModelId() const {
    const auto cfg = autoTitleConfig();
    return cfg.contains("modelId") && cfg["modelId"].is_string()
             ? QString::fromStdString(cfg["modelId"].get<std::string>())
             : QString();
}

int ChatBot::getAutoTitleFrequency() const {
    const auto cfg = autoTitleConfig();
    return cfg.contains("frequency") && cfg["frequency"].is_number_integer() && cfg["frequency"] == 3 ? 3 : 0;
}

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
void ChatBot::setAutoTitleFrequency(int frequency) { setAutoTitleConfig("frequency", frequency == 3 ? 3 : 0); }

void ChatBot::cancelTitleRequest() {
    auto* reply  = m_titleReply;
    m_titleReply = nullptr;
    m_httpRunner.cancel(reply, this);
}

void ChatBot::completedRound() {
    if (m_cancelled || m_responseSessionId != m_currentSessionId || !m_sessions.contains(m_currentSessionId)) return;
    auto& session = m_sessions[m_currentSessionId];
    if (session.messages.isEmpty()) return;
    const auto& answer = session.messages.last();
    // “完成一轮”的严格口径：用户发了一条消息，且这一轮以最终 assistant 回答结束。
    // 工具续轮（assistant 只带 tool_calls）不算；同一轮里完成回调可能来多次，靠下面按
    // user messageId 的 completedUserIds 去重——模型多调几次工具、多说几句话都不会多计一轮。
    if (answer.role != "assistant" || answer.messageId != m_responseMessageId
        || (!answer.toolCallsJson.isEmpty() && answer.toolCallsJson != "[]")
        || (answer.content.isEmpty() && answer.parts.isEmpty()))
        return;
    // 工具结果还没提交（批处理未 flush）说明这一轮没结束，不能计轮。
    if (m_toolTracker.hasBatch() || m_toolTracker.hasActiveNonServerTool()) return;
    QString userId;
    for (auto it = session.messages.crbegin(); it != session.messages.crend(); ++it) {
        if (it->role == "user") {
            userId = it->messageId;
            break;
        }
    }
    if (userId.isEmpty()) {
        debug("Round not counted: session={} 找不到用户消息", m_currentSessionId.toStdString());
        return;
    }
    if (session.completedUserIds.contains(userId)) {
        debug(
            "Round not counted: session={} 该用户消息已计过轮次 (user={})",
            m_currentSessionId.toStdString(),
            userId.toStdString()
        );
        return;
    }
    session.completedUserIds.insert(userId);
    session.lastCompletedUserId = userId;
    ++session.completedRounds;

    // 原生标题兜底：官方指南建议“响应不带标题时自行兜底，例如取用户消息的前若干字符”。
    // 只在确实请求过原生标题、且服务端没给标题的会话上做一次（有标题 / 手动改名都不覆盖）。
    const auto sessionId = m_currentSessionId;
    if (getDeepseekSessionTitleActive() && m_nativeTitleRequested.contains(sessionId)
        && (isPlaceholderSessionTitle(session.title) || session.previewTitle) && !session.manualTitle) {
        // 只用用户正文：附件上下文（parts 里的 text 段）是“用户引用了以下文件…”这类机器文本，
        // 拿来当标题没有意义。
        for (const auto& message : session.messages) {
            if (message.role != "user") continue;
            const QString text = message.content.simplified();
            if (text.isEmpty()) continue;
            session.title        = text.left(16);
            // 兜底标题也是预览性质（官方指南："响应不一定带标题，请自行兜底"）。
            session.previewTitle = true;
            session.updatedAt    = QDateTime::currentDateTime().toString(Qt::ISODate);
            emit sessionsChanged();
            break;
        }
    }

    saveSessions();
    const auto id  = m_currentSessionId;
    const int  seq = m_requestSeq;
    info(
        "Round completed: session={}, round={}, frequency={}, user={}",
        id.toStdString(),
        session.completedRounds,
        getAutoTitleFrequency(),
        userId.toStdString()
    );
    QTimer::singleShot(0, this, [this, id, seq] { requestAutoTitle(id, seq); });
}

void ChatBot::requestAutoTitle(const QString& sessionId, int requestSeq) {
    if (requestSeq != m_requestSeq || sessionId != m_currentSessionId || !m_sessions.contains(sessionId)
        || !getAutoTitleEnabled() || m_cancelled)
        return;
    // 标题模型“冻结为 DeepSeek 原生标题”：没有独立标题接口，原生标题由对话请求里的
    // title 开关顺带生成（见 makeApiRequest / applyNativeSessionTitle），所以这里不再单独发请求。
    if (getDeepseekSessionTitleActive()) {
        info("Auto-title skipped: DeepSeek native title handles this session (session={})", sessionId.toStdString());
        return;
    }
    auto&     session   = m_sessions[sessionId];
    const int round     = session.completedRounds;
    const int frequency = getAutoTitleFrequency();
    const int attempt   = session.titleAttemptRound;
    // 刷新条件只看“用户与 AI 完成了几轮互动”：frequency == 0 表示只在首轮生成，
    // 否则第 frequency、2*frequency… 轮刷新；且同一轮只尝试一次（attempt 兜住失败重试）。
    const bool due = frequency == 0 ? round == 1 : (round > 0 && round % frequency == 0);
    if (session.manualTitle || round <= attempt || !due) {
        debug(
            "Auto-title skipped: session={}, round={}, frequency={}, attempt={}, manualTitle={}",
            sessionId.toStdString(),
            round,
            frequency,
            attempt,
            session.manualTitle
        );
        return;
    }
    info(
        "Auto-title due: session={}, round={}, frequency={}, attempt={}",
        sessionId.toStdString(),
        round,
        frequency,
        attempt
    );
    const auto  modelId  = getAutoTitleModelId().toStdString();
    const json* modelPtr = m_modelCatalog.findModel(modelId);
    if (!modelPtr) {
        warn("Auto-title skipped: selected model is missing (session={}, round={})", sessionId.toStdString(), round);
        return;
    }
    const json model = *modelPtr;
    const QString endpoint = QString::fromStdString(model.value("endpoint", ""));
    const QString key      = QString::fromStdString(model.value("apiKey", ""));
    if (endpoint.isEmpty() || key.isEmpty()) {
        warn("Auto-title skipped: model endpoint/key is not configured (session={}, round={})",
             sessionId.toStdString(), round);
        return;
    }

    const QString prompt = buildAutoTitlePrompt(session.messages);
    if (prompt.isEmpty()) return;

    const bool  responses = model.value("apiProtocol", "chat_completions") == "responses";
    const bool  anthropic = !responses && endpoint.contains("/messages");
    QJsonObject extraParams;
    if (model.contains("extraParams")) {
        const auto       extra = model["extraParams"];
        const QByteArray bytes = QByteArray::fromStdString(extra.is_string() ? extra.get<std::string>() : extra.dump());
        extraParams            = QJsonDocument::fromJson(bytes).object();
    }
    const QJsonObject body = buildAutoTitleRequestBody(
        QString::fromStdString(model.value("modelId", "")),
        extraParams,
        prompt,
        responses,
        anthropic
    );
    HttpRequestOptions opts;
    opts.contentType = QStringLiteral("application/json");
    if (anthropic) opts.anthropicApiKey = key.toUtf8();
    else opts.bearerToken = key.toUtf8();
    opts.timeoutMs = 20000;
    opts.maxBytes  = 64 * 1024;
    opts.auxiliary = true;

    cancelTitleRequest();
    session.titleAttemptRound = round; // Failures are bounded to one attempt per scheduled round.
    saveSessions();
    const auto configSnapshot       = autoTitleConfig();
    const auto conversationSnapshot = session.messages;
    info(
        "Auto-title request started: session={}, round={}, frequency={}, attempt={}, protocol={}, promptChars={}",
        sessionId.toStdString(),
        round,
        frequency,
        attempt,
        responses ? "responses" : (anthropic ? "anthropic" : "chat-completions"),
        prompt.size()
    );
    m_titleReply = m_httpRunner.post(
        this,
        QUrl(endpoint),
        QJsonDocument(body).toJson(QJsonDocument::Compact),
        opts,
        [this,
         sessionId,
         requestSeq,
         round,
         configSnapshot,
         conversationSnapshot,
         model,
         modelId,
         responses,
         anthropic](const HttpResponse& resp) {
            m_titleReply = nullptr;
            const bool ok = !resp.timedOut && !resp.tooLarge && resp.error == QNetworkReply::NoError;
            if (!ok || requestSeq != m_requestSeq || sessionId != m_currentSessionId || !m_sessions.contains(sessionId)
                || configSnapshot != autoTitleConfig()) {
                warn("Auto-title reply rejected: session={}, round={}, networkOk={}, requestCurrent={}, sessionCurrent={}, configCurrent={}",
                     sessionId.toStdString(), round, ok, requestSeq == m_requestSeq,
                     sessionId == m_currentSessionId && m_sessions.contains(sessionId),
                     configSnapshot == autoTitleConfig());
                return;
            }
            const json* currentModel = m_modelCatalog.findModel(modelId);
            const bool  sameModel    = currentModel != nullptr && *currentModel == model;
            auto& target = m_sessions[sessionId];
            if (!sameModel || target.manualTitle || target.completedRounds != round
                || !sameConversation(target.messages, conversationSnapshot))
                return;
            const QString candidate = extractAutoTitleResponse(resp.body, responses, anthropic);
            if (candidate.isEmpty()) return;
            // 标题没变就不要写盘、也不要发 sessionsChanged（列表重排/闪烁都来自多余的通知）。
            if (candidate == target.title) {
                debug(
                    "Auto-title unchanged: session={}, round={}, title={}",
                    sessionId.toStdString(),
                    round,
                    candidate.toStdString()
                );
                return;
            }
            target.title     = candidate;
            target.updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
            saveSessions();
            emit sessionsChanged();
        }
    );
}

QString ChatBot::getCurrentSessionId() { return m_currentSessionId; }

QString ChatBot::getSessions() {
    json result;
    result["activeSessionId"] = m_currentSessionId.toStdString();
    json sessionsArr          = json::array();

    for (auto it = m_sessions.constBegin(); it != m_sessions.constEnd(); ++it) {
        const SessionData& session = it.value();
        if (session.messages.isEmpty()) continue;
        json sessionObj;
        sessionObj["id"]                 = session.id.toStdString();
        sessionObj["title"]              = session.title.toStdString();
        sessionObj["createdAt"]          = session.createdAt.toStdString();
        sessionObj["lastConversationAt"] = session.lastConversationAt.toStdString();
        sessionObj["updatedAt"]          = session.updatedAt.toStdString();
        sessionObj["messageCount"]       = conversationMessageCount(session.messages);
        sessionsArr.push_back(sessionObj);
    }
    result["sessions"] = sessionsArr;
    return QString::fromStdString(result.dump(2));
}

bool ChatBot::switchSession(const QString& sessionId) {
    if (!m_sessions.contains(sessionId)) {
        warn("切换会话失败：未找到 id={}", sessionId.toStdString());
        return false;
    }
    if (m_currentSessionId == sessionId) return true;

    // 先收尾旧会话进行中的请求与工具调用
    cancelTitleRequest();
    if (hasForegroundReplies() || m_toolTracker.hasBatch() || m_shellExecutor.hasPending()
        || m_shellExecutor.hasActive() || m_shellExecutor.hasQueued()) {
        cancelRequest();
    }
    // 不在这里丢弃"空"的旧会话：空会话不写索引，一旦它离开 m_sessions，紧随其后的
    // saveSessions() 就会把它的磁盘文件当成孤儿删掉——表现就是点一下历史记录、上一段对话
    // 消失。空会话只能在用户显式删除时清理。
    m_currentSessionId = sessionId;
    saveSessions();
    emit messagesChanged();
    emit sessionSwitched(sessionId);
    // 用量统计跟着会话走：切换到该会话自己的累计值（没有记录就是 0）。
    emit usageStatsChanged();
    // #21-3：切会话后后台预热该会话历史图片缓存。
    warmAttachmentCache(m_sessions[sessionId]);
    info("已切换到会话: {}", sessionId.toStdString());
    return true;
}

QString ChatBot::createSession(const QString& title) {
    if (m_sessions.contains(m_currentSessionId) && currentMessages().isEmpty()) {
        cancelRequest();
        // 复用同一个空会话开新对话：用量统计同样归零（“新会话”语义）。
        m_usageTracker.removeSession(m_currentSessionId);
        emit usageStatsChanged();
        return m_currentSessionId;
    }
    cancelTitleRequest();
    SessionData session;
    session.id        = QUuid::createUuid().toString(QUuid::WithoutBraces);
    session.title     = title.isEmpty() ? "新对话" : title;
    session.createdAt = QDateTime::currentDateTime().toString(Qt::ISODate);
    session.updatedAt = session.createdAt;

    if (hasForegroundReplies() || m_toolTracker.hasBatch() || m_shellExecutor.hasPending()
        || m_shellExecutor.hasActive() || m_shellExecutor.hasQueued()) {
        cancelRequest();
    }

    m_sessions.insert(session.id, session);
    m_currentSessionId = session.id;
    // 新会话从零开始统计用量。
    m_usageTracker.removeSession(session.id);
    saveSessions();
    emit messagesChanged();
    emit sessionsChanged();
    emit sessionSwitched(session.id);
    emit usageStatsChanged();
    info("已创建新会话: {} ({})", session.title.toStdString(), session.id.toStdString());
    return session.id;
}

bool ChatBot::deleteSession(const QString& sessionId) {
    if (sessionId == m_currentSessionId) cancelTitleRequest();
    // 删除当前会话前先收尾进行中的请求
    if (sessionId == m_currentSessionId
        && (hasForegroundReplies() || m_toolTracker.hasBatch() || m_shellExecutor.hasPending()
            || m_shellExecutor.hasActive() || m_shellExecutor.hasQueued())) {
        cancelRequest();
    }

    if (!m_sessions.contains(sessionId)) {
        warn("删除会话失败：未找到 id={}", sessionId.toStdString());
        return false;
    }
    m_observedMessages.remove(sessionId);
    m_sessions.remove(sessionId);
    m_usageTracker.removeSession(sessionId);
    AttachmentManager::removeSession(QFileInfo(sessionsFilePath()).absolutePath(), sessionId);
    if (m_currentSessionId == sessionId) {
        cancelTitleRequest();
        m_currentSessionId.clear();
        ensureCurrentSession();
        emit messagesChanged();
        emit sessionSwitched(m_currentSessionId);
    }
    emit usageStatsChanged();
    saveSessions();
    emit sessionsChanged();
    info("已删除会话: {}", sessionId.toStdString());
    return true;
}

bool ChatBot::setSessionPreviewTitle(const QString& sessionId, const QString& newTitle) {
    if (!m_sessions.contains(sessionId) || newTitle.trimmed().isEmpty()) return false;
    auto& session = m_sessions[sessionId];
    // 只覆盖"还没标题"的会话：手动改名（manualTitle）和已经兜过预览串的都不再改。
    if (session.manualTitle || !isPlaceholderSessionTitle(session.title)) return false;
    session.title        = newTitle.trimmed();
    // 标记成预览：DeepSeek 原生标题回来时必须能覆盖它。以前没有这个标记，
    // 于是响应里的标题被 applyNativeSessionTitle() 的"已有标题就不覆盖"判成已存在 ——
    // 真机上就是"开与不开没区别"（列表里永远是发送时那句用户原话）。
    session.previewTitle = true;
    session.updatedAt    = QDateTime::currentDateTime().toString(Qt::ISODate);
    m_sessionsDirty = true;
    m_saveTimer->start();
    emit sessionsChanged();
    return true;
}

bool ChatBot::renameSession(const QString& sessionId, const QString& newTitle) {
    if (!m_sessions.contains(sessionId)) {
        warn("重命名会话失败：未找到 id={}", sessionId.toStdString());
        return false;
    }
    if (newTitle.trimmed().isEmpty()) return false;
    if (sessionId == m_currentSessionId) cancelTitleRequest();
    m_sessions[sessionId].manualTitle = true;
    m_sessions[sessionId].title       = newTitle.trimmed();
    m_sessions[sessionId].updatedAt   = QDateTime::currentDateTime().toString(Qt::ISODate);
    saveSessions();
    emit sessionsChanged();
    info("会话已重命名: {} -> {}", sessionId.toStdString(), newTitle.toStdString());
    return true;
}

QVariantList ChatBot::getSessionMessages(const QString& sessionId) {
    QVariantList messageList;
    if (!m_sessions.contains(sessionId)) return messageList;
    for (const auto& msg : m_sessions[sessionId].messages) {
        QVariantMap m;
        m["role"]    = msg.role;
        m["content"] = msg.content;
        messageList.append(m);
    }
    return messageList;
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
    if (!getDeepseekSessionTitleActive()) return false;
    // 「会话标题」这个模型能力开关本身就是授权，不再要求外层 ai.auto_title.enabled：
    // 后者默认是 false（见 Config 默认值），再要求它等于让原生标题默认永远静默 ——
    // 真机反馈"开了没区别"的一半原因就是这个。冻结语义也没变：原生标题生效期间
    // requestAutoTitle() 会跳过本会话，不需要外层开关来"关掉"本地标题模型。
    // 官方文档核对（2026-11-22）：请求体是 "title": {"enabled": true}，
    // Chat Completions 流式取最后一个 chunk 的 choices[0].delta.title、非流式取
    // choices[0].message.title；Responses/Messages 取顶层 title 或 response.title ——
    // 与本文件的 extractSessionTitle() 一致。
    if (!m_sessions.contains(m_currentSessionId)) return false;
    const auto& session = m_sessions[m_currentSessionId];
    if (session.manualTitle || session.completedRounds > 0
        || (!session.previewTitle && !isPlaceholderSessionTitle(session.title)))
        return false;
    // 官方建议只在会话第一次请求上开启 title（响应最多多等 5 秒），每个会话只发一次。
    return !m_nativeTitleRequested.contains(m_currentSessionId);
}

void ChatBot::applyNativeSessionTitle(const QString& title) {
    const QString value = title.simplified();
    if (value.isEmpty() || value.size() > 80 || value.contains("data:", Qt::CaseInsensitive)) return;
    if (!m_sessions.contains(m_currentSessionId)) return;
    auto& session = m_sessions[m_currentSessionId];
    // 手动改名优先，与本地自动标题同样的保护；已经有真实标题也不覆盖。
    // 但"发送时用用户原话兜出来的预览标题"必须能被覆盖：那条预览串在请求发出时就写进
    // session.title 了，而原生标题要等响应回来，否则这里永远判定"已有标题"而丢弃。
    if (session.manualTitle) return;
    if (!isPlaceholderSessionTitle(session.title) && !session.previewTitle) return;
    session.previewTitle = false;
    session.title     = value.left(32);
    session.updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
    saveSessions();
    emit sessionsChanged();
    info("已应用 DeepSeek 原生会话标题: {}", session.title.toStdString());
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

void ChatBot::injectToolDefinitions(QJsonObject& requestBody) {
    ToolRegistryOptions opts;
    opts.usesResponsesApi    = usesResponsesApi();
    opts.deepseekAdapter     = deepseekAdapterActive();
    opts.anthropicEndpoint   = m_apiEndpoint.contains(QStringLiteral("/messages"), Qt::CaseInsensitive);
    opts.capNativeWebTools   = m_capNativeWebTools;
    opts.nativeSearchEnabled = m_webSearch.nativeEnabled();
    opts.nativeSearchActive  = getNativeSearchActive();
    opts.capReadUrl          = m_capReadUrl;
    opts.capImageGeneration  = m_capImageGeneration;
    opts.searchToolAvailable = searchToolAvailable();
    opts.toolsEnabled        = m_toolsEnabled;
    opts.capToolCall         = m_capToolCall;
    opts.shellMode           = m_shellExecutor.mode();
    mod::chatbot::injectToolDefinitions(requestBody, opts);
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
        prepareTool(i, json::parse(QJsonDocument(call).toJson().toStdString()));
        m_toolTracker.registerBatchEntry(id, call["function"].toObject()["name"].toString());
    }
    // Store repaired IDs only locally and in the API's own tool_calls field.
    for (auto& message : currentMessages()) {
        if (message.messageId == m_responseMessageId) {
            message.toolCallsJson = QString::fromUtf8(QJsonDocument(calls).toJson(QJsonDocument::Compact));
            message.toolStates    = m_toolTracker.states();
        }
    }
    emit toolCallReceived(toolCallsJson);
    for (const auto& value : calls) {
        if (m_cancelled) break;
        const auto call     = value.toObject();
        const auto id       = call["id"].toString();
        const auto fn       = call["function"].toObject();
        const auto name     = fn["name"].toString();
        const auto args     = QJsonDocument::fromJson(fn["arguments"].toString().toUtf8());
        const bool search   = name == "web_search" || name == "tavily_search" || name == "deepseek_search";
        const bool shell    = name == "shell_exec";
        const auto argument = args.object().value(search ? "query" : "command");
        QString    failure;
        if (invalidIds.contains(id) || !args.isObject() || !argument.isString()
            || argument.toString().trimmed().isEmpty())
            failure = "工具调用参数无效或不完整，本次没有执行。";
        else if (shell && !m_toolsEnabled)
            failure = "工具调用（Shell）已被用户关闭，本次没有执行。";
        else if (!(search && searchToolAvailable()) && !(shell && m_capToolCall && getShellToolEnabled()))
            failure = "工具 " + name + " 当前不可用或未启用，本次没有执行。";
        // Shell 命令一律先经过结构解析 + 策略判定（off 模式在上面已按“工具不可用”拦截）。
        mod::shell::Decision shellDecision;
        if (failure.isEmpty() && shell) {
            shellDecision = mod::shell::evaluateCommand(argument.toString().toStdString(), shellPolicyConfig());
            if (!shellDecision.allowed && !shellDecision.needsConfirm) {
                failure = QString::fromStdString(shellDecision.reason);
                warn(
                    "Shell 策略拒绝 [{}], mode={}, code={}, reason={}",
                    id.toStdString(),
                    mod::shell::toolModeName(m_shellExecutor.mode()),
                    mod::shell::decisionCodeName(shellDecision.code),
                    shellDecision.reason
                );
            }
        }
        if (!failure.isEmpty()) {
            updateTool(id, "error", failure, failure);
            submitToolResultBatched(id, name, failure);
            if (shell) emit shellCommandFinished(id, false, failure, fn["arguments"].toString());
        } else if (search) {
            executeWebSearch(id, argument.toString());
        } else if (shellDecision.needsConfirm) {
            // 只有 confirm 模式逐条询问；其余开启模式直接执行或拒绝。
            m_shellExecutor.addPending(id, argument.toString());
        } else {
            // 无需逐条确认：策略放行后入队，仍受并发/超时/输出/取消约束。
            updateTool(
                id,
                "pending",
                "自动执行（" + getShellMode() + "）：" + QString::fromStdString(shellDecision.summary),
                argument.toString()
            );
            QueuedShellExec request;
            request.toolCallId = id;
            request.command    = argument.toString();
            request.sessionId  = m_currentSessionId;
            request.batchId    = m_responseMessageId;
            request.requestSeq = m_requestSeq;
            request.automatic  = true;
            info(
                "Shell automatic 放行 [{}], code={}, summary={}",
                id.toStdString(),
                mod::shell::decisionCodeName(shellDecision.code),
                shellDecision.summary
            );
            m_shellExecutor.enqueue(request);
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
    m_shellExecutor.approve(toolCallId, m_currentSessionId, m_responseMessageId, m_requestSeq);
}

void ChatBot::denyShellCommand(const QString& toolCallId) { m_shellExecutor.deny(toolCallId); }

bool ChatBot::isShellRequestCurrent(const QueuedShellExec& request) const {
    return request.requestSeq == m_requestSeq && request.sessionId == m_currentSessionId
        && request.batchId == m_responseMessageId;
}

void ChatBot::abortAllShellExecs(const QString& reason) { m_shellExecutor.abortAll(reason); }

void ChatBot::abortAutomaticShellExecs(const QString& reason) { m_shellExecutor.abortAutomatic(reason); }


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
