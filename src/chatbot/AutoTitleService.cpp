// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "chatbot/AutoTitleService.h"

#include "chatbot/RequestBuilder.h"

#include <QDateTime>
#include <QJsonDocument>
#include <QJsonObject>

namespace mod::chatbot {

using json = nlohmann::json;

bool autoTitleEnabledFromConfig(const json& cfg) {
    return cfg.is_object() && cfg.contains("enabled") && cfg["enabled"].is_boolean() && cfg["enabled"].get<bool>();
}

QString autoTitleModelIdFromConfig(const json& cfg) {
    return cfg.is_object() && cfg.contains("modelId") && cfg["modelId"].is_string()
             ? QString::fromStdString(cfg["modelId"].get<std::string>())
             : QString();
}

int autoTitleFrequencyFromConfig(const json& cfg) {
    return cfg.is_object() && cfg.contains("frequency") && cfg["frequency"].is_number_integer() && cfg["frequency"] == 3
             ? 3
             : 0;
}

int normalizeAutoTitleFrequency(int frequency) { return frequency == 3 ? 3 : 0; }

bool isAutoTitleDue(const SessionData& session, int frequency) {
    const int  round   = session.completedRounds;
    const int  attempt = session.titleAttemptRound;
    const bool due     = frequency == 0 ? round == 1 : (round > 0 && round % frequency == 0);
    return !session.manualTitle && round > attempt && due;
}

bool applyNativeSessionTitleToSession(SessionData& session, const QString& rawTitle) {
    const QString value = rawTitle.simplified();
    if (value.isEmpty() || value.size() > 80 || value.contains(QStringLiteral("data:"), Qt::CaseInsensitive))
        return false;
    // 手动改名优先，与本地自动标题同样的保护；已经有真实标题也不覆盖。
    // 但"发送时用用户原话兜出来的预览标题"必须能被覆盖：那条预览串在请求发出时就写进
    // session.title 了，而原生标题要等响应回来，否则这里永远判定"已有标题"而丢弃。
    if (session.manualTitle) return false;
    if (!isPlaceholderSessionTitle(session.title) && !session.previewTitle) return false;
    session.previewTitle = false;
    session.title        = value.left(32);
    session.updatedAt    = QDateTime::currentDateTime().toString(Qt::ISODate);
    return true;
}

bool applyNativeFallbackPreviewTitle(SessionData& session) {
    if ((!isPlaceholderSessionTitle(session.title) && !session.previewTitle) || session.manualTitle) return false;
    // 只用用户正文：附件上下文（parts 里的 text 段）是机器文本，拿来当标题没有意义。
    for (const auto& message : session.messages) {
        if (message.role != QLatin1String("user")) continue;
        const QString text = message.content.simplified();
        if (text.isEmpty()) continue;
        session.title        = text.left(16);
        session.previewTitle = true;
        session.updatedAt    = QDateTime::currentDateTime().toString(Qt::ISODate);
        return true;
    }
    return false;
}

RoundCompletionResult recordCompletedRound(
    SessionData&   session,
    const QString& responseMessageId,
    bool           hasActiveTools,
    bool           deepseekTitleActive,
    bool           nativeTitleRequested
) {
    RoundCompletionResult result;
    if (session.messages.isEmpty()) return result;
    const auto& answer = session.messages.last();
    // “完成一轮”的严格口径：用户发了一条消息，且这一轮以最终 assistant 回答结束。
    // 工具续轮（assistant 只带 tool_calls）不算；同一轮里完成回调可能来多次，靠下面按
    // user messageId 的 completedUserIds 去重。
    if (answer.role != QLatin1String("assistant") || answer.messageId != responseMessageId
        || (!answer.toolCallsJson.isEmpty() && answer.toolCallsJson != QLatin1String("[]"))
        || (answer.content.isEmpty() && answer.parts.isEmpty()))
        return result;
    if (hasActiveTools) return result;

    QString userId;
    for (auto it = session.messages.crbegin(); it != session.messages.crend(); ++it) {
        if (it->role == QLatin1String("user")) {
            userId = it->messageId;
            break;
        }
    }
    if (userId.isEmpty() || session.completedUserIds.contains(userId)) {
        result.userId = userId;
        return result;
    }

    session.completedUserIds.insert(userId);
    session.lastCompletedUserId = userId;
    ++session.completedRounds;

    result.counted         = true;
    result.completedRounds = session.completedRounds;
    result.userId          = userId;

    if (deepseekTitleActive && nativeTitleRequested) {
        result.fallbackTitleApplied = applyNativeFallbackPreviewTitle(session);
    }
    return result;
}

AutoTitleService::AutoTitleService(HttpRequestRunner* runner) : m_runner(runner) {}

void AutoTitleService::emitInfo(const std::string& msg) const {
    if (m_callbacks.logInfo) m_callbacks.logInfo(msg);
}

void AutoTitleService::emitWarn(const std::string& msg) const {
    if (m_callbacks.logWarn) m_callbacks.logWarn(msg);
}

void AutoTitleService::emitDebug(const std::string& msg) const {
    if (m_callbacks.logDebug) m_callbacks.logDebug(msg);
}

bool AutoTitleService::isNativeTitleWanted(
    const QString&     sessionId,
    const SessionData& session,
    bool               deepseekTitleActive
) const {
    if (!deepseekTitleActive) return false;
    // 「会话标题」这个模型能力开关本身就是授权，不再要求外层 ai.auto_title.enabled。
    if (session.manualTitle || session.completedRounds > 0
        || (!session.previewTitle && !isPlaceholderSessionTitle(session.title)))
        return false;
    // 官方建议只在会话第一次请求上开启 title（响应最多多等 5 秒），每个会话只发一次。
    return !m_nativeTitleRequested.contains(sessionId);
}

void AutoTitleService::markNativeTitleRequested(const QString& sessionId) {
    m_nativeTitleRequested.insert(sessionId);
}

bool AutoTitleService::hasNativeTitleRequested(const QString& sessionId) const {
    return m_nativeTitleRequested.contains(sessionId);
}

void AutoTitleService::cancel(QObject* receiver) {
    auto* reply  = m_titleReply;
    m_titleReply = nullptr;
    if (reply && m_runner) m_runner->cancel(reply, receiver);
}

void AutoTitleService::requestIfDue(QObject* context, const QString& sessionId, int requestSeq) {
    if (!m_callbacks.isCurrent || !m_callbacks.isCurrent(requestSeq, sessionId)) return;
    if (m_callbacks.isCancelled && m_callbacks.isCancelled()) return;
    const json configSnapshot = m_callbacks.readAutoTitleConfig ? m_callbacks.readAutoTitleConfig() : json::object();
    if (!autoTitleEnabledFromConfig(configSnapshot)) return;

    SessionData* session = m_callbacks.findSession ? m_callbacks.findSession(sessionId) : nullptr;
    if (!session) return;

    // 标题模型“冻结为 DeepSeek 原生标题”：没有独立标题接口，原生标题由对话请求里的 title 开关顺带生成。
    if (m_callbacks.deepseekSessionTitleActive && m_callbacks.deepseekSessionTitleActive()) {
        emitInfo(
            "Auto-title skipped: DeepSeek native title handles this session (session=" + sessionId.toStdString() + ")"
        );
        return;
    }

    const int round     = session->completedRounds;
    const int frequency = autoTitleFrequencyFromConfig(configSnapshot);
    const int attempt   = session->titleAttemptRound;
    if (!isAutoTitleDue(*session, frequency)) {
        emitDebug(
            "Auto-title skipped: session=" + sessionId.toStdString() + ", round=" + std::to_string(round)
            + ", frequency=" + std::to_string(frequency) + ", attempt=" + std::to_string(attempt)
            + ", manualTitle=" + (session->manualTitle ? "true" : "false")
        );
        return;
    }
    emitInfo(
        "Auto-title due: session=" + sessionId.toStdString() + ", round=" + std::to_string(round)
        + ", frequency=" + std::to_string(frequency) + ", attempt=" + std::to_string(attempt)
    );

    const std::string modelId  = autoTitleModelIdFromConfig(configSnapshot).toStdString();
    const json*       modelPtr = m_callbacks.findModel ? m_callbacks.findModel(modelId) : nullptr;
    if (!modelPtr) {
        emitWarn(
            "Auto-title skipped: selected model is missing (session=" + sessionId.toStdString()
            + ", round=" + std::to_string(round) + ")"
        );
        return;
    }
    const json    model    = *modelPtr;
    const QString endpoint = QString::fromStdString(model.value("endpoint", ""));
    const QString key      = QString::fromStdString(model.value("apiKey", ""));
    if (endpoint.isEmpty() || key.isEmpty()) {
        emitWarn(
            "Auto-title skipped: model endpoint/key is not configured (session=" + sessionId.toStdString()
            + ", round=" + std::to_string(round) + ")"
        );
        return;
    }

    const QString prompt = buildAutoTitlePrompt(session->messages);
    if (prompt.isEmpty()) return;

    const bool  responses = model.value("apiProtocol", "chat_completions") == "responses";
    const bool  anthropic = !responses && endpoint.contains(QLatin1String("/messages"));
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
    opts.timeoutMs = kTimeoutMs;
    opts.maxBytes  = kMaxBytes;
    opts.auxiliary = true;

    cancel(context);
    session->titleAttemptRound = round; // Failures are bounded to one attempt per scheduled round.
    if (m_callbacks.saveSessions) m_callbacks.saveSessions();

    const auto conversationSnapshot = session->messages;
    emitInfo(
        "Auto-title request started: session=" + sessionId.toStdString() + ", round=" + std::to_string(round)
        + ", frequency=" + std::to_string(frequency) + ", attempt=" + std::to_string(attempt) + ", protocol="
        + (responses ? "responses" : (anthropic ? "anthropic" : "chat-completions"))
        + ", promptChars=" + std::to_string(prompt.size())
    );

    auto onFinished = [this,
                       sessionId,
                       requestSeq,
                       round,
                       configSnapshot,
                       conversationSnapshot,
                       model,
                       modelId,
                       responses,
                       anthropic](const HttpResponse& resp) {
        m_titleReply             = nullptr;
        const bool ok            = !resp.timedOut && !resp.tooLarge && resp.error == QNetworkReply::NoError;
        const bool isCurrent     = m_callbacks.isCurrent && m_callbacks.isCurrent(requestSeq, sessionId);
        const json currentConfig = m_callbacks.readAutoTitleConfig ? m_callbacks.readAutoTitleConfig() : json::object();
        SessionData* target      = m_callbacks.findSession ? m_callbacks.findSession(sessionId) : nullptr;
        const bool configSame    = (configSnapshot == currentConfig);
        if (!ok || !isCurrent || !target || !configSame) {
            emitWarn(
                "Auto-title reply rejected: session=" + sessionId.toStdString() + ", round=" + std::to_string(round)
                + ", networkOk=" + (ok ? "true" : "false") + ", requestCurrent=" + (isCurrent ? "true" : "false")
                + ", sessionCurrent=" + (target ? "true" : "false") + ", configCurrent=" + (configSame ? "true" : "false")
            );
            return;
        }
        const json* currentModel = m_callbacks.findModel ? m_callbacks.findModel(modelId) : nullptr;
        const bool  sameModel    = currentModel != nullptr && *currentModel == model;
        if (!sameModel || target->manualTitle || target->completedRounds != round
            || !sameConversation(target->messages, conversationSnapshot))
            return;
        const QString candidate = extractAutoTitleResponse(resp.body, responses, anthropic);
        if (candidate.isEmpty()) return;
        // 标题没变就不要写盘、也不要发 sessionsChanged（列表重排/闪烁都来自多余的通知）。
        if (candidate == target->title) {
            emitDebug(
                "Auto-title unchanged: session=" + sessionId.toStdString() + ", round=" + std::to_string(round)
                + ", title=" + candidate.toStdString()
            );
            return;
        }
        target->title     = candidate;
        target->updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
        if (m_callbacks.saveSessions) m_callbacks.saveSessions();
        if (m_callbacks.onSessionsChanged) m_callbacks.onSessionsChanged();
    };

    const QByteArray payload = QJsonDocument(body).toJson(QJsonDocument::Compact);
    if (m_poster) {
        m_titleReply = m_poster(context, QUrl(endpoint), payload, opts, std::move(onFinished));
    } else if (m_runner) {
        m_titleReply = m_runner->post(context, QUrl(endpoint), payload, opts, std::move(onFinished));
    }
}

} // namespace mod::chatbot
