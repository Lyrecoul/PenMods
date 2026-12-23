// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "chatbot/StreamParser.h"

#include <QJsonDocument>
#include <QJsonParseError>
#include <QStringList>

#include "chatbot/StreamText.h"

namespace mod::chatbot {

namespace {

QJsonObject makeEmptyToolCall(const QString& id = QString()) {
    return QJsonObject{
        {"id",       id},
        {"type",     "function"},
        {"function", QJsonObject{{"name", ""}, {"arguments", ""}}}
    };
}

} // namespace

// HTTP 错误体里可展示的信息：DeepSeek 与 OpenAI 兼容格式都是 {"error":{"message":...}}，
// 也兼容 {"error":"..."}、{"message":"..."}、{"detail":"..."}；都取不到才退回原文。
// 单行化并截断到 200 字：绝不把整段响应体直接弹给用户。
QString extractHttpErrorMessage(const QByteArray& body) {
    if (body.isEmpty()) return QString();
    QString             message;
    const QJsonDocument doc = QJsonDocument::fromJson(body);
    if (doc.isObject()) {
        const QJsonObject object = doc.object();
        const QJsonValue  error  = object.value("error");
        if (error.isObject()) message = error.toObject().value("message").toString();
        else if (error.isString()) message = error.toString();
        if (message.isEmpty()) message = object.value("message").toString();
        if (message.isEmpty()) message = object.value("detail").toString();
    }
    if (message.isEmpty()) message = QString::fromUtf8(body);
    message = message.simplified();
    if (message.isEmpty()) return QString();
    if (message.size() > 200) message = message.left(200) + QStringLiteral("…");
    return message;
}

// 会话标题在响应里的位置（官方指南的表格）：
//   ChatCompletions 非流式 choices[0].message.title；流式最后一个 chunk 的 choices[0].delta.title
//   Responses       非流式顶层 title；流式结束事件（response.completed）里的 response.title
//   Messages        非流式顶层 title；流式 message_delta 的 delta.title
QString extractSessionTitle(const QJsonObject& object) {
    const auto nonEmpty = [](const QJsonValue& value) {
        return value.isString() ? value.toString().trimmed() : QString();
    };
    const QJsonArray choices = object.value("choices").toArray();
    if (!choices.isEmpty()) {
        const QJsonObject choice    = choices.first().toObject();
        const QString     fromDelta = nonEmpty(choice.value("delta").toObject().value("title"));
        if (!fromDelta.isEmpty()) return fromDelta;
        const QString fromMessage = nonEmpty(choice.value("message").toObject().value("title"));
        if (!fromMessage.isEmpty()) return fromMessage;
    }
    const QString direct = nonEmpty(object.value("title"));
    if (!direct.isEmpty()) return direct;
    const QString fromEventDelta = nonEmpty(object.value("delta").toObject().value("title"));
    if (!fromEventDelta.isEmpty()) return fromEventDelta;
    return nonEmpty(object.value("response").toObject().value("title"));
}

QString responseOutputText(const QJsonArray& output) {
    QString text;
    for (const QJsonValue& itemValue : output) {
        const QJsonObject item = itemValue.toObject();
        if (item["type"].toString() != "message") continue;
        for (const QJsonValue& contentValue : item["content"].toArray()) {
            const QJsonObject content = contentValue.toObject();
            if (content["type"].toString() == "output_text") text += content["text"].toString();
        }
    }
    return text;
}

QString responseOutputReasoning(const QJsonArray& output) {
    QString reasoning;
    for (const QJsonValue& itemValue : output) {
        const QJsonObject item = itemValue.toObject();
        if (item["type"].toString() != "reasoning") continue;

        // summary[] 为摘要，content[] 为原始思维链
        QString summary;
        for (const QJsonValue& summaryValue : item["summary"].toArray()) {
            const QJsonObject summaryObject = summaryValue.toObject();
            if (summaryObject["type"].toString() == "summary_text") summary += summaryObject["text"].toString();
        }

        QString content;
        for (const QJsonValue& contentValue : item["content"].toArray()) {
            const QJsonObject contentObject = contentValue.toObject();
            const QString     contentType   = contentObject["type"].toString();
            if (contentType == "reasoning_text" || contentType == "text" || contentType == "summary_text")
                content += contentObject["text"].toString();
        }

        // 两者都有时优先原始思维链
        reasoning += content.isEmpty() ? summary : content;
    }
    return reasoning;
}

QString responseOutputToolCalls(const QJsonArray& output) {
    QJsonArray toolCalls;
    for (const QJsonValue& itemValue : output) {
        const QJsonObject item = itemValue.toObject();
        if (item["type"].toString() != "function_call") continue;
        toolCalls.append(
            QJsonObject{
                {"id",       item["call_id"].toString()},
                {"type",     "function"},
                {"function",
                 QJsonObject{{"name", item["name"].toString()}, {"arguments", item["arguments"].toString()}}}
            }
        );
    }
    return QString::fromUtf8(QJsonDocument(toolCalls).toJson(QJsonDocument::Compact));
}

StreamParser::StreamParser(StreamProtocol protocol, bool parseNativeTitle)
    : m_protocol(protocol), m_parseNativeTitle(parseNativeTitle) {}

void StreamParser::reset(StreamProtocol protocol, bool parseNativeTitle) {
    m_protocol         = protocol;
    m_parseNativeTitle = parseNativeTitle;
    m_buffer.clear();
    m_toolCalls.clear();
    m_responseToolItemIndexes.clear();
}

QVector<StreamEvent> StreamParser::feed(const QByteArray& chunk) {
    QVector<StreamEvent> events;
    if (chunk.isEmpty()) return events;

    m_buffer += QString::fromUtf8(chunk);
    const bool        hasTrailingNewline = m_buffer.endsWith('\n');
    const QStringList lines              = m_buffer.split("\n", Qt::KeepEmptyParts);
    m_buffer.clear();

    for (int lineIndex = 0; lineIndex < lines.size(); ++lineIndex) {
        const QString& line          = lines.at(lineIndex);
        const QString  trimmedLine   = line.trimmed();
        const bool     isPartialLine = !hasTrailingNewline && lineIndex == lines.size() - 1;
        if (isPartialLine) {
            if (!trimmedLine.startsWith("data: ")) {
                m_buffer = line;
                break;
            }
            const QString candidate = trimmedLine.mid(6);
            if (candidate.trimmed() != "[DONE]") {
                QJsonParseError partialError;
                QJsonDocument::fromJson(candidate.toUtf8(), &partialError);
                if (partialError.error != QJsonParseError::NoError) {
                    m_buffer = line;
                    break;
                }
            }
        }
        if (!trimmedLine.startsWith("data: ")) continue;

        parseLine(trimmedLine.mid(6), events);
    }

    return events;
}

void StreamParser::parseLine(const QString& jsonData, QVector<StreamEvent>& out) {
    if (jsonData.trimmed() == "[DONE]") {
        StreamEvent ev;
        ev.type = StreamEventType::Done;
        out.append(ev);
        return;
    }

    const QJsonDocument doc = QJsonDocument::fromJson(jsonData.toUtf8());
    if (!doc.isObject()) return;

    const QJsonObject obj = doc.object();
    if (obj["usage"].isObject()) {
        StreamEvent ev;
        ev.type    = StreamEventType::Usage;
        ev.payload = obj["usage"].toObject();
        out.append(ev);
    }
    if (m_parseNativeTitle) {
        const QString nativeTitle = extractSessionTitle(obj);
        if (!nativeTitle.isEmpty()) {
            StreamEvent ev;
            ev.type = StreamEventType::NativeTitle;
            ev.text = nativeTitle;
            out.append(ev);
        }
    }

    if (m_protocol == StreamProtocol::Responses) {
        parseResponsesEvent(obj, out);
    } else {
        parseChatCompletionsEvent(obj, out);
    }
}

void StreamParser::parseResponsesEvent(const QJsonObject& obj, QVector<StreamEvent>& out) {
    const QString eventType = obj["type"].toString();
    if (eventType == "response.output_text.delta") {
        StreamEvent ev;
        ev.type = StreamEventType::ContentDelta;
        ev.text = obj["delta"].toString();
        out.append(ev);
    } else if (
        eventType == "response.reasoning_summary_text.delta"
        || eventType == "response.reasoning_text.delta"
    ) {
        const QString content = obj["delta"].toString();
        if (!content.isEmpty()) {
            StreamEvent ev;
            ev.type = StreamEventType::ReasoningDelta;
            ev.text = content;
            out.append(ev);
        }
    } else if (
        eventType == "response.reasoning_summary_text.done"
        || eventType == "response.reasoning_text.done"
    ) {
        const QString content = obj["text"].toString();
        if (!content.isEmpty()) {
            StreamEvent ev;
            ev.type = StreamEventType::ReasoningFallback;
            ev.text = content;
            out.append(ev);
        }
    } else if (eventType == "response.function_call_arguments.delta") {
        // value() must be read-only: inserting a missing call_id
        // with operator[] can invalidate the item_id QJsonValueRef.
        const QString callId  = obj.value("item_id").toString(obj.value("call_id").toString());
        const QString content = obj["delta"].toString();
        if (!callId.isEmpty()) {
            int index = m_responseToolItemIndexes.value(callId, m_toolCalls.size());
            for (auto it = m_toolCalls.constBegin(); it != m_toolCalls.constEnd(); ++it) {
                if (it.value().value("id").toString() == callId) index = it.key();
            }
            if (!m_toolCalls.contains(index)) {
                m_toolCalls[index] = makeEmptyToolCall(callId);
            }
            QJsonObject call = m_toolCalls[index];
            QJsonObject fn   = call["function"].toObject();
            fn["arguments"]  = fn["arguments"].toString() + content;
            call["function"] = fn;
            m_toolCalls[index] = call;

            StreamEvent ev;
            ev.type      = StreamEventType::ToolCallUpdate;
            ev.toolIndex = index;
            ev.payload   = call;
            out.append(ev);
        }
    } else if (eventType == "response.output_item.added") {
        const QJsonObject item     = obj["item"].toObject();
        const QString     itemType = item["type"].toString();
        if (itemType == "function_call") {
            const int index = m_responseToolItemIndexes.value(item["id"].toString(), m_toolCalls.size());
            m_responseToolItemIndexes[item["id"].toString()] = index;
            const QJsonObject call{
                {"id",       item["call_id"].toString()},
                {"type",     "function"},
                {"function",
                 QJsonObject{{"name", item["name"].toString()}, {"arguments", item["arguments"].toString()}}}
            };
            m_toolCalls[index] = call;

            StreamEvent ev;
            ev.type      = StreamEventType::ToolCallUpdate;
            ev.toolIndex = index;
            ev.payload   = call;
            out.append(ev);
        } else if (itemType.endsWith("_call")) {
            StreamEvent ev;
            ev.type         = StreamEventType::ServerToolState;
            ev.payload      = item;
            ev.text         = QStringLiteral("running");
            ev.hasProgress  = true;
            ev.progressText = QString("正在执行：%1").arg(itemType);
            ev.flag         = false;
            out.append(ev);
        }
    } else if (eventType == "response.output_item.done") {
        const QJsonObject item     = obj["item"].toObject();
        const QString     itemType = item["type"].toString();
        if (itemType == "function_call") {
            const int index = m_responseToolItemIndexes.value(item["id"].toString(), -1);
            if (index >= 0) {
                QJsonObject call = m_toolCalls[index];
                call["id"]       = item["call_id"].toString();
                QJsonObject fn   = call["function"].toObject();
                fn["name"]       = item["name"].toString();
                fn["arguments"]  = item["arguments"].toString();
                call["function"] = fn;
                m_toolCalls[index] = call;

                StreamEvent ev;
                ev.type      = StreamEventType::ToolCallUpdate;
                ev.toolIndex = index;
                ev.payload   = call;
                out.append(ev);
            }
        }
        if (itemType.endsWith("_call") && itemType != "function_call") {
            StreamEvent ev;
            ev.type         = StreamEventType::ServerToolState;
            ev.payload      = item;
            ev.text         = item["status"].toString() == "failed" ? QStringLiteral("error") : QStringLiteral("done");
            ev.hasProgress  = true;
            ev.progressText = QString("已完成：%1").arg(itemType);
            ev.flag         = true;
            out.append(ev);
        }
    } else if (eventType.startsWith("response.") && eventType.contains("_call.")) {
        const QString toolName = eventType.section('.', 1, 1);
        QJsonObject   item{{"id", obj["item_id"]}, {"type", toolName}};
        StreamEvent   ev;
        ev.type    = StreamEventType::ServerToolState;
        ev.payload = item;
        if (eventType.endsWith(".in_progress")) {
            ev.text         = QStringLiteral("running");
            ev.hasProgress  = true;
            ev.progressText = QString("工具处理中：%1").arg(toolName);
            ev.flag         = false;
            out.append(ev);
        } else if (eventType.endsWith(".completed") || eventType.endsWith(".done")) {
            ev.text         = QStringLiteral("done");
            ev.hasProgress  = true;
            ev.progressText = QString("已完成：%1").arg(toolName);
            ev.flag         = true;
            out.append(ev);
        } else if (eventType.endsWith(".failed")) {
            ev.text        = QStringLiteral("error");
            ev.hasProgress = false;
            ev.flag        = true;
            out.append(ev);
        }
    } else if (eventType == "response.failed" || eventType == "response.incomplete" || eventType == "error") {
        const auto response = obj.value("response").toObject();
        const auto error    = response.value("error").toObject();
        const auto reason   = error.value("message").toString(obj.value("message").toString("响应未完成"));
        StreamEvent ev;
        ev.type = StreamEventType::Error;
        ev.text = reason;
        out.append(ev);
    } else if (eventType == "response.completed") {
        const QJsonObject response = obj["response"].toObject();
        if (!obj["usage"].isObject() && response["usage"].isObject()) {
            StreamEvent usageEv;
            usageEv.type    = StreamEventType::Usage;
            usageEv.payload = response["usage"].toObject();
            out.append(usageEv);
        }
        if (response["status"].toString() != "completed") {
            const QString detail = response["error"].toObject()["message"].toString(
                response["incomplete_details"].toObject()["reason"].toString("响应未完成")
            );
            StreamEvent ev;
            ev.type = StreamEventType::Error;
            ev.text = detail;
            ev.flag = true; // came from response.completed with non-completed status
            out.append(ev);
            return;
        }
        StreamEvent ev;
        ev.type   = StreamEventType::ResponseCompleted;
        ev.output = response["output"].toArray();
        out.append(ev);
    }
}

void StreamParser::parseChatCompletionsEvent(const QJsonObject& obj, QVector<StreamEvent>& out) {
    // DeepSeek/OpenAI 兼容端点在中途失败时会推一个 HTTP 200 + {"error":{...}} 的 chunk，
    // 之后没有 [DONE]、choices 为空；不在这里处理就会静默变成“响应格式错误”。
    if (obj.contains("error") && !obj["error"].isNull()) {
        QString reason = extractHttpErrorMessage(QJsonDocument(obj).toJson(QJsonDocument::Compact));
        if (reason.isEmpty()) reason = QStringLiteral("响应未完成");
        StreamEvent ev;
        ev.type = StreamEventType::Error;
        ev.text = reason;
        out.append(ev);
        return;
    }

    if (!obj.contains("choices") || !obj["choices"].isArray()) return;

    const QJsonArray choices = obj["choices"].toArray();
    if (choices.isEmpty()) return;
    const QJsonObject choice = choices[0].toObject();
    if (choice["finish_reason"].isString()) {
        StreamEvent ev;
        ev.type = StreamEventType::FinishReason;
        ev.flag = (choice["finish_reason"].toString() == "stop");
        out.append(ev);
    }
    if (!choice.contains("delta")) return;

    const QJsonObject delta = choice["delta"].toObject();

    const QString reasoning = extractReasoningField(delta);
    if (!reasoning.isEmpty()) {
        StreamEvent ev;
        ev.type = StreamEventType::ReasoningDelta;
        ev.text = reasoning;
        out.append(ev);
    }

    if (delta.contains("content") && delta["content"].isString()) {
        StreamEvent ev;
        ev.type = StreamEventType::ContentDelta;
        ev.text = delta["content"].toString();
        out.append(ev);
    }

    if (delta.contains("tool_calls") && delta["tool_calls"].isArray()) {
        for (const auto& tcVal : delta["tool_calls"].toArray()) {
            const QJsonObject tc    = tcVal.toObject();
            const int         index = tc["index"].toInt(0);
            if (!m_toolCalls.contains(index)) {
                m_toolCalls[index] = makeEmptyToolCall();
            }
            QJsonObject call = m_toolCalls[index];
            if (tc.contains("id") && !tc["id"].toString().isEmpty()) {
                call["id"] = tc["id"].toString();
            }
            if (tc.contains("function") && tc["function"].isObject()) {
                const QJsonObject fn     = tc["function"].toObject();
                QJsonObject       callFn = call["function"].toObject();
                if (fn.contains("name") && !fn["name"].toString().isEmpty()) {
                    callFn["name"] = callFn["name"].toString() + fn["name"].toString();
                }
                if (fn.contains("arguments")) {
                    callFn["arguments"] = callFn["arguments"].toString() + fn["arguments"].toString();
                }
                call["function"] = callFn;
            }
            m_toolCalls[index] = call;

            StreamEvent ev;
            ev.type      = StreamEventType::ToolCallUpdate;
            ev.toolIndex = index;
            ev.payload   = call;
            out.append(ev);
        }
    }
}

} // namespace mod::chatbot
