#pragma once

#include <QJsonArray>
#include <QSet>
#include <QString>
#include <QVariantList>
#include <QVariantMap>
#include <QVector>

namespace mod::chatbot {

struct ToolCallEntry {
    QString id;
    QString name;
    bool    resolved = false;
    QString result;
};

class ToolCallTracker {
public:
    static bool isTerminalState(const QString& state);

    // Repairs empty or duplicate tool call IDs using messageId + index.
    static QJsonArray repairToolCallIds(
        const QJsonArray& calls,
        const QString&    messageId,
        QSet<QString>*    invalidIds = nullptr
    );

    void clearBatch() { m_batch.clear(); }
    void clearStates() { m_states.clear(); }
    void clearAll();

    void setFlushScheduled(bool scheduled) { m_flushScheduled = scheduled; }
    bool flushScheduled() const { return m_flushScheduled; }

    bool hasBatch() const { return !m_batch.isEmpty(); }
    bool hasStates() const { return !m_states.isEmpty(); }
    bool hasActiveNonServerTool() const;

    const QVariantList&           states() const { return m_states; }
    const QVector<ToolCallEntry>& batch() const { return m_batch; }

    // UI tool state management. Returns true if m_states was updated (caller persists/emits).
    bool publishState(
        QVariantMap  state,
        int          fallbackAnswerOffset,
        int          fallbackReasoningOffset,
        QVariantMap* outState    = nullptr,
        bool*        outTerminal = nullptr
    );
    QVariantMap buildPreparedState(
        int            index,
        const QString& callId,
        const QString& name,
        const QString& arguments,
        const QString& messageId,
        const QString& sessionId
    ) const;
    bool updateState(
        const QString& callId,
        const QString& status,
        const QString& text,
        const QString& result,
        int            fallbackAnswerOffset,
        int            fallbackReasoningOffset,
        QVariantMap*   outState    = nullptr,
        bool*          outTerminal = nullptr
    );
    QVector<QVariantMap> finishOutstanding(
        const QString& status,
        const QString& reason,
        int            fallbackAnswerOffset,
        int            fallbackReasoningOffset,
        bool*          anyTerminal = nullptr
    );

    // Batch result collection.
    void                   registerBatchEntry(const QString& id, const QString& name);
    bool                   submitResult(const QString& toolCallId, const QString& result);
    bool                   isBatchReady() const;
    QVector<ToolCallEntry> takeReadyBatch();
    QVector<ToolCallEntry> resolvePending(const QString& reason);

private:
    QVariantList           m_states;
    QVector<ToolCallEntry> m_batch;
    bool                   m_flushScheduled = false;
};

} // namespace mod::chatbot
