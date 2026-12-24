// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include "chatbot/ContextBudget.h"
#include "chatbot/HttpRequestRunner.h"
#include "chatbot/SessionData.h"

#include <QByteArray>
#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QUrl>
#include <QVector>

#include <functional>
#include <memory>
#include <string>

namespace mod::chatbot {

class ContextCompactor {
public:
    static constexpr qint64 kMaxReplyBytes = 128 * 1024;
    static constexpr int    kTimeoutMs     = 45000;

    struct CompactionInput {
        QJsonObject          requestBody;
        QVector<MessageData> conversation;
        ContextSummary       existingSummary;
        bool                 hasSession       = false;
        QString              sessionId;
        QString              endpoint;
        QString              apiKey;
        QString              model;
        int                  seq              = 0;
        int                  maxContextSize   = 0;
        bool                 usesResponsesApi = false;
        bool                 isStreaming      = true;
        bool                 restrictRedirect = false;
        bool                 nativeTitle      = false;
    };

    struct CurrentState {
        bool                        cancelled        = false;
        int                         seq              = 0;
        QString                     sessionId;
        const QVector<MessageData>* conversation     = nullptr;
        QString                     endpoint;
        QString                     apiKey;
        QString                     model;
        int                         maxContextSize   = 0;
        bool                        usesResponsesApi = false;
        bool                        isStreaming      = true;
    };

    struct Callbacks {
        std::function<CurrentState(const QString& sessionId)>                     currentState;
        std::function<void(const QString& sessionId, const ContextSummary&)>      onSummaryCommitted;
        std::function<void(const QJsonObject& body, int seq, bool restrictRedirect, bool nativeTitle, bool prefixRewritten)>
                                                                                  onReady;
        std::function<void(const QString& toast)>                                 onToast;
        std::function<void(const QString& error)>                                 onError;
        std::function<void(const std::string&)>                                   logInfo;
    };

    using Poster = std::function<void(
        QObject*                                 context,
        const QUrl&                              url,
        const QByteArray&                        body,
        const HttpRequestOptions&                opts,
        std::function<void(const HttpResponse&)> onFinished
    )>;

    explicit ContextCompactor(HttpRequestRunner* runner = nullptr);

    void setRunner(HttpRequestRunner* runner) { m_runner = runner; }
    void setCallbacks(Callbacks callbacks) { m_callbacks = std::move(callbacks); }
    void setPoster(Poster poster) { m_poster = std::move(poster); }

    void prepareAndDispatch(QObject* context, CompactionInput input);

private:
    struct ContextRequest {
        QJsonObject          body;
        ContextCompaction    plan;
        QVector<MessageData> conversation;
        QString              sessionId;
        QString              endpoint;
        QString              key;
        QString              model;
        int                  seq              = 0;
        int                  maxTokens        = 0;
        bool                 responses        = false;
        bool                 streaming        = true;
        bool                 restrictRedirect = false;
        bool                 nativeTitle      = false;
        bool                 summaryStarted   = false;
        bool                 replayFits       = false;
    };

    void requestSummary(QObject* context, const std::shared_ptr<ContextRequest>& req);
    void handleFailure(const ContextRequest& req);
    void emitInfo(const std::string& msg) const;

    HttpRequestRunner* m_runner = nullptr;
    Callbacks          m_callbacks;
    Poster             m_poster;
};

} // namespace mod::chatbot
