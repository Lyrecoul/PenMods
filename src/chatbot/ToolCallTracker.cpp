#include "chatbot/ToolCallTracker.h"

#include <QJsonObject>

namespace mod::chatbot {

bool ToolCallTracker::isTerminalState(const QString& state) {
    return state == QStringLiteral("done") || state == QStringLiteral("error") || state == QStringLiteral("cancelled");
}

QJsonArray ToolCallTracker::repairToolCallIds(
    const QJsonArray& calls,
    const QString&    messageId,
    QSet<QString>*    invalidIds
) {
    QJsonArray    repaired = calls;
    QSet<QString> seenIds;
    if (invalidIds) invalidIds->clear();

    for (int i = 0; i < repaired.size(); ++i) {
        QJsonObject call = repaired[i].toObject();
        QString     id   = call[QStringLiteral("id")].toString();
        if (id.isEmpty() || seenIds.contains(id)) {
            id                          = messageId + QStringLiteral("_invalid_") + QString::number(i);
            call[QStringLiteral("id")]  = id;
            repaired[i]                 = call;
            if (invalidIds) invalidIds->insert(id);
        }
        seenIds.insert(id);
    }
    return repaired;
}

void ToolCallTracker::clearAll() {
    m_batch.clear();
    m_states.clear();
    m_flushScheduled = false;
}

bool ToolCallTracker::hasActiveNonServerTool() const {
    for (const auto& value : m_states) {
        const auto state = value.toMap();
        if (!state.value(QStringLiteral("server")).toBool()
            && !isTerminalState(state.value(QStringLiteral("state")).toString())) {
            return true;
        }
    }
    return false;
}

bool ToolCallTracker::publishState(
    QVariantMap  state,
    int          fallbackAnswerOffset,
    int          fallbackReasoningOffset,
    QVariantMap* outState,
    bool*        outTerminal
) {
    if (outTerminal) *outTerminal = false;
    // One card represents this response's tool batch. Anchor it where the first
    // tool appeared; later status updates must not move it past the answer.
    const auto anchor = m_states.isEmpty() ? QVariantMap{} : m_states.first().toMap();
    state[QStringLiteral("answerOffset")] =
        anchor.value(QStringLiteral("answerOffset"), fallbackAnswerOffset);
    state[QStringLiteral("reasoningOffset")] =
        anchor.value(QStringLiteral("reasoningOffset"), fallbackReasoningOffset);

    bool found = false;
    for (auto& value : m_states) {
        const auto old = value.toMap();
        if (old.value(QStringLiteral("key")) != state.value(QStringLiteral("key"))) continue;
        if (isTerminalState(old.value(QStringLiteral("state")).toString())) return false;
        value = state;
        found = true;
        break;
    }
    if (!found) m_states.append(state);

    if (outState) *outState = state;
    if (outTerminal) *outTerminal = isTerminalState(state.value(QStringLiteral("state")).toString());
    return true;
}

QVariantMap ToolCallTracker::buildPreparedState(
    int            index,
    const QString& callId,
    const QString& name,
    const QString& arguments,
    const QString& messageId,
    const QString& sessionId
) const {
    QString key = messageId + QStringLiteral(":tool:") + QString::number(index);
    if (!callId.isEmpty()) {
        for (const auto& value : m_states) {
            const auto previous = value.toMap();
            if (!previous.value(QStringLiteral("server")).toBool()
                && previous.value(QStringLiteral("callId")).toString() == callId) {
                key = previous.value(QStringLiteral("key")).toString();
                break;
            }
        }
    }
    return QVariantMap{
        {QStringLiteral("key"), key},
        {QStringLiteral("batchId"), messageId},
        {QStringLiteral("sessionId"), sessionId},
        {QStringLiteral("callId"), callId},
        {QStringLiteral("name"), name},
        {QStringLiteral("arguments"), arguments},
        {QStringLiteral("state"), QStringLiteral("preparing")},
        {QStringLiteral("text"), QStringLiteral("准备调用：") + (name.isEmpty() ? QStringLiteral("工具") : name)},
        {QStringLiteral("result"), QString()},
        {QStringLiteral("server"), false}
    };
}

bool ToolCallTracker::updateState(
    const QString& callId,
    const QString& status,
    const QString& text,
    const QString& result,
    int            fallbackAnswerOffset,
    int            fallbackReasoningOffset,
    QVariantMap*   outState,
    bool*          outTerminal
) {
    for (const auto& value : m_states) {
        auto state = value.toMap();
        if (state.value(QStringLiteral("callId")).toString() != callId
            || state.value(QStringLiteral("server")).toBool()) {
            continue;
        }
        state[QStringLiteral("state")]  = status;
        state[QStringLiteral("text")]   = text;
        state[QStringLiteral("result")] = result;
        return publishState(std::move(state), fallbackAnswerOffset, fallbackReasoningOffset, outState, outTerminal);
    }
    return false;
}

QVector<QVariantMap> ToolCallTracker::finishOutstanding(
    const QString& status,
    const QString& reason,
    int            fallbackAnswerOffset,
    int            fallbackReasoningOffset,
    bool*          anyTerminal
) {
    if (anyTerminal) *anyTerminal = false;
    QVector<QVariantMap> updated;
    const auto           snapshot = m_states;
    for (const auto& value : snapshot) {
        auto state = value.toMap();
        if (isTerminalState(state.value(QStringLiteral("state")).toString())) continue;
        state[QStringLiteral("state")]  = status;
        state[QStringLiteral("text")]   = reason;
        state[QStringLiteral("result")] = reason;
        QVariantMap published;
        bool        terminal = false;
        if (publishState(std::move(state), fallbackAnswerOffset, fallbackReasoningOffset, &published, &terminal)) {
            updated.append(published);
            if (terminal && anyTerminal) *anyTerminal = true;
        }
    }
    return updated;
}

void ToolCallTracker::registerBatchEntry(const QString& id, const QString& name) {
    m_batch.append({id, name, false, QString()});
}

bool ToolCallTracker::submitResult(const QString& toolCallId, const QString& result) {
    for (auto& entry : m_batch) {
        if (entry.id == toolCallId && !entry.resolved) {
            entry.resolved = true;
            entry.result   = result;
            return true;
        }
    }
    return false;
}

bool ToolCallTracker::isBatchReady() const {
    if (m_batch.isEmpty()) return false;
    for (const auto& entry : m_batch) {
        if (!entry.resolved) return false;
    }
    return true;
}

QVector<ToolCallEntry> ToolCallTracker::takeReadyBatch() {
    if (!isBatchReady()) return {};
    QVector<ToolCallEntry> ready = std::move(m_batch);
    m_batch.clear();
    return ready;
}

QVector<ToolCallEntry> ToolCallTracker::resolvePending(const QString& reason) {
    if (m_batch.isEmpty()) return {};
    QVector<ToolCallEntry> resolved;
    for (const auto& entry : m_batch) {
        if (entry.id.isEmpty()) continue;
        ToolCallEntry out = entry;
        out.result        = entry.resolved ? entry.result : reason;
        out.resolved      = true;
        resolved.append(std::move(out));
    }
    m_batch.clear();
    return resolved;
}

} // namespace mod::chatbot
