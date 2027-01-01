// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include <QByteArray>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QMap>
#include <QString>
#include <QVector>

namespace mod::chatbot {

enum class StreamProtocol {
    ChatCompletions,
    Responses,
};

enum class StreamEventType {
    ContentDelta,
    ReasoningDelta,
    ReasoningFallback, // responses *.reasoning_*.done: apply only when reasoning buffer is empty
    ToolCallUpdate,    // toolIndex + payload {id, type, function:{name, arguments}}
    ServerToolState,   // payload = item, text = status ("running"|"done"|"error"), progressText, flag = finished
    Usage,             // payload = usage object
    NativeTitle,       // text = extracted session title
    FinishReason,      // flag = (finish_reason == "stop")
    Done,              // SSE data: [DONE]
    ResponseCompleted, // Responses API response.completed (status == "completed"), output = response.output
    Error,             // text = human-readable error reason
};

struct StreamEvent {
    StreamEventType type        = StreamEventType::ContentDelta;
    QString         text;
    QString         progressText;
    int             toolIndex   = -1;
    QJsonObject     payload;
    QJsonArray      output;
    bool            flag        = false;
    bool            hasProgress = false;
};

// Pure HTTP / JSON helpers shared by streaming and non-streaming response paths.
QString extractHttpErrorMessage(const QByteArray& body);
QString extractSessionTitle(const QJsonObject& object);
QString responseOutputText(const QJsonArray& output);
QString responseOutputReasoning(const QJsonArray& output);
QString responseOutputToolCalls(const QJsonArray& output);

// Pure SSE + chunk protocol parser for Chat Completions and Responses APIs.
// Holds only line-buffering and per-stream tool-call assembly state; has no
// QNetworkReply, session, or UI dependencies.
class StreamParser {
public:
    explicit StreamParser(StreamProtocol protocol = StreamProtocol::ChatCompletions, bool parseNativeTitle = false);

    void reset(StreamProtocol protocol, bool parseNativeTitle = false);
    void setParseNativeTitle(bool enabled) { m_parseNativeTitle = enabled; }

    QVector<StreamEvent> feed(const QByteArray& chunk);
    QString              pendingBuffer() const { return QString::fromUtf8(m_buffer); }

private:
    struct PendingToolCall {
        QString id;
        QString name;
        QString arguments;

        QJsonObject toJson() const {
            return QJsonObject{
                {"id",       id},
                {"type",     "function"},
                {"function", QJsonObject{{"name", name}, {"arguments", arguments}}}
            };
        }
    };

    void parseObject(const QJsonObject& obj, QVector<StreamEvent>& out);
    void parseResponsesEvent(const QJsonObject& obj, QVector<StreamEvent>& out);
    void parseChatCompletionsEvent(const QJsonObject& obj, QVector<StreamEvent>& out);

    StreamProtocol             m_protocol         = StreamProtocol::ChatCompletions;
    bool                       m_parseNativeTitle = false;
    QByteArray                 m_buffer;
    QMap<int, PendingToolCall> m_toolCalls;
    QHash<QString, int>        m_responseToolItemIndexes;
};

} // namespace mod::chatbot
