// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "chatbot/UsageTracker.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QStringList>
#include <QUrl>
#include <QVariant>

namespace mod::chatbot {

ParsedUsage parseUsageTokens(const QJsonObject& usage) {
    ParsedUsage out;
    if (usage.isEmpty()) return out;

    quint64 input = static_cast<quint64>(usage[QLatin1String("prompt_tokens")].toVariant().toULongLong());
    if (input == 0) input = static_cast<quint64>(usage[QLatin1String("input_tokens")].toVariant().toULongLong());

    const QJsonObject promptDetails = usage[QLatin1String("prompt_tokens_details")].toObject();
    const QJsonObject inputDetails  = usage[QLatin1String("input_tokens_details")].toObject();
    quint64           cached =
        static_cast<quint64>(promptDetails[QLatin1String("cached_tokens")].toVariant().toULongLong());
    if (cached == 0)
        cached = static_cast<quint64>(inputDetails[QLatin1String("cached_tokens")].toVariant().toULongLong());

    const quint64 cacheHit =
        static_cast<quint64>(usage[QLatin1String("prompt_cache_hit_tokens")].toVariant().toULongLong());
    const quint64 cacheMiss =
        static_cast<quint64>(usage[QLatin1String("prompt_cache_miss_tokens")].toVariant().toULongLong());
    if (cacheHit > 0 || cacheMiss > 0) {
        cached = cacheHit;
        input  = cacheHit + cacheMiss;
    }

    const quint64 cacheRead =
        static_cast<quint64>(usage[QLatin1String("cache_read_input_tokens")].toVariant().toULongLong());
    const quint64 cacheCreation =
        static_cast<quint64>(usage[QLatin1String("cache_creation_input_tokens")].toVariant().toULongLong());
    if (cacheRead > 0 || cacheCreation > 0) {
        cached  = cacheRead;
        input  += cacheRead + cacheCreation;
    }

    quint64 output = static_cast<quint64>(usage[QLatin1String("completion_tokens")].toVariant().toULongLong());
    if (output == 0) output = static_cast<quint64>(usage[QLatin1String("output_tokens")].toVariant().toULongLong());

    const quint64 inputForStats = input > cached ? input : cached;
    quint64       hit           = cacheHit;
    quint64       miss          = cacheMiss;
    if (hit == 0 && miss == 0) {
        hit  = cached;
        miss = inputForStats > cached ? inputForStats - cached : 0;
    }

    out.input     = inputForStats;
    out.output    = output;
    out.cached    = cached;
    out.cacheHit  = hit;
    out.cacheMiss = miss;
    return out;
}

QString deriveBalanceEndpoint(const QString& apiEndpoint) {
    const QUrl endpoint(apiEndpoint);
    if (!endpoint.isValid() || endpoint.host().isEmpty()
        || !endpoint.scheme().startsWith(QStringLiteral("http"), Qt::CaseInsensitive))
        return QString();
    if (endpoint.host().compare(QStringLiteral("api.deepseek.com"), Qt::CaseInsensitive) == 0)
        return QStringLiteral("https://api.deepseek.com/user/balance");

    static const QStringList operationSuffixes = {
        QStringLiteral("/chat/completions"),
        QStringLiteral("/responses"),
        QStringLiteral("/messages"),
        QStringLiteral("/completions"),
    };
    QString path = endpoint.path();
    while (path.endsWith(QLatin1Char('/'))) path.chop(1);
    for (const auto& suffix : operationSuffixes) {
        if (path.endsWith(suffix, Qt::CaseInsensitive)) {
            path.chop(suffix.size());
            break;
        }
    }
    while (path.endsWith(QLatin1Char('/'))) path.chop(1);
    QString base = endpoint.scheme() + QStringLiteral("://") + endpoint.host();
    if (endpoint.port() > 0) base += QLatin1Char(':') + QString::number(endpoint.port());
    return base + path + QStringLiteral("/user/balance");
}

QString formatBalanceResponse(const QByteArray& body) {
    const QJsonObject object = QJsonDocument::fromJson(body).object();
    if (object.isEmpty()) return QString();
    QStringList balances;
    for (const QJsonValue& value : object.value(QLatin1String("balance_infos")).toArray()) {
        const QJsonObject info  = value.toObject();
        const QString     total = info.value(QLatin1String("total_balance")).toVariant().toString();
        if (total.isEmpty()) continue;
        const QString currency = info.value(QLatin1String("currency")).toString();
        balances << (currency.isEmpty() ? total : total + QLatin1Char(' ') + currency);
    }
    if (balances.isEmpty()) {
        const QJsonObject data    = object.value(QLatin1String("data")).toObject();
        const QJsonObject source  = data.isEmpty() ? object : data;
        const QString     balance = source.value(QLatin1String("balance")).toVariant().toString();
        if (balance.isEmpty()) return QString();
        const QString currency = source.value(QLatin1String("currency")).toString();
        return currency.isEmpty() ? balance : balance + QLatin1Char(' ') + currency;
    }
    QString          text      = balances.join(QStringLiteral(" / "));
    const QJsonValue available = object.value(QLatin1String("is_available"));
    if (available.isBool() && !available.toBool()) text += QStringLiteral("（不可用）");
    return text;
}

void UsageTracker::beginRequest() {
    m_requestTimer.start();
    m_firstTokenMs   = -1;
    m_pendingUsage   = QJsonObject();
    m_usageCommitted = false;
}

void UsageTracker::noteFirstToken() {
    if (m_firstTokenMs >= 0 || !m_requestTimer.isValid()) return;
    m_firstTokenMs = m_requestTimer.elapsed();
}

void UsageTracker::stage(const QJsonObject& usage) {
    if (!usage.isEmpty()) m_pendingUsage = usage;
}

UsageTracker::CommitResult UsageTracker::commit(
    const QString& sessionId,
    qint64         elapsedMsOverride,
    qint64         firstTokenMsOverride
) {
    CommitResult result;
    if (m_usageCommitted || m_pendingUsage.isEmpty()) return result;
    m_usageCommitted = true;

    const QJsonObject usage = m_pendingUsage;
    m_pendingUsage          = QJsonObject();

    const ParsedUsage parsed = parseUsageTokens(usage);
    if (parsed.input != 0 || parsed.cached != 0 || parsed.output != 0) {
        auto&        sessionUsage = m_sessionUsage[sessionId];
        const qint64 elapsed =
            elapsedMsOverride >= 0
                ? elapsedMsOverride
                : (m_requestTimer.isValid() ? static_cast<qint64>(m_requestTimer.elapsed()) : 0);
        const qint64 firstTokenMs = firstTokenMsOverride != -2 ? firstTokenMsOverride : m_firstTokenMs;
        const qint64 generation =
            (firstTokenMs >= 0 && elapsed > firstTokenMs) ? elapsed - firstTokenMs : elapsed;

        sessionUsage.lastInputTokens     = parsed.input;
        sessionUsage.lastOutputTokens    = parsed.output;
        sessionUsage.lastCachedTokens    = parsed.cached;
        sessionUsage.lastCacheHitTokens  = parsed.cacheHit;
        sessionUsage.lastCacheMissTokens = parsed.cacheMiss;
        sessionUsage.lastContextTokens   = parsed.input;
        sessionUsage.tokPerSec           = (generation > 0 && parsed.output > 0)
                                               ? static_cast<double>(parsed.output) * 1000.0
                                                     / static_cast<double>(generation)
                                               : 0.0;
        sessionUsage.lastDurationMs      = elapsed;
        sessionUsage.sessionInputTokens  += parsed.input;
        sessionUsage.sessionOutputTokens += parsed.output;
        sessionUsage.sessionCachedTokens += parsed.cached;
        result.sessionUpdated            = true;
    }

    if (parsed.input == 0 && parsed.cached == 0) return result;

    m_lastInputTokens    = parsed.input;
    m_lastCachedTokens   = parsed.cached;
    m_totalInputTokens  += parsed.input;
    m_totalCachedTokens += parsed.cached;
    ++m_cacheSampleCount;

    result.cacheUpdated = true;
    result.input        = parsed.input;
    result.cached       = parsed.cached;
    result.lastRate =
        parsed.input > 0 ? 100.0 * static_cast<double>(parsed.cached) / static_cast<double>(parsed.input) : 0.0;
    result.totalInput  = m_totalInputTokens;
    result.totalCached = m_totalCachedTokens;
    result.totalRate   = m_totalInputTokens > 0
                             ? 100.0 * static_cast<double>(m_totalCachedTokens)
                                   / static_cast<double>(m_totalInputTokens)
                             : 0.0;
    result.sampleCount = m_cacheSampleCount;
    return result;
}

void UsageTracker::removeSession(const QString& sessionId) { m_sessionUsage.remove(sessionId); }

QVariantMap UsageTracker::usageStats(const QString& sessionId, int maxContextSize) const {
    const auto found = m_sessionUsage.constFind(sessionId);
    if (found == m_sessionUsage.constEnd()) {
        return {
            {"inputTokens",         QVariant::fromValue<qulonglong>(0)},
            {"outputTokens",        QVariant::fromValue<qulonglong>(0)},
            {"cachedTokens",        QVariant::fromValue<qulonglong>(0)},
            {"cacheHitTokens",      QVariant::fromValue<qulonglong>(0)},
            {"cacheMissTokens",     QVariant::fromValue<qulonglong>(0)},
            {"totalInputTokens",    QVariant::fromValue<qulonglong>(0)},
            {"totalOutputTokens",   QVariant::fromValue<qulonglong>(0)},
            {"totalCachedTokens",   QVariant::fromValue<qulonglong>(0)},
            {"sessionInputTokens",  QVariant::fromValue<qulonglong>(0)},
            {"sessionCachedTokens", QVariant::fromValue<qulonglong>(0)},
            {"sessionCacheRate",    0.0                               },
            {"tokPerSec",           0.0                               },
            {"contextTokens",       QVariant::fromValue<qulonglong>(0)},
            {"maxContextSize",      maxContextSize                    },
            {"lastDurationMs",      QVariant::fromValue<qlonglong>(0) },
        };
    }
    const auto&  usage     = *found;
    const double cacheRate = usage.sessionInputTokens > 0
                                 ? 100.0 * static_cast<double>(usage.sessionCachedTokens)
                                       / static_cast<double>(usage.sessionInputTokens)
                                 : 0.0;
    return {
        {"inputTokens",         QVariant::fromValue<qulonglong>(usage.lastInputTokens)    },
        {"outputTokens",        QVariant::fromValue<qulonglong>(usage.lastOutputTokens)   },
        {"cachedTokens",        QVariant::fromValue<qulonglong>(usage.lastCachedTokens)   },
        {"cacheHitTokens",      QVariant::fromValue<qulonglong>(usage.lastCacheHitTokens) },
        {"cacheMissTokens",     QVariant::fromValue<qulonglong>(usage.lastCacheMissTokens)},
        {"totalInputTokens",    QVariant::fromValue<qulonglong>(usage.sessionInputTokens) },
        {"totalOutputTokens",   QVariant::fromValue<qulonglong>(usage.sessionOutputTokens)},
        {"totalCachedTokens",   QVariant::fromValue<qulonglong>(usage.sessionCachedTokens)},
        {"sessionInputTokens",  QVariant::fromValue<qulonglong>(usage.sessionInputTokens) },
        {"sessionCachedTokens", QVariant::fromValue<qulonglong>(usage.sessionCachedTokens)},
        {"sessionCacheRate",    cacheRate                                                 },
        {"tokPerSec",           usage.tokPerSec                                           },
        {"contextTokens",       QVariant::fromValue<qulonglong>(usage.lastContextTokens)  },
        {"maxContextSize",      maxContextSize                                            },
        {"lastDurationMs",      QVariant::fromValue<qlonglong>(usage.lastDurationMs)      },
    };
}

QVariantMap UsageTracker::apiCacheStats() const {
    const double totalRate = m_totalInputTokens > 0
                                 ? 100.0 * static_cast<double>(m_totalCachedTokens)
                                       / static_cast<double>(m_totalInputTokens)
                                 : 0.0;
    const double lastRate =
        m_lastInputTokens > 0
            ? 100.0 * static_cast<double>(m_lastCachedTokens) / static_cast<double>(m_lastInputTokens)
            : 0.0;
    return {
        {"sampleCount",       QVariant::fromValue<qulonglong>(m_cacheSampleCount) },
        {"totalInputTokens",  QVariant::fromValue<qulonglong>(m_totalInputTokens) },
        {"totalCachedTokens", QVariant::fromValue<qulonglong>(m_totalCachedTokens)},
        {"totalRate",         totalRate                                           },
        {"lastInputTokens",   QVariant::fromValue<qulonglong>(m_lastInputTokens)  },
        {"lastCachedTokens",  QVariant::fromValue<qulonglong>(m_lastCachedTokens) },
        {"lastRate",          lastRate                                            },
    };
}

void UsageTracker::resetApiCacheStats() {
    m_cacheSampleCount  = 0;
    m_totalInputTokens  = 0;
    m_totalCachedTokens = 0;
    m_lastInputTokens   = 0;
    m_lastCachedTokens  = 0;
}

} // namespace mod::chatbot
