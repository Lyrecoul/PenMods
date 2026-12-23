// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include <QByteArray>
#include <QElapsedTimer>
#include <QHash>
#include <QJsonObject>
#include <QString>
#include <QVariantMap>

namespace mod::chatbot {

struct ParsedUsage {
    quint64 input     = 0;
    quint64 output    = 0;
    quint64 cached    = 0;
    quint64 cacheHit  = 0;
    quint64 cacheMiss = 0;
};

// Parses OpenAI Chat Completions, Responses API, DeepSeek, and Anthropic usage objects.
ParsedUsage parseUsageTokens(const QJsonObject& usage);

// Derives the account balance endpoint from a chat/responses/messages endpoint.
QString deriveBalanceEndpoint(const QString& apiEndpoint);

// Formats a balance JSON response into display text; returns empty when missing/invalid.
QString formatBalanceResponse(const QByteArray& body);

class UsageTracker {
public:
    struct SessionUsage {
        quint64 lastInputTokens     = 0;
        quint64 lastOutputTokens    = 0;
        quint64 lastCachedTokens    = 0;
        quint64 lastCacheHitTokens  = 0;
        quint64 lastCacheMissTokens = 0;
        quint64 lastContextTokens   = 0;
        quint64 sessionInputTokens  = 0;
        quint64 sessionOutputTokens = 0;
        quint64 sessionCachedTokens = 0;
        double  tokPerSec           = 0.0;
        qint64  lastDurationMs      = 0;
    };

    struct CommitResult {
        bool    sessionUpdated = false;
        bool    cacheUpdated   = false;
        quint64 input          = 0;
        quint64 cached         = 0;
        double  lastRate       = 0.0;
        quint64 totalInput     = 0;
        quint64 totalCached    = 0;
        double  totalRate      = 0.0;
        quint64 sampleCount    = 0;
    };

    void         beginRequest();
    void         noteFirstToken();
    void         stage(const QJsonObject& usage);
    CommitResult commit(const QString& sessionId, qint64 elapsedMsOverride = -1, qint64 firstTokenMsOverride = -2);

    void        removeSession(const QString& sessionId);
    QVariantMap usageStats(const QString& sessionId, int maxContextSize) const;
    QVariantMap apiCacheStats() const;
    void        resetApiCacheStats();

private:
    QHash<QString, SessionUsage> m_sessionUsage;
    QJsonObject                  m_pendingUsage;
    bool                         m_usageCommitted = false;
    QElapsedTimer                m_requestTimer;
    qint64                       m_firstTokenMs = -1;

    quint64 m_cacheSampleCount  = 0;
    quint64 m_totalInputTokens  = 0;
    quint64 m_totalCachedTokens = 0;
    quint64 m_lastInputTokens   = 0;
    quint64 m_lastCachedTokens  = 0;
};

} // namespace mod::chatbot
