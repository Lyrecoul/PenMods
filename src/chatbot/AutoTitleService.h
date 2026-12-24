// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include "chatbot/HttpRequestRunner.h"
#include "chatbot/SessionData.h"

#include <QByteArray>
#include <QNetworkReply>
#include <QObject>
#include <QSet>
#include <QString>
#include <QUrl>

#include <functional>
#include <string>

#include <nlohmann/json.hpp>

namespace mod::chatbot {

// Pure config & session-title helpers (host-testable without Qt Widgets or mod::Config).
bool    autoTitleEnabledFromConfig(const nlohmann::json& cfg);
QString autoTitleModelIdFromConfig(const nlohmann::json& cfg);
int     autoTitleFrequencyFromConfig(const nlohmann::json& cfg);
int     normalizeAutoTitleFrequency(int frequency);
bool    isAutoTitleDue(const SessionData& session, int frequency);
bool    applyNativeSessionTitleToSession(SessionData& session, const QString& rawTitle);
bool    applyNativeFallbackPreviewTitle(SessionData& session);

struct RoundCompletionResult {
    bool    counted              = false;
    bool    fallbackTitleApplied = false;
    int     completedRounds      = 0;
    QString userId;
};

RoundCompletionResult recordCompletedRound(
    SessionData&   session,
    const QString& responseMessageId,
    bool           hasActiveTools,
    bool           deepseekTitleActive,
    bool           nativeTitleRequested
);

class AutoTitleService {
public:
    static constexpr int    kTimeoutMs = 20000;
    static constexpr qint64 kMaxBytes  = 64 * 1024;

    struct Callbacks {
        std::function<nlohmann::json()>                             readAutoTitleConfig;
        std::function<const nlohmann::json*(const std::string& id)> findModel;
        std::function<bool(int seq, const QString& sessionId)>      isCurrent;
        std::function<bool()>                                       isCancelled;
        std::function<bool()>                                       deepseekSessionTitleActive;
        std::function<SessionData*(const QString& sessionId)>       findSession;
        std::function<void()>                                       saveSessions;
        std::function<void()>                                       onSessionsChanged;
        std::function<void(const std::string&)>                     logInfo;
        std::function<void(const std::string&)>                     logWarn;
        std::function<void(const std::string&)>                     logDebug;
    };

    using Poster = std::function<QNetworkReply*(
        QObject*                                 context,
        const QUrl&                              url,
        const QByteArray&                        body,
        const HttpRequestOptions&                opts,
        std::function<void(const HttpResponse&)> onFinished
    )>;

    explicit AutoTitleService(HttpRequestRunner* runner = nullptr);

    void setRunner(HttpRequestRunner* runner) { m_runner = runner; }
    void setCallbacks(Callbacks callbacks) { m_callbacks = std::move(callbacks); }
    void setPoster(Poster poster) { m_poster = std::move(poster); }

    bool isNativeTitleWanted(const QString& sessionId, const SessionData& session, bool deepseekTitleActive) const;
    void markNativeTitleRequested(const QString& sessionId);
    bool hasNativeTitleRequested(const QString& sessionId) const;

    void cancel(QObject* receiver = nullptr);
    void requestIfDue(QObject* context, const QString& sessionId, int requestSeq);

private:
    void emitInfo(const std::string& msg) const;
    void emitWarn(const std::string& msg) const;
    void emitDebug(const std::string& msg) const;

    HttpRequestRunner* m_runner     = nullptr;
    QNetworkReply*     m_titleReply = nullptr;
    QSet<QString>      m_nativeTitleRequested;
    Callbacks          m_callbacks;
    Poster             m_poster;
};

} // namespace mod::chatbot
