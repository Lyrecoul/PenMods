// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "chatbot/SessionManager.h"

#include "chatbot/RequestBuilder.h"
#include "chatbot/SessionCodec.h"

#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QUrl>
#include <QUuid>

namespace mod::chatbot {

QVariantList sessionMessagesToVariantList(const QVector<MessageData>& messages) {
    QVariantList messageList;
    for (const auto& msg : messages) {
        QVariantMap m;
        m[QStringLiteral("messageId")]     = msg.messageId;
        m[QStringLiteral("toolStates")]    = msg.toolStates;
        m[QStringLiteral("role")]          = msg.role;
        m[QStringLiteral("content")]       = msg.content;
        m[QStringLiteral("toolCallsJson")] = msg.toolCallsJson;
        m[QStringLiteral("toolCallId")]    = msg.toolCallId;
        m[QStringLiteral("reasoning")]     = msg.reasoning;
        if (msg.isMultimodal()) {
            QVariantList partsList;
            for (const auto& part : msg.parts) {
                QVariantMap pm;
                pm[QStringLiteral("type")]      = part.type;
                pm[QStringLiteral("text")]      = part.text;
                pm[QStringLiteral("url")]       = part.url;
                pm[QStringLiteral("format")]    = part.format;
                pm[QStringLiteral("localPath")] = part.localPath;
                pm[QStringLiteral("source")] =
                    part.localPath.isEmpty() ? part.url : QUrl::fromLocalFile(part.localPath).toString();
                pm[QStringLiteral("name")]     = part.name;
                pm[QStringLiteral("mimeType")] = part.mimeType;
                pm[QStringLiteral("language")] = part.language;
                pm[QStringLiteral("size")]     = part.size;
                partsList.append(pm);
            }
            m[QStringLiteral("parts")] = partsList;
        }
        messageList.append(m);
    }
    return messageList;
}

QVariantList sessionSummaryMessagesToVariantList(const QVector<MessageData>& messages) {
    QVariantList messageList;
    for (const auto& msg : messages) {
        QVariantMap m;
        m[QStringLiteral("role")]    = msg.role;
        m[QStringLiteral("content")] = msg.content;
        messageList.append(m);
    }
    return messageList;
}

QString formatSessionMessagesMarkdown(const QVector<MessageData>& messages, const QString& timestampText) {
    QString out;
    out += QStringLiteral("# AI 聊天记录\n");
    out += QStringLiteral("保存时间: %1\n\n").arg(timestampText);
    for (const auto& msg : messages) {
        if (msg.role == QLatin1String("user")) {
            out += QStringLiteral("我：\n%1\n\n")
                       .arg(msg.isMultimodal() ? QStringLiteral("[多模态消息]") : msg.content);
        } else if (msg.role == QLatin1String("assistant")) {
            out += QStringLiteral("AI：\n%1\n\n").arg(msg.content);
        }
    }
    return out;
}

QString serializeSessionsListJson(const QMap<QString, SessionData>& sessions, const QString& activeSessionId) {
    QJsonObject result;
    result[QStringLiteral("activeSessionId")] = activeSessionId;
    QJsonArray sessionsArr;
    for (auto it = sessions.constBegin(); it != sessions.constEnd(); ++it) {
        const SessionData& session = it.value();
        if (session.messages.isEmpty()) continue;
        QJsonObject sessionObj;
        sessionObj[QStringLiteral("id")]                 = session.id;
        sessionObj[QStringLiteral("title")]              = session.title;
        sessionObj[QStringLiteral("createdAt")]          = session.createdAt;
        sessionObj[QStringLiteral("lastConversationAt")] = session.lastConversationAt;
        sessionObj[QStringLiteral("updatedAt")]          = session.updatedAt;
        sessionObj[QStringLiteral("messageCount")]       = conversationMessageCount(session.messages);
        sessionsArr.append(sessionObj);
    }
    result[QStringLiteral("sessions")] = sessionsArr;
    return QString::fromUtf8(QJsonDocument(result).toJson(QJsonDocument::Compact));
}

SessionLoadReport SessionManager::load(const QString& path) {
    SessionLoadReport            report;
    const SessionStoreLoadResult loaded = loadSessionStore(path);
    report.warnings                     = loaded.warnings;
    report.splitStore                   = loaded.splitStore;
    report.historySanitized             = loaded.historySanitized;
    report.error                        = loaded.error;

    if (loaded.gcBlocked) m_store.setGcBlocked();
    if (loaded.readFailed) m_store.setReadFailed();
    for (const QString& retained : loaded.retainedFiles) m_store.retain(retained);

    if (loaded.error.isEmpty()) {
        report.ok = true;
        for (auto it = loaded.sessions.constBegin(); it != loaded.sessions.constEnd(); ++it) {
            m_observedMessages[it.key()] = it.value().messages;
            m_sessions.insert(it.key(), it.value());
        }
        for (auto it = loaded.sessionFiles.constBegin(); it != loaded.sessionFiles.constEnd(); ++it) {
            m_store.recordFile(it.key(), it.value());
        }
        if (loaded.splitStore) {
            m_store.seedPersisted(m_sessions);
        }
        if (!loaded.activeSessionId.isEmpty()) m_currentSessionId = loaded.activeSessionId;

        report.sessionCount  = m_sessions.size();
        report.retainedCount = m_store.retainedFiles().size();
        for (auto it = m_sessions.constBegin(); it != m_sessions.constEnd(); ++it) {
            const auto& messages = it.value().messages;
            report.totalHistory += static_cast<int>(messages.size());
            if (messages.size() > 100) {
                report.largeSessions.push_back({
                    it.value().id,
                    static_cast<int>(messages.size()),
                    conversationMessageCount(messages),
                });
            }
        }
    }

    bool createdDefault = false;
    const int beforeCount = m_sessions.size();
    ensureCurrentSession();
    if (!m_sessions.contains(m_currentSessionId)) {
        m_currentSessionId = createSession(QStringLiteral("新对话")).id;
    }
    createdDefault = (m_sessions.size() != beforeCount);
    // Migrate legacy stores and persist sanitizations/initial defaults; clean split loads stay clean.
    m_dirty = !loaded.splitStore || loaded.historySanitized || createdDefault;
    ++m_messagesRevision;
    m_cachedMessagesSession.clear();
    return report;
}

QString SessionManager::ensureCurrentSession() {
    if (m_currentSessionId.isEmpty() || !m_sessions.contains(m_currentSessionId)) {
        if (m_sessions.isEmpty()) {
            createSession(QStringLiteral("新对话"));
        } else {
            m_currentSessionId = m_sessions.firstKey();
        }
    }
    return m_currentSessionId;
}

SessionData* SessionManager::currentSession() {
    auto it = m_sessions.find(m_currentSessionId);
    return it == m_sessions.end() ? nullptr : &it.value();
}

const SessionData* SessionManager::currentSession() const {
    auto it = m_sessions.constFind(m_currentSessionId);
    return it == m_sessions.constEnd() ? nullptr : &it.value();
}

SessionData* SessionManager::findSession(const QString& sessionId) {
    auto it = m_sessions.find(sessionId);
    return it == m_sessions.end() ? nullptr : &it.value();
}

const SessionData* SessionManager::findSession(const QString& sessionId) const {
    auto it = m_sessions.constFind(sessionId);
    return it == m_sessions.constEnd() ? nullptr : &it.value();
}

QVector<MessageData>& SessionManager::currentMessages() {
    ++m_messagesRevision;
    return m_sessions[m_currentSessionId].messages;
}

const QVector<MessageData>& SessionManager::currentMessages() const {
    auto it = m_sessions.constFind(m_currentSessionId);
    Q_ASSERT(it != m_sessions.constEnd());
    return it->messages;
}

bool SessionManager::markDirtyAndTrackTimestamps() {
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
    m_dirty = true;
    ++m_messagesRevision;
    return changed;
}

bool SessionManager::beginAsyncSave(QMap<QString, SessionData>* outSnapshot, QString* outActiveId) {
    if (!m_dirty || m_saveRunning) return false;
    m_dirty       = false;
    m_saveRunning = true;
    if (outSnapshot) *outSnapshot = m_sessions;
    if (outActiveId) *outActiveId = m_currentSessionId;
    return true;
}

bool SessionManager::writeSnapshot(
    const QMap<QString, SessionData>& snapshot,
    const QString&                    activeId,
    const QString&                    path
) {
    return m_store.write(snapshot, activeId, path);
}

bool SessionManager::endAsyncSave(bool ok) {
    m_saveRunning = false;
    if (!ok) m_dirty = true;
    return m_dirty;
}

bool SessionManager::writeCurrentSync(const QString& path) {
    m_saveRunning = false;
    const bool ok = m_store.write(m_sessions, m_currentSessionId, path);
    if (ok) m_dirty = false;
    return ok;
}

CreateSessionResult SessionManager::createSession(const QString& title) {
    if (m_sessions.contains(m_currentSessionId) && m_sessions[m_currentSessionId].messages.isEmpty()) {
        return {m_currentSessionId, m_sessions[m_currentSessionId].title, true};
    }

    SessionData session;
    session.id        = QUuid::createUuid().toString(QUuid::WithoutBraces);
    session.title     = title.isEmpty() ? QStringLiteral("新对话") : title;
    session.createdAt = QDateTime::currentDateTime().toString(Qt::ISODate);
    session.updatedAt = session.createdAt;

    m_sessions.insert(session.id, session);
    m_currentSessionId = session.id;
    ++m_messagesRevision;
    return {session.id, session.title, false};
}

SwitchSessionResult SessionManager::switchSession(const QString& sessionId) {
    if (!m_sessions.contains(sessionId)) return {false, false};
    if (m_currentSessionId == sessionId) return {true, false};
    // 不丢弃"空"的旧会话：空会话不写索引，离开 m_sessions 后会被 saveSessions() 当孤儿删掉。
    m_currentSessionId = sessionId;
    ++m_messagesRevision;
    return {true, true};
}

DeleteSessionResult SessionManager::deleteSession(const QString& sessionId) {
    if (!m_sessions.contains(sessionId)) return {};
    const bool wasCurrent = (sessionId == m_currentSessionId);
    m_observedMessages.remove(sessionId);
    m_sessions.remove(sessionId);

    DeleteSessionResult result;
    result.ok         = true;
    result.wasCurrent = wasCurrent;
    if (wasCurrent) {
        m_currentSessionId.clear();
        result.newCurrentId = ensureCurrentSession();
    } else {
        result.newCurrentId = m_currentSessionId;
    }
    ++m_messagesRevision;
    return result;
}

bool SessionManager::renameSession(const QString& sessionId, const QString& newTitle) {
    auto it = m_sessions.find(sessionId);
    if (it == m_sessions.end()) return false;
    const QString trimmed = newTitle.trimmed();
    if (trimmed.isEmpty()) return false;
    it->manualTitle = true;
    it->title       = trimmed;
    it->updatedAt   = QDateTime::currentDateTime().toString(Qt::ISODate);
    return true;
}

bool SessionManager::setPreviewTitle(const QString& sessionId, const QString& newTitle) {
    auto it = m_sessions.find(sessionId);
    if (it == m_sessions.end()) return false;
    const QString trimmed = newTitle.trimmed();
    if (trimmed.isEmpty()) return false;
    // 只覆盖"还没标题"的会话：手动改名（manualTitle）和已经兜过预览串的都不再改。
    if (it->manualTitle || !isPlaceholderSessionTitle(it->title)) return false;
    it->title        = trimmed;
    // 标记成预览：DeepSeek 原生标题回来时必须能覆盖它。
    it->previewTitle = true;
    it->updatedAt    = QDateTime::currentDateTime().toString(Qt::ISODate);
    m_dirty          = true;
    return true;
}

QString SessionManager::sessionsJson() const { return serializeSessionsListJson(m_sessions, m_currentSessionId); }

QVariantList SessionManager::currentMessagesVariant() const {
    auto it = m_sessions.constFind(m_currentSessionId);
    if (it == m_sessions.constEnd()) return {};
    if (m_cachedMessagesSession == m_currentSessionId && m_cachedMessagesRevision == m_messagesRevision) {
        return m_cachedMessagesVariant;
    }
    m_cachedMessagesVariant  = sessionMessagesToVariantList(it->messages);
    m_cachedMessagesSession  = m_currentSessionId;
    m_cachedMessagesRevision = m_messagesRevision;
    return m_cachedMessagesVariant;
}

QVariantList SessionManager::sessionMessagesVariant(const QString& sessionId) const {
    auto it = m_sessions.constFind(sessionId);
    if (it == m_sessions.constEnd()) return {};
    return sessionSummaryMessagesToVariantList(it->messages);
}

bool SessionManager::truncateHistory(int index) {
    auto* session = currentSession();
    if (!session || index < 0 || index >= session->messages.size()) return false;
    session->messages.resize(index);
    session->contextSummary = {};
    session->updatedAt      = QDateTime::currentDateTime().toString(Qt::ISODate);
    ++m_messagesRevision;
    return true;
}

bool SessionManager::deleteMessage(int index) {
    auto* session = currentSession();
    if (!session || index < 0 || index >= session->messages.size()) return false;
    session->messages.remove(index);
    session->contextSummary = {};
    session->updatedAt      = QDateTime::currentDateTime().toString(Qt::ISODate);
    ++m_messagesRevision;
    return true;
}

int SessionManager::findRegenerateUserIndex(int assistantIndex) const {
    const auto* session = currentSession();
    if (!session || assistantIndex < 0 || assistantIndex >= session->messages.size()) return -1;
    if (session->messages[assistantIndex].role != QLatin1String("assistant")) return -1;
    for (int i = assistantIndex - 1; i >= 0; --i) {
        if (session->messages[i].role == QLatin1String("user")) return i;
    }
    return -1;
}

void SessionManager::clearCurrentMessages() {
    auto* session = currentSession();
    if (!session) return;
    session->messages.clear();
    session->contextSummary = {};
    session->updatedAt      = QDateTime::currentDateTime().toString(Qt::ISODate);
    ++m_messagesRevision;
}

bool SessionManager::hasMessageId(const QString& sessionId, const QString& messageId) const {
    const auto* session = findSession(sessionId);
    if (!session || messageId.isEmpty()) return false;
    for (const auto& message : session->messages) {
        if (message.messageId == messageId) return true;
    }
    return false;
}

bool SessionManager::updateMessageToolStates(
    const QString&      sessionId,
    const QString&      messageId,
    const QVariantList& states
) {
    auto* session = findSession(sessionId);
    if (!session || messageId.isEmpty()) return false;
    for (auto& message : session->messages) {
        if (message.messageId != messageId) continue;
        message.toolStates = states;
        ++m_messagesRevision;
        return true;
    }
    return false;
}

bool SessionManager::updateMessageToolCallsAndStates(
    const QString&      sessionId,
    const QString&      messageId,
    const QString&      toolCallsJson,
    const QVariantList& states
) {
    auto* session = findSession(sessionId);
    if (!session || messageId.isEmpty()) return false;
    bool updated = false;
    for (auto& message : session->messages) {
        if (message.messageId != messageId) continue;
        message.toolCallsJson = toolCallsJson;
        message.toolStates    = states;
        updated               = true;
    }
    if (updated) ++m_messagesRevision;
    return updated;
}

bool SessionManager::findMessageOffsets(
    const QString& sessionId,
    const QString& messageId,
    int*           answerLen,
    int*           reasoningLen
) const {
    const auto* session = findSession(sessionId);
    if (!session || messageId.isEmpty()) return false;
    for (const auto& message : session->messages) {
        if (message.messageId != messageId) continue;
        if (answerLen) *answerLen = message.content.size();
        if (reasoningLen) *reasoningLen = message.reasoning.size();
        return true;
    }
    return false;
}

} // namespace mod::chatbot
