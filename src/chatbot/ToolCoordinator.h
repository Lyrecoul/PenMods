// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include "chatbot/SessionData.h"
#include "chatbot/ToolCallTracker.h"
#include "chatbot/ToolRegistry.h"

#include <QElapsedTimer>
#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QVariantList>
#include <QVariantMap>
#include <QVector>

#include <functional>
#include <string>

namespace mod::chatbot {

class ToolCoordinator {
public:
    struct Callbacks {
        std::function<bool()>    isCancelled;
        std::function<QString()> currentSessionId;
        std::function<QString()> responseSessionId;
        std::function<QString()> responseMessageId;
        std::function<int()>     requestSeq;
        std::function<int()>     streamBufferLength;
        std::function<int()>     reasoningBufferLength;
        std::function<bool(const QString& sessionId, const QString& messageId, int* ansLen, int* rsnLen)>
                                 findMessageOffsets;
        std::function<bool(const QString& sessionId, const QString& messageId, const QVariantList& states)>
                                 syncMessageToolStates;
        std::function<bool(
            const QString&      sessionId,
            const QString&      messageId,
            const QString&      callsJson,
            const QVariantList& states
        )>
                                 syncMessageToolCallsAndStates;
        std::function<void(const QVector<ToolCallEntry>& entries, bool emitBatchFlushed, bool makeFollowUpRequest)>
                                 commitToolResults;
        std::function<void()>    saveSessions;
        std::function<void(const QVariantMap& state)>                                                 onToolStateChanged;
        std::function<void()>                                                                         onToolStatesChanged;
        std::function<void(const QString& toolCallsJson)>                                             onToolCallReceived;
        std::function<void(const QString& err)>                                                       onError;
        std::function<void(const QString& id, const QString& query)>                                  onExecuteWebSearch;
        std::function<void(const QString& id, const QString& command)>                                onShellAddPending;
        std::function<void(
            const QString& id,
            const QString& command,
            const QString& sessionId,
            const QString& batchId,
            int            seq
        )>
                                                                                                      onShellAutoEnqueue;
        std::function<void(const QString& id, bool ok, const QString& summary, const QString& rawArgs)>
                                                                                                      onShellCommandFinished;
        std::function<void(const std::string&)>                                                       logInfo;
        std::function<void(const std::string&)>                                                       logWarn;
    };

    void setCallbacks(Callbacks callbacks) { m_callbacks = std::move(callbacks); }

    void beginRequest();
    void clearStates() {
        m_tracker.clearStates();
        m_prepareThrottle.clear();
    }
    void clearAll() {
        m_tracker.clearAll();
        m_prepareThrottle.clear();
    }
    void setFlushScheduled(bool scheduled) { m_tracker.setFlushScheduled(scheduled); }

    bool                hasStates() const { return m_tracker.hasStates(); }
    bool                hasBatch() const { return m_tracker.hasBatch(); }
    bool                hasActiveNonServerTool() const { return m_tracker.hasActiveNonServerTool(); }
    const QVariantList& states() const { return m_tracker.states(); }

    QVariantList collectToolStates(const QVector<MessageData>& messages, bool hasForegroundReplies) const;

    void publishTool(QVariantMap state);
    void prepareTool(int index, const QJsonObject& call, bool force = false);
    void updateTool(
        const QString& callId,
        const QString& status,
        const QString& text,
        const QString& result = QString()
    );
    void finishOutstanding(const QString& status, const QString& reason);
    void finishIncompleteStreamTools();
    void updateServerTool(const QJsonObject& item, const QString& status);

    void dispatchToolCalls(
        QObject*                       context,
        const QString&                 toolCallsJson,
        const ToolCallDispatchContext& dispatchCtx,
        const QString&                 shellModeName
    );
    void submitResultBatched(QObject* context, const QString& toolCallId, const QString& result);
    void tryFlushBatch();
    void resolvePending(const QString& reason);

private:
    bool    isCancelled() const;
    QString currentSessionId() const;
    QString responseSessionId() const;
    QString responseMessageId() const;
    int     requestSeq() const;
    int     streamBufferLength() const;
    int     reasoningBufferLength() const;
    bool    syncStatesToMessage() const;

    struct PrepareThrottleEntry {
        QString       callId;
        QString       name;
        int           argLen = 0;
        QElapsedTimer timer;
    };

    ToolCallTracker                  m_tracker;
    QHash<int, PrepareThrottleEntry> m_prepareThrottle;
    Callbacks                        m_callbacks;
};

} // namespace mod::chatbot
