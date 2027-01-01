// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "chatbot/StreamSession.h"

#include "chatbot/RequestBuilder.h"
#include "chatbot/StreamText.h"

#include <QJsonDocument>

namespace mod::chatbot {

bool StreamSession::isCancelled() const { return m_callbacks.isCancelled && m_callbacks.isCancelled(); }

bool StreamSession::hasToolStates() const { return m_callbacks.hasToolStates && m_callbacks.hasToolStates(); }

QString StreamSession::sanitizeAnswer(const QString& text) const {
    return m_callbacks.sanitizeAnswerText ? m_callbacks.sanitizeAnswerText(text) : text;
}

QString StreamSession::serializeBufferedToolCalls() const {
    QJsonArray arr;
    for (auto it = m_toolCallsBuffer.constBegin(); it != m_toolCallsBuffer.constEnd(); ++it) arr.append(it.value());
    return QString::fromUtf8(QJsonDocument(arr).toJson(QJsonDocument::Compact));
}

void StreamSession::commitAssistantMessage(
    const QString&              content,
    const QString&              reasoning,
    const QString&              toolCallsJson,
    const QVector<MessagePart>& parts,
    bool                        emitChanged
) const {
    if (m_callbacks.onCommitAssistantMessage) {
        m_callbacks.onCommitAssistantMessage(content, reasoning, toolCallsJson, parts, emitChanged);
    }
}

void StreamSession::beginRequest(bool usesResponsesApi) {
    m_streamEndEmitted        = false;
    m_streamProtocolCompleted = false;
    m_lastSanitizeRepairs     = 0;
    reset(usesResponsesApi, false);
}

void StreamSession::beginStream(bool usesResponsesApi, bool parseNativeTitle) {
    m_streamParser.reset(
        usesResponsesApi ? StreamProtocol::Responses : StreamProtocol::ChatCompletions,
        parseNativeTitle
    );
}

void StreamSession::reset(bool usesResponsesApi, bool parseNativeTitle) {
    m_currentStreamBuffer.clear();
    m_currentReasoningBuffer.clear();
    m_embeddedContentBuffer.clear();
    m_embeddedReasoningActive = false;
    m_streamParser.reset(
        usesResponsesApi ? StreamProtocol::Responses : StreamProtocol::ChatCompletions,
        parseNativeTitle
    );
    m_toolCallsBuffer.clear();
    m_serverToolCallActive = false;
    m_serverToolCallName.clear();
}

void StreamSession::appendReasoningChunk(const QString& text) {
    if (text.isEmpty()) return;
    if (m_callbacks.onFirstToken) m_callbacks.onFirstToken();
    m_currentReasoningBuffer += text;
    if (m_callbacks.onReasoningChunk) m_callbacks.onReasoningChunk(text);
}

void StreamSession::appendAnswerChunk(const QString& text) {
    if (text.isEmpty()) return;
    if (m_callbacks.onFirstToken) m_callbacks.onFirstToken();
    m_currentStreamBuffer += text;
    if (m_callbacks.onStreamChunk) m_callbacks.onStreamChunk(text);
}

void StreamSession::emitContentChunk(const QString& content) {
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

void StreamSession::flushEmbeddedContent() {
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

// 用完整正文重新拆分思维链与正文
void StreamSession::reclassifyFinalAnswer() {
    if (m_currentStreamBuffer.isEmpty()) return;
    // 已有独立思维链字段时不再归并
    if (!m_currentReasoningBuffer.isEmpty()) return;

    const EmbeddedContent finalSplit = splitEmbeddedContent(m_currentStreamBuffer);
    if (finalSplit.reasoning.isEmpty()) return;

    if (m_callbacks.logInfo) {
        m_callbacks.logInfo("收尾时从正文中拆出 " + std::to_string(finalSplit.reasoning.size()) + " 字的思维链");
    }
    m_currentReasoningBuffer = finalSplit.reasoning;
    m_currentStreamBuffer    = finalSplit.answer;
}

void StreamSession::finishStream(bool success) {
    if (m_streamEndEmitted) return;
    flushEmbeddedContent();
    // An unsuccessful terminal event/EOF still owns the text already shown to the user.
    if (!success && m_callbacks.onPersistPartialResponse) m_callbacks.onPersistPartialResponse();
    if (success && !isCancelled() && m_callbacks.onCompletedRound) m_callbacks.onCompletedRound();
    if (m_callbacks.onFinishIncompleteTools) m_callbacks.onFinishIncompleteTools();
    m_streamEndEmitted = true;
    if (m_callbacks.onStreamEnd) m_callbacks.onStreamEnd();
}

void StreamSession::feedChunk(const QByteArray& data) {
    if (data.isEmpty()) return;
    const QVector<StreamEvent> events = m_streamParser.feed(data);
    for (const StreamEvent& ev : events) {
        if (m_streamEndEmitted) break;
        handleStreamEvent(ev);
    }
}

void StreamSession::handleStreamEvent(const StreamEvent& ev) {
    switch (ev.type) {
    case StreamEventType::Usage:
        if (m_callbacks.onStageUsage) m_callbacks.onStageUsage(ev.payload);
        break;
    case StreamEventType::NativeTitle:
        if (m_callbacks.onNativeTitle) m_callbacks.onNativeTitle(ev.text);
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
    case StreamEventType::ToolCallUpdate:
        m_toolCallsBuffer[ev.toolIndex] = ev.payload;
        if (m_callbacks.onPrepareTool) m_callbacks.onPrepareTool(ev.toolIndex, ev.payload);
        break;
    case StreamEventType::ServerToolState:
        if (m_callbacks.onUpdateServerTool) m_callbacks.onUpdateServerTool(ev.payload, ev.text);
        if (ev.hasProgress) {
            if (ev.flag) {
                m_serverToolCallActive = false;
                m_serverToolCallName.clear();
            } else {
                m_serverToolCallActive = true;
                m_serverToolCallName   = ev.payload[QStringLiteral("type")].toString();
            }
            if (m_callbacks.onToolCallProgress) m_callbacks.onToolCallProgress(ev.progressText, ev.flag);
        }
        break;
    case StreamEventType::FinishReason:
        m_streamProtocolCompleted = ev.flag;
        break;
    case StreamEventType::Error:
        if (m_serverToolCallActive) {
            if (m_callbacks.onToolCallProgress) {
                m_callbacks.onToolCallProgress(
                    ev.flag ? QStringLiteral("服务器工具执行未完成") : QStringLiteral("已完成：%1").arg(m_serverToolCallName),
                    true
                );
            }
            m_serverToolCallActive = false;
            m_serverToolCallName.clear();
        }
        flushEmbeddedContent();
        m_toolCallsBuffer.clear();
        if (m_callbacks.onError) m_callbacks.onError(QStringLiteral("API 请求失败\n") + ev.text);
        finishStream(false);
        break;
    case StreamEventType::Done: {
        flushEmbeddedContent();
        if (!isCancelled()) reclassifyFinalAnswer();
        if (m_serverToolCallActive) {
            if (m_callbacks.onToolCallProgress) {
                m_callbacks.onToolCallProgress(
                    QStringLiteral("已完成：%1")
                        .arg(m_serverToolCallName.isEmpty() ? QStringLiteral("服务器工具") : m_serverToolCallName),
                    true
                );
            }
            m_serverToolCallActive = false;
            m_serverToolCallName.clear();
        }
        if (!isCancelled()) {
            if (!m_toolCallsBuffer.isEmpty()) {
                const QString toolCallsJson = serializeBufferedToolCalls();
                commitAssistantMessage(m_currentStreamBuffer, m_currentReasoningBuffer, toolCallsJson);
                if (m_callbacks.onDispatchToolCalls) m_callbacks.onDispatchToolCalls(toolCallsJson);
            } else if (!m_currentStreamBuffer.isEmpty() || !m_currentReasoningBuffer.isEmpty() || hasToolStates()) {
                commitAssistantMessage(m_currentStreamBuffer, m_currentReasoningBuffer);
            }
        }
        m_currentStreamBuffer.clear();
        m_currentReasoningBuffer.clear();
        m_toolCallsBuffer.clear();
        if (!isCancelled() && m_callbacks.onCommitUsage) m_callbacks.onCommitUsage();
        finishStream(m_streamProtocolCompleted);
        break;
    }
    case StreamEventType::ResponseCompleted: {
        m_streamProtocolCompleted = true;
        if (!isCancelled() && m_callbacks.onCommitUsage) m_callbacks.onCommitUsage();
        if (m_serverToolCallActive) {
            if (m_callbacks.onToolCallProgress) {
                m_callbacks.onToolCallProgress(
                    QStringLiteral("已完成：%1")
                        .arg(m_serverToolCallName.isEmpty() ? QStringLiteral("服务器工具") : m_serverToolCallName),
                    true
                );
            }
            m_serverToolCallActive = false;
            m_serverToolCallName.clear();
        }
        const QJsonArray& output = ev.output;
        for (const auto& value : output) {
            const auto item = value.toObject();
            const auto type = item[QStringLiteral("type")].toString();
            if (type.endsWith(QStringLiteral("_call")) && type != QStringLiteral("function_call")
                && m_callbacks.onUpdateServerTool) {
                m_callbacks.onUpdateServerTool(
                    item,
                    item[QStringLiteral("status")].toString() == QStringLiteral("failed") ? QStringLiteral("error")
                                                                                          : QStringLiteral("done")
                );
            }
        }
        QStringList          imgWarnings;
        QVector<MessagePart> generatedImages;
        if (m_callbacks.onPersistGeneratedImages) {
            generatedImages = m_callbacks.onPersistGeneratedImages(output, &imgWarnings);
        }
        if (m_callbacks.logWarn) {
            for (const auto& w : imgWarnings) m_callbacks.logWarn(w.toStdString());
        }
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
            emitContentChunk(QStringLiteral("已生成图片"));
            flushEmbeddedContent();
        }
        QString toolCallsJson = responseOutputToolCalls(output);
        if ((toolCallsJson.isEmpty() || toolCallsJson == QStringLiteral("[]")) && !m_toolCallsBuffer.isEmpty()) {
            toolCallsJson = serializeBufferedToolCalls();
        }
        if (!isCancelled() && !toolCallsJson.isEmpty() && toolCallsJson != QStringLiteral("[]")) {
            commitAssistantMessage(m_currentStreamBuffer, m_currentReasoningBuffer, toolCallsJson, generatedImages);
            if (m_callbacks.onDispatchToolCalls) m_callbacks.onDispatchToolCalls(toolCallsJson);
        } else if (
            !isCancelled()
            && (!m_currentStreamBuffer.isEmpty() || !m_currentReasoningBuffer.isEmpty() || hasToolStates())
        ) {
            commitAssistantMessage(m_currentStreamBuffer, m_currentReasoningBuffer, QString(), generatedImages);
        }
        if (!generatedImages.isEmpty() && m_callbacks.onGeneratedImages) {
            m_callbacks.onGeneratedImages(generatedImages);
        }
        m_currentStreamBuffer.clear();
        m_currentReasoningBuffer.clear();
        m_toolCallsBuffer.clear();
        finishStream(m_streamProtocolCompleted);
        break;
    }
    }
}

void StreamSession::handleFinished(const ReplyOutcome& outcome) {
    if (outcome.isStream && m_streamEndEmitted) return;

    if (outcome.error != QNetworkReply::NoError) {
        if (outcome.error == QNetworkReply::OperationCanceledError && isCancelled()) return;
        if (outcome.isStream) finishStream(false);
        QString       detailMsg;
        const QString formattedError = formatApiHttpError(
            outcome.httpStatus,
            outcome.error,
            outcome.errorString,
            outcome.body,
            m_lastSanitizeRepairs,
            &detailMsg
        );
        if ((outcome.httpStatus == 400 || outcome.httpStatus == 422) && m_callbacks.logWarn) {
            m_callbacks.logWarn(
                "API " + std::to_string(outcome.httpStatus) + " 拒绝请求: " + detailMsg.toStdString()
                + " | 历史结构: " + m_lastRequestFacts.toStdString()
            );
        }
        if (m_callbacks.onError) m_callbacks.onError(formattedError);
        return;
    }

    if (outcome.isStream) {
        flushEmbeddedContent();
        if (!isCancelled()) reclassifyFinalAnswer();
        if (!m_toolCallsBuffer.isEmpty()) {
            if (!isCancelled()) {
                const QString toolCallsJson = serializeBufferedToolCalls();
                commitAssistantMessage(m_currentStreamBuffer, m_currentReasoningBuffer, toolCallsJson);
                if (m_callbacks.onDispatchToolCalls) m_callbacks.onDispatchToolCalls(toolCallsJson);
            }
        } else if (!m_currentStreamBuffer.isEmpty() || !m_currentReasoningBuffer.isEmpty() || hasToolStates()) {
            if (!isCancelled()) commitAssistantMessage(m_currentStreamBuffer, m_currentReasoningBuffer);
        }
        m_currentStreamBuffer.clear();
        m_currentReasoningBuffer.clear();
        m_toolCallsBuffer.clear();
        if (m_serverToolCallActive) {
            if (m_callbacks.onToolCallProgress) {
                m_callbacks.onToolCallProgress(QStringLiteral("服务器工具执行未完成"), true);
            }
            m_serverToolCallActive = false;
            m_serverToolCallName.clear();
        }
        if (m_streamProtocolCompleted && !isCancelled() && m_callbacks.onCommitUsage) m_callbacks.onCommitUsage();
        finishStream(m_streamProtocolCompleted);
        return;
    }

    const QJsonDocument doc = QJsonDocument::fromJson(outcome.body);
    if (!doc.isObject()) {
        if (m_callbacks.onError) m_callbacks.onError(QStringLiteral("API 响应格式错误：不是有效的 JSON 对象"));
        return;
    }

    const QJsonObject obj = doc.object();
    if (obj[QStringLiteral("usage")].isObject() && m_callbacks.onStageUsage) {
        m_callbacks.onStageUsage(obj[QStringLiteral("usage")].toObject());
    }
    // 原生会话标题：非流式在顶层 title / choices[0].message.title / response.title
    if (outcome.nativeTitleRequested) {
        const QString nativeTitle = extractSessionTitle(obj);
        if (!nativeTitle.isEmpty() && m_callbacks.onNativeTitle) m_callbacks.onNativeTitle(nativeTitle);
    }
    if (outcome.usesResponsesApi) {
        handleNonStreamResponses(obj);
    } else {
        handleNonStreamChatCompletions(obj, outcome.body);
    }
}

void StreamSession::handleNonStreamResponses(const QJsonObject& obj) {
    if (obj[QStringLiteral("status")].toString() != QStringLiteral("completed")) {
        const QString detail = obj[QStringLiteral("error")].toObject()[QStringLiteral("message")].toString(
            obj[QStringLiteral("incomplete_details")].toObject()[QStringLiteral("reason")].toString(
                QStringLiteral("响应未完成")
            )
        );
        if (m_callbacks.onError) m_callbacks.onError(QStringLiteral("API 请求失败\n") + detail);
        return;
    }
    if (!isCancelled() && m_callbacks.onCommitUsage) m_callbacks.onCommitUsage();
    const QJsonArray output = obj[QStringLiteral("output")].toArray();
    for (const auto& value : output) {
        const auto item = value.toObject();
        const auto type = item[QStringLiteral("type")].toString();
        if (type.endsWith(QStringLiteral("_call")) && type != QStringLiteral("function_call")
            && m_callbacks.onUpdateServerTool) {
            m_callbacks.onUpdateServerTool(
                item,
                item[QStringLiteral("status")].toString() == QStringLiteral("failed") ? QStringLiteral("error")
                                                                                      : QStringLiteral("done")
            );
        }
    }
    QStringList          imgWarnings;
    QVector<MessagePart> generatedImages;
    if (m_callbacks.onPersistGeneratedImages) {
        generatedImages = m_callbacks.onPersistGeneratedImages(output, &imgWarnings);
    }
    if (m_callbacks.logWarn) {
        for (const auto& w : imgWarnings) m_callbacks.logWarn(w.toStdString());
    }
    const QString         toolCallsJson = responseOutputToolCalls(output);
    QString               content       = responseOutputText(output);
    QString               reasoning     = responseOutputReasoning(output);
    const EmbeddedContent embedded      = splitEmbeddedContent(content);
    content                             = sanitizeAnswer(embedded.answer);
    if (!embedded.reasoning.isEmpty()) {
        if (!reasoning.isEmpty()) reasoning += QLatin1Char('\n');
        reasoning += embedded.reasoning;
    }
    if (content.isEmpty() && !generatedImages.isEmpty()) content = QStringLiteral("已生成图片");
    if (!isCancelled() && !reasoning.isEmpty() && m_callbacks.onReasoningChunk) {
        m_callbacks.onReasoningChunk(reasoning);
    }
    if (!isCancelled() && !toolCallsJson.isEmpty() && toolCallsJson != QStringLiteral("[]")) {
        commitAssistantMessage(content, reasoning, toolCallsJson, generatedImages);
        if (m_callbacks.onDispatchToolCalls) m_callbacks.onDispatchToolCalls(toolCallsJson);
    } else if (!isCancelled() && (!content.isEmpty() || !reasoning.isEmpty() || hasToolStates())) {
        commitAssistantMessage(content, reasoning, QString(), generatedImages, false);
        if (m_callbacks.onCompletedRound) m_callbacks.onCompletedRound();
        if (m_callbacks.onMessageReceived) m_callbacks.onMessageReceived(content, true);
        if (!generatedImages.isEmpty() && m_callbacks.onGeneratedImages) {
            m_callbacks.onGeneratedImages(generatedImages);
        }
        if (m_callbacks.onMessagesChanged) m_callbacks.onMessagesChanged();
    } else if (!isCancelled() && m_callbacks.onError) {
        m_callbacks.onError(QStringLiteral("API 响应格式错误：Responses API 未返回文本、图片或工具调用"));
    }
}

void StreamSession::handleNonStreamChatCompletions(const QJsonObject& obj, const QByteArray& rawBody) {
    if (!obj.contains(QStringLiteral("choices")) || !obj[QStringLiteral("choices")].isArray()) {
        // 官方文档：生成中途失败时状态码仍是 200，响应体是 {"error":{...}}，没有 choices。
        const bool hasErrorBody = obj.contains(QStringLiteral("error")) || obj.contains(QStringLiteral("message"))
                               || obj.contains(QStringLiteral("detail"));
        const QString reason = hasErrorBody ? extractHttpErrorMessage(rawBody) : QString();
        if (m_callbacks.onError) {
            m_callbacks.onError(
                reason.isEmpty() ? QStringLiteral("API 响应格式错误：缺少 choices")
                                 : QStringLiteral("API 请求失败\n") + reason
            );
        }
        return;
    }

    const QJsonArray choices = obj[QStringLiteral("choices")].toArray();
    if (choices.isEmpty()) {
        if (m_callbacks.onError) m_callbacks.onError(QStringLiteral("API 响应格式错误：choices 为空"));
        return;
    }

    if (!isCancelled() && m_callbacks.onCommitUsage) m_callbacks.onCommitUsage();
    const QJsonObject     choice    = choices.first().toObject();
    const QJsonObject     message   = choice[QStringLiteral("message")].toObject();
    QString               reasoning = extractReasoningField(message);
    const EmbeddedContent embedded  = splitEmbeddedContent(message[QStringLiteral("content")].toString());
    if (!embedded.reasoning.isEmpty()) {
        if (!reasoning.isEmpty()) reasoning += QLatin1Char('\n');
        reasoning += embedded.reasoning;
    }
    if (!isCancelled() && !reasoning.isEmpty() && m_callbacks.onReasoningChunk) {
        m_callbacks.onReasoningChunk(reasoning);
    }

    if (message.contains(QStringLiteral("tool_calls")) && message[QStringLiteral("tool_calls")].isArray()) {
        const QJsonDocument tcDoc(message[QStringLiteral("tool_calls")].toArray());
        const QString       toolCallsJson = QString::fromUtf8(tcDoc.toJson(QJsonDocument::Compact));
        if (!isCancelled()) {
            commitAssistantMessage(embedded.answer, reasoning, toolCallsJson);
            if (m_callbacks.onDispatchToolCalls) m_callbacks.onDispatchToolCalls(toolCallsJson);
        }
    } else if (message.contains(QStringLiteral("content")) && message[QStringLiteral("content")].isString()) {
        const QString content = sanitizeAnswer(embedded.answer);
        if (!isCancelled()) {
            commitAssistantMessage(content, reasoning, QString(), {}, false);
            if (choice[QStringLiteral("finish_reason")].toString() == QStringLiteral("stop")
                && m_callbacks.onCompletedRound) {
                m_callbacks.onCompletedRound();
            }
            if (m_callbacks.onMessageReceived) m_callbacks.onMessageReceived(content, true);
            if (m_callbacks.onMessagesChanged) m_callbacks.onMessagesChanged();
        }
    }
}

} // namespace mod::chatbot
