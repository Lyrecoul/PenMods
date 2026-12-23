// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include <QByteArray>
#include <QList>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QObject>
#include <QSet>
#include <QString>
#include <QUrl>

#include <functional>

class QHttpMultiPart;

namespace mod::chatbot {

struct ReplyValidityInput {
    bool    tracked        = true;
    bool    cancelled      = false;
    bool    checkSeq       = false;
    int     expectedSeq    = 0;
    int     currentSeq     = 0;
    bool    checkSession   = false;
    QString expectedSession;
    QString currentSession;
    bool    timedOut       = false;
    bool    tooLarge       = false;
    bool    networkOk      = true;
};

enum class ReplyValidity {
    Valid,
    Untracked,
    Cancelled,
    StaleSeq,
    SessionChanged,
    TimedOut,
    TooLarge,
    NetworkError,
};

// Pure decision helper for whether an incoming reply may still be applied.
ReplyValidity evaluateReplyValidity(const ReplyValidityInput& input);

struct HttpRequestOptions {
    QNetworkRequest::RedirectPolicy redirectPolicy = QNetworkRequest::NoLessSafeRedirectPolicy;
    int                             timeoutMs      = 0;     // 0 = no explicit timer
    qint64                          maxBytes       = 0;     // 0 = unlimited
    bool                            auxiliary      = false; // excluded from hasForegroundReplies()
    QString                         contentType;            // optional Content-Type header
    QByteArray                      bearerToken;            // optional Authorization: Bearer <token>
    QByteArray                      anthropicApiKey;        // optional x-api-key + anthropic-version: 2023-06-01
    bool                            acceptJson     = false; // optional Accept: application/json
};

struct HttpResponse {
    QNetworkReply::NetworkError error      = QNetworkReply::NoError;
    int                         httpStatus = 0;
    QString                     errorString;
    QByteArray                  body;
    bool                        timedOut = false;
    bool                        tooLarge = false;
};

// Centralizes request header construction, active-reply tracking, optional
// timeout and byte-limit guards, and single-shot removeOne + deleteLater cleanup.
class HttpRequestRunner {
public:
    explicit HttpRequestRunner(QNetworkAccessManager* manager = nullptr);

    void setManager(QNetworkAccessManager* manager) { m_manager = manager; }

    static QNetworkRequest buildRequest(const QUrl& url, const HttpRequestOptions& opts);

    QNetworkReply* get(
        QObject*                                 context,
        const QUrl&                              url,
        const HttpRequestOptions&                opts,
        std::function<void(const HttpResponse&)> onFinished
    );

    QNetworkReply* post(
        QObject*                                 context,
        const QUrl&                              url,
        const QByteArray&                        body,
        const HttpRequestOptions&                opts,
        std::function<void(const HttpResponse&)> onFinished
    );

    QNetworkReply* postMultipart(
        QObject*                                 context,
        const QUrl&                              url,
        QHttpMultiPart*                          multipart,
        const HttpRequestOptions&                opts,
        std::function<void(const HttpResponse&)> onFinished
    );

    // Track an externally-started reply (e.g. streaming sendApiRequest).
    void track(QNetworkReply* reply, bool auxiliary = false);
    // Remove a reply from tracking without aborting or deleting it.
    bool untrack(QNetworkReply* reply);
    // Untrack, disconnect, abort (if unfinished), and deleteLater a single reply.
    bool cancel(QNetworkReply* reply, QObject* receiver = nullptr);
    // Untrack, disconnect, abort, and deleteLater all active replies.
    QList<QNetworkReply*> abortAll(QObject* receiver = nullptr);

    bool hasActive(QNetworkReply* reply) const { return reply && m_activeReplies.contains(reply); }
    bool hasForegroundReplies() const { return m_activeReplies.size() > m_auxiliaryReplies.size(); }
    int  activeCount() const { return m_activeReplies.size(); }

private:
    void attach(
        QObject*                                 context,
        QNetworkReply*                           reply,
        const HttpRequestOptions&                opts,
        std::function<void(const HttpResponse&)> onFinished
    );

    QNetworkAccessManager* m_manager = nullptr;
    QList<QNetworkReply*>  m_activeReplies;
    QSet<QNetworkReply*>   m_auxiliaryReplies;
};

} // namespace mod::chatbot
