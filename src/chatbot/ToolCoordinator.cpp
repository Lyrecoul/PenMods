// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "chatbot/ToolCoordinator.h"

#include "shell/ShellCommandPolicy.h"

#include <QJsonDocument>
#include <QSet>
#include <QTimer>

namespace mod::chatbot {

bool ToolCoordinator::isCancelled() const { return m_callbacks.isCancelled && m_callbacks.isCancelled(); }

QString ToolCoordinator::currentSessionId() const {
    return m_callbacks.currentSessionId ? m_callbacks.currentSessionId() : QString();
}

QString ToolCoordinator::responseSessionId() const {
    return m_callbacks.responseSessionId ? m_callbacks.responseSessionId() : QString();
}

QString ToolCoordinator::responseMessageId() const {
    return m_callbacks.responseMessageId ? m_callbacks.responseMessageId() : QString();
}

int ToolCoordinator::requestSeq() const { return m_callbacks.requestSeq ? m_callbacks.requestSeq() : 0; }

int ToolCoordinator::streamBufferLength() const {
    return m_callbacks.streamBufferLength ? m_callbacks.streamBufferLength() : 0;
}

int ToolCoordinator::reasoningBufferLength() const {
    return m_callbacks.reasoningBufferLength ? m_callbacks.reasoningBufferLength() : 0;
}

bool ToolCoordinator::syncStatesToMessage() const {
    return m_callbacks.syncMessageToolStates
        && m_callbacks.syncMessageToolStates(currentSessionId(), responseMessageId(), m_tracker.states());
}

void ToolCoordinator::beginRequest() {
    m_tracker.clearStates();
    m_tracker.setFlushScheduled(false);
    m_prepareThrottle.clear();
}

QVariantList ToolCoordinator::collectToolStates(const QVector<MessageData>& messages, bool hasForegroundReplies) const {
    QVariantList states;
    for (const auto& message : messages) states += message.toolStates;
    if (responseSessionId() == currentSessionId() && (hasForegroundReplies || m_tracker.hasBatch())) {
        QSet<QString> existingKeys;
        for (const auto& stored : states) {
            existingKeys.insert(stored.toMap().value(QStringLiteral("key")).toString());
        }
        for (const auto& value : m_tracker.states()) {
            const QString key = value.toMap().value(QStringLiteral("key")).toString();
            if (!existingKeys.contains(key)) {
                existingKeys.insert(key);
                states.append(value);
            }
        }
    }
    return states;
}

void ToolCoordinator::publishTool(QVariantMap state) {
    const QString currentId = currentSessionId();
    if (responseSessionId() != currentId) return;
    int answerOffset    = streamBufferLength();
    int reasoningOffset = reasoningBufferLength();
    if (!m_tracker.hasStates() && m_callbacks.findMessageOffsets) {
        // Non-streaming local calls are published after their assistant message
        // is saved, without going through the streaming text buffers.
        m_callbacks.findMessageOffsets(currentId, responseMessageId(), &answerOffset, &reasoningOffset);
    }
    QVariantMap published;
    bool        terminal = false;
    if (!m_tracker.publishState(std::move(state), answerOffset, reasoningOffset, &published, &terminal)) {
        return;
    }
    // Save terminal states before a continuation can fail or the page is reopened.
    if (syncStatesToMessage() && terminal && m_callbacks.saveSessions) m_callbacks.saveSessions();
    if (m_callbacks.onToolStateChanged) m_callbacks.onToolStateChanged(published);
    if (m_callbacks.onToolStatesChanged) m_callbacks.onToolStatesChanged();
}

void ToolCoordinator::prepareTool(int index, const QJsonObject& call, bool force) {
    const QJsonObject fn        = call.value(QStringLiteral("function")).toObject();
    const QString     name      = fn.value(QStringLiteral("name")).toString();
    const QString     arguments = fn.value(QStringLiteral("arguments")).toString();
    const QString     callId    = call.value(QStringLiteral("id")).toString();
    if (!force) {
        auto it = m_prepareThrottle.find(index);
        if (it != m_prepareThrottle.end() && it->callId == callId && it->name == name
            && (it->timer.isValid() && it->timer.elapsed() < 100) && (arguments.size() - it->argLen < 64)) {
            return;
        }
    }
    auto& entry  = m_prepareThrottle[index];
    entry.callId = callId;
    entry.name   = name;
    entry.argLen = arguments.size();
    entry.timer.start();
    publishTool(m_tracker.buildPreparedState(index, callId, name, arguments, responseMessageId(), currentSessionId()));
}

void ToolCoordinator::updateTool(
    const QString& callId,
    const QString& status,
    const QString& text,
    const QString& result
) {
    const QString currentId = currentSessionId();
    if (responseSessionId() != currentId) return;
    int answerOffset    = streamBufferLength();
    int reasoningOffset = reasoningBufferLength();
    if (!m_tracker.hasStates() && m_callbacks.findMessageOffsets) {
        m_callbacks.findMessageOffsets(currentId, responseMessageId(), &answerOffset, &reasoningOffset);
    }
    QVariantMap published;
    bool        terminal = false;
    if (!m_tracker.updateState(callId, status, text, result, answerOffset, reasoningOffset, &published, &terminal)) {
        return;
    }
    if (syncStatesToMessage() && terminal && m_callbacks.saveSessions) m_callbacks.saveSessions();
    if (m_callbacks.onToolStateChanged) m_callbacks.onToolStateChanged(published);
    if (m_callbacks.onToolStatesChanged) m_callbacks.onToolStatesChanged();
}

void ToolCoordinator::finishOutstanding(const QString& status, const QString& reason) {
    if (responseSessionId() != currentSessionId()) return;
    bool       anyTerminal = false;
    const auto updated     = m_tracker.finishOutstanding(
        status,
        reason,
        streamBufferLength(),
        reasoningBufferLength(),
        &anyTerminal
    );
    if (updated.isEmpty()) return;
    if (syncStatesToMessage() && anyTerminal && m_callbacks.saveSessions) m_callbacks.saveSessions();
    if (m_callbacks.onToolStateChanged) {
        for (const auto& state : updated) m_callbacks.onToolStateChanged(state);
    }
    if (m_callbacks.onToolStatesChanged) m_callbacks.onToolStatesChanged();
}

void ToolCoordinator::finishIncompleteStreamTools() {
    // Client tools continue after this response; only unfinished server tools end here.
    const auto states = m_tracker.states();
    for (const auto& value : states) {
        auto state = value.toMap();
        if (state.value(QStringLiteral("server")).toBool()
            && state.value(QStringLiteral("state")).toString() == QLatin1String("running")) {
            state[QStringLiteral("state")] = QStringLiteral("error");
            state[QStringLiteral("text")]  = QStringLiteral("服务器工具执行未完成");
            publishTool(state);
        }
    }
    // A stream ending with incomplete client arguments must not leave a card
    // indefinitely preparing. Dispatched tools are pending/running by this point.
    const auto remaining = m_tracker.states();
    for (const auto& value : remaining) {
        auto state = value.toMap();
        if (state.value(QStringLiteral("state")).toString() != QLatin1String("preparing")) continue;
        state[QStringLiteral("state")] = QStringLiteral("error");
        state[QStringLiteral("text")]  = QStringLiteral("工具调用未完成，本次没有执行");
        publishTool(state);
    }
}

void ToolCoordinator::updateServerTool(const QJsonObject& item, const QString& status) {
    const auto id = item[QStringLiteral("id")].toString();
    if (id.isEmpty()) return;
    const auto name    = item[QStringLiteral("type")].toString();
    auto       details = item;
    // Generated image data belongs in AttachmentManager, never in sessions.json
    // or the tool card's JSON display metadata.
    if (name == QLatin1String("image_generation_call")) details.remove(QStringLiteral("result"));
    const QString msgId = responseMessageId();
    publishTool({
        {QStringLiteral("key"), msgId + QStringLiteral(":server:") + id},
        {QStringLiteral("callId"), id},
        {QStringLiteral("batchId"), msgId},
        {QStringLiteral("sessionId"), currentSessionId()},
        {QStringLiteral("name"), name},
        {QStringLiteral("server"), true},
        {QStringLiteral("state"), status},
        {QStringLiteral("text"),
         (status == QLatin1String("done")
              ? QStringLiteral("已完成：")
              : status == QLatin1String("error") ? QStringLiteral("执行失败：") : QStringLiteral("正在执行："))
             + name},
        {QStringLiteral("result"), QString::fromUtf8(QJsonDocument(details).toJson(QJsonDocument::Compact))},
    });
}

void ToolCoordinator::dispatchToolCalls(
    QObject*                       context,
    const QString&                 toolCallsJson,
    const ToolCallDispatchContext& dispatchCtx,
    const QString&                 shellModeName
) {
    if (isCancelled()) return;
    const auto doc = QJsonDocument::fromJson(toolCallsJson.toUtf8());
    if (!doc.isArray()) {
        finishOutstanding(QStringLiteral("error"), QStringLiteral("工具调用格式无效"));
        if (m_callbacks.onToolCallReceived) m_callbacks.onToolCallReceived(toolCallsJson);
        if (m_callbacks.onError) m_callbacks.onError(QStringLiteral("工具调用格式无效，本次没有执行"));
        return;
    }

    m_tracker.clearBatch();
    const QString batchId          = responseMessageId();
    const QString currentSession   = currentSessionId();
    const int     seq              = requestSeq();
    QSet<QString> invalidIds;
    auto          calls = ToolCallTracker::repairToolCallIds(doc.array(), batchId, &invalidIds);
    // Register every entry before any synchronous rejection can resolve the batch.
    for (int i = 0; i < calls.size(); ++i) {
        const auto call = calls[i].toObject();
        const auto id   = call[QStringLiteral("id")].toString();
        prepareTool(i, call, true);
        m_tracker.registerBatchEntry(id, call[QStringLiteral("function")].toObject()[QStringLiteral("name")].toString());
    }
    // Store repaired IDs only locally and in the API's own tool_calls field.
    if (m_callbacks.syncMessageToolCallsAndStates) {
        m_callbacks.syncMessageToolCallsAndStates(
            currentSession,
            batchId,
            QString::fromUtf8(QJsonDocument(calls).toJson(QJsonDocument::Compact)),
            m_tracker.states()
        );
    }
    if (m_callbacks.onToolCallReceived) m_callbacks.onToolCallReceived(toolCallsJson);

    for (const auto& value : calls) {
        if (isCancelled()) break;
        const auto call     = value.toObject();
        const auto id       = call[QStringLiteral("id")].toString();
        const auto decision = evaluateToolCallDispatch(dispatchCtx, call, invalidIds.contains(id));
        switch (decision.action) {
        case ToolCallDispatchAction::Reject:
            if (decision.isShell && !decision.shellDecision.reason.empty() && m_callbacks.logWarn) {
                m_callbacks.logWarn(
                    "Shell 策略拒绝 [" + decision.id.toStdString() + "], mode="
                    + std::string(mod::shell::toolModeName(dispatchCtx.shellPolicy.mode)) + ", code="
                    + std::string(mod::shell::decisionCodeName(decision.shellDecision.code)) + ", reason="
                    + decision.shellDecision.reason
                );
            }
            updateTool(decision.id, QStringLiteral("error"), decision.failure, decision.failure);
            submitResultBatched(context, decision.id, decision.failure);
            if (decision.isShell && m_callbacks.onShellCommandFinished) {
                m_callbacks.onShellCommandFinished(decision.id, false, decision.failure, decision.rawArguments);
            }
            break;
        case ToolCallDispatchAction::WebSearch:
            if (m_callbacks.onExecuteWebSearch) m_callbacks.onExecuteWebSearch(decision.id, decision.argument);
            break;
        case ToolCallDispatchAction::ShellConfirm:
            // 只有 confirm 模式逐条询问；其余开启模式直接执行或拒绝。
            if (m_callbacks.onShellAddPending) m_callbacks.onShellAddPending(decision.id, decision.argument);
            break;
        case ToolCallDispatchAction::ShellAutoEnqueue:
            // 无需逐条确认：策略放行后入队，仍受并发/超时/输出/取消约束。
            updateTool(
                decision.id,
                QStringLiteral("pending"),
                QStringLiteral("自动执行（%1）：%2")
                    .arg(shellModeName, QString::fromStdString(decision.shellDecision.summary)),
                decision.argument
            );
            if (m_callbacks.logInfo) {
                m_callbacks.logInfo(
                    "Shell automatic 放行 [" + decision.id.toStdString() + "], code="
                    + std::string(mod::shell::decisionCodeName(decision.shellDecision.code)) + ", summary="
                    + decision.shellDecision.summary
                );
            }
            if (m_callbacks.onShellAutoEnqueue) {
                m_callbacks.onShellAutoEnqueue(decision.id, decision.argument, currentSession, batchId, seq);
            }
            break;
        }
    }

    // All unavailable calls still have results and a visible terminal state.
    if (m_callbacks.saveSessions) m_callbacks.saveSessions();
    if (calls.isEmpty()) {
        finishOutstanding(QStringLiteral("error"), QStringLiteral("工具调用为空"));
        if (m_callbacks.onError) m_callbacks.onError(QStringLiteral("工具调用为空，本次没有执行"));
    }
}

void ToolCoordinator::submitResultBatched(QObject* context, const QString& toolCallId, const QString& result) {
    if (!m_tracker.submitResult(toolCallId, result)) return;
    if (!m_tracker.flushScheduled() && context) {
        m_tracker.setFlushScheduled(true);
        const QString batch   = responseMessageId();
        const QString session = currentSessionId();
        const int     seq     = requestSeq();
        QTimer::singleShot(0, context, [this, batch, session, seq]() {
            if (seq != requestSeq() || batch != responseMessageId() || session != currentSessionId()) return;
            m_tracker.setFlushScheduled(false);
            tryFlushBatch();
        });
    }
}

void ToolCoordinator::tryFlushBatch() {
    if (isCancelled()) return;
    const auto ready = m_tracker.takeReadyBatch();
    if (ready.isEmpty()) return;
    if (m_callbacks.commitToolResults) m_callbacks.commitToolResults(ready, true, true);
}

void ToolCoordinator::resolvePending(const QString& reason) {
    const auto resolved = m_tracker.resolvePending(reason);
    if (resolved.isEmpty()) return;
    if (m_callbacks.commitToolResults) m_callbacks.commitToolResults(resolved, false, false);
}

} // namespace mod::chatbot
