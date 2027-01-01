// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include "chatbot/SessionData.h"
#include "chatbot/SessionStore.h"

#include <QMap>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVector>

namespace mod::chatbot {

// Pure projection / serialization helpers (host-testable without filesystem or Logger).
QVariantList sessionMessagesToVariantList(const QVector<MessageData>& messages);
QVariantList sessionSummaryMessagesToVariantList(const QVector<MessageData>& messages);
QString      formatSessionMessagesMarkdown(const QVector<MessageData>& messages, const QString& timestampText);
QString      serializeSessionsListJson(const QMap<QString, SessionData>& sessions, const QString& activeSessionId);

struct SessionLoadReport {
    struct LargeSessionInfo {
        QString id;
        int     totalMessages        = 0;
        int     conversationMessages = 0;
    };

    bool                      ok               = false;
    bool                      splitStore       = false;
    bool                      historySanitized = false;
    QString                   error;
    QStringList               warnings;
    int                       sessionCount     = 0;
    int                       totalHistory     = 0;
    int                       retainedCount    = 0;
    QVector<LargeSessionInfo> largeSessions;
};

struct CreateSessionResult {
    QString id;
    QString title;
    bool    reusedEmpty = false;
};

struct SwitchSessionResult {
    bool ok      = false;
    bool changed = false;
};

struct DeleteSessionResult {
    bool    ok         = false;
    bool    wasCurrent = false;
    QString newCurrentId;
};

class SessionManager {
public:
    SessionLoadReport load(const QString& path);
    QString           ensureCurrentSession();

    bool                        contains(const QString& sessionId) const { return m_sessions.contains(sessionId); }
    const QString&              currentSessionId() const { return m_currentSessionId; }
    SessionData*                currentSession();
    const SessionData*          currentSession() const;
    SessionData*                findSession(const QString& sessionId);
    const SessionData*          findSession(const QString& sessionId) const;
    QVector<MessageData>&       currentMessages();
    const QVector<MessageData>& currentMessages() const;
    const QMap<QString, SessionData>& sessions() const { return m_sessions; }

    // Persistence tracking
    bool markDirtyAndTrackTimestamps();
    void markDirtyOnly() {
        m_dirty = true;
        ++m_messagesRevision;
    }
    bool isDirty() const { return m_dirty; }
    bool isSaveRunning() const { return m_saveRunning; }
    bool beginAsyncSave(QMap<QString, SessionData>* outSnapshot, QString* outActiveId);
    bool writeSnapshot(const QMap<QString, SessionData>& snapshot, const QString& activeId, const QString& path);
    bool endAsyncSave(bool ok);
    bool writeCurrentSync(const QString& path);

    // CRUD
    CreateSessionResult createSession(const QString& title = QString());
    SwitchSessionResult switchSession(const QString& sessionId);
    DeleteSessionResult deleteSession(const QString& sessionId);
    bool                renameSession(const QString& sessionId, const QString& newTitle);
    bool                setPreviewTitle(const QString& sessionId, const QString& newTitle);

    // Projections
    QString      sessionsJson() const;
    QVariantList currentMessagesVariant() const;
    QVariantList sessionMessagesVariant(const QString& sessionId) const;

    // History mutations & tool-state metadata lookup/sync
    bool truncateHistory(int index);
    bool deleteMessage(int index);
    int  findRegenerateUserIndex(int assistantIndex) const;
    void clearCurrentMessages();
    bool hasMessageId(const QString& sessionId, const QString& messageId) const;
    bool updateMessageToolStates(const QString& sessionId, const QString& messageId, const QVariantList& states);
    bool updateMessageToolCallsAndStates(
        const QString&      sessionId,
        const QString&      messageId,
        const QString&      toolCallsJson,
        const QVariantList& states
    );
    bool findMessageOffsets(
        const QString& sessionId,
        const QString& messageId,
        int*           answerLen,
        int*           reasoningLen
    ) const;

private:
    QMap<QString, SessionData>          m_sessions;
    QString                             m_currentSessionId;
    QMap<QString, QVector<MessageData>> m_observedMessages;
    SessionStore                        m_store;
    bool                                m_dirty                  = false;
    bool                                m_saveRunning            = false;
    mutable quint64                     m_messagesRevision       = 0;
    mutable QString                     m_cachedMessagesSession;
    mutable quint64                     m_cachedMessagesRevision = 0;
    mutable QVariantList                m_cachedMessagesVariant;
};

} // namespace mod::chatbot
