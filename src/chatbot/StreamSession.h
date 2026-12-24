// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include "chatbot/SessionData.h"
#include "chatbot/StreamParser.h"

#include <QByteArray>
#include <QJsonArray>
#include <QJsonObject>
#include <QMap>
#include <QNetworkReply>
#include <QString>
#include <QStringList>
#include <QVector>

#include <functional>
#include <string>

namespace mod::chatbot {

class StreamSession {
public:
    struct ReplyOutcome {
        QNetworkReply::NetworkError error                = QNetworkReply::NoError;
        int                         httpStatus           = 0;
        QString                     errorString;
        QByteArray                  body;
        bool                        isStream             = false;
        bool                        usesResponsesApi     = false;
        bool                        nativeTitleRequested = false;
    };

    struct Callbacks {
        std::function<bool()>                                           isCancelled;
        std::function<QString(const QString&)>                          sanitizeAnswerText;
        std::function<void()>                                           onFirstToken;
        std::function<void(const QString&)>                             onStreamChunk;
        std::function<void(const QString&)>                             onReasoningChunk;
        std::function<void(const QJsonObject&)>                         onStageUsage;
        std::function<void()>                                           onCommitUsage;
        std::function<void(const QString&)>                             onNativeTitle;
        std::function<void(int index, const QJsonObject& call)>         onPrepareTool;
        std::function<void(const QJsonObject& item, const QString& st)> onUpdateServerTool;
        std::function<void(const QString& text, bool isComplete)>       onToolCallProgress;
        std::function<QVector<MessagePart>(const QJsonArray& output, QStringList* warnings)>
                                                                        onPersistGeneratedImages;
        std::function<void(const QVector<MessagePart>&)>                onGeneratedImages;
        std::function<void(
            const QString&              content,
            const QString&              reasoning,
            const QString&              toolCallsJson,
            const QVector<MessagePart>& parts,
            bool                        emitChanged
        )>
                                                                        onCommitAssistantMessage;
        std::function<void()>                                           onPersistPartialResponse;
        std::function<void(const QString& toolCallsJson)>               onDispatchToolCalls;
        std::function<void()>                                           onCompletedRound;
        std::function<void(const QString& content, bool isComplete)>    onMessageReceived;
        std::function<void()>                                           onMessagesChanged;
        std::function<void()>                                           onFinishIncompleteTools;
        std::function<bool()>                                           hasToolStates;
        std::function<void(const QString&)>                             onError;
        std::function<void()>                                           onStreamEnd;
        std::function<void(const std::string&)>                         logInfo;
        std::function<void(const std::string&)>                         logWarn;
    };

    void setCallbacks(Callbacks callbacks) { m_callbacks = std::move(callbacks); }

    void beginRequest(bool usesResponsesApi);
    void beginStream(bool usesResponsesApi, bool parseNativeTitle);
    void reset(bool usesResponsesApi, bool parseNativeTitle = false);
    void clearStreamEndEmitted() { m_streamEndEmitted = false; }

    void feedChunk(const QByteArray& data);
    void handleStreamEvent(const StreamEvent& ev);
    void finishStream(bool success);
    void handleFinished(const ReplyOutcome& outcome);

    void emitContentChunk(const QString& content);
    void flushEmbeddedContent();
    void reclassifyFinalAnswer();

    const QString& streamBuffer() const { return m_currentStreamBuffer; }
    const QString& reasoningBuffer() const { return m_currentReasoningBuffer; }
    bool           streamEndEmitted() const { return m_streamEndEmitted; }
    bool           streamProtocolCompleted() const { return m_streamProtocolCompleted; }
    bool           hasBufferedContent() const {
        return !m_currentStreamBuffer.isEmpty() || !m_currentReasoningBuffer.isEmpty();
    }

    void           setLastSanitizeRepairs(int repairs) { m_lastSanitizeRepairs = repairs; }
    int            lastSanitizeRepairs() const { return m_lastSanitizeRepairs; }
    void           setLastRequestFacts(QString facts) { m_lastRequestFacts = std::move(facts); }
    const QString& lastRequestFacts() const { return m_lastRequestFacts; }

private:
    bool    isCancelled() const;
    bool    hasToolStates() const;
    QString sanitizeAnswer(const QString& text) const;
    QString serializeBufferedToolCalls() const;
    void    appendAnswerChunk(const QString& text);
    void    appendReasoningChunk(const QString& text);
    void    commitAssistantMessage(
           const QString&              content,
           const QString&              reasoning,
           const QString&              toolCallsJson = QString(),
           const QVector<MessagePart>& parts         = {},
           bool                        emitChanged   = true
       ) const;
    void handleNonStreamResponses(const QJsonObject& obj);
    void handleNonStreamChatCompletions(const QJsonObject& obj, const QByteArray& rawBody);

    Callbacks                 m_callbacks;
    StreamParser              m_streamParser;
    QString                   m_currentStreamBuffer;
    QString                   m_currentReasoningBuffer;
    QString                   m_embeddedContentBuffer;
    bool                      m_embeddedReasoningActive = false;
    bool                      m_streamEndEmitted        = false;
    bool                      m_streamProtocolCompleted = false;
    QMap<int, QJsonObject>    m_toolCallsBuffer;
    bool                      m_serverToolCallActive    = false;
    QString                   m_serverToolCallName;
    int                       m_lastSanitizeRepairs     = 0;
    QString                   m_lastRequestFacts;
};

} // namespace mod::chatbot
