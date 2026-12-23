// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "chatbot/HttpRequestRunner.h"

#include <QHttpMultiPart>
#include <QTimer>

#include <memory>

namespace mod::chatbot {

ReplyValidity evaluateReplyValidity(const ReplyValidityInput& input) {
    if (!input.tracked) return ReplyValidity::Untracked;
    if (input.cancelled) return ReplyValidity::Cancelled;
    if (input.checkSeq && input.expectedSeq != input.currentSeq) return ReplyValidity::StaleSeq;
    if (input.checkSession && input.expectedSession != input.currentSession) return ReplyValidity::SessionChanged;
    if (input.timedOut) return ReplyValidity::TimedOut;
    if (input.tooLarge) return ReplyValidity::TooLarge;
    if (!input.networkOk) return ReplyValidity::NetworkError;
    return ReplyValidity::Valid;
}

HttpRequestRunner::HttpRequestRunner(QNetworkAccessManager* manager) : m_manager(manager) {}

QNetworkRequest HttpRequestRunner::buildRequest(const QUrl& url, const HttpRequestOptions& opts) {
    QNetworkRequest request(url);
    if (!opts.contentType.isEmpty()) request.setHeader(QNetworkRequest::ContentTypeHeader, opts.contentType);
    if (!opts.anthropicApiKey.isEmpty()) {
        request.setRawHeader("x-api-key", opts.anthropicApiKey);
        request.setRawHeader("anthropic-version", "2023-06-01");
    } else if (!opts.bearerToken.isEmpty()) {
        request.setRawHeader("Authorization", "Bearer " + opts.bearerToken);
    }
    if (opts.acceptJson) request.setRawHeader("Accept", "application/json");
    request.setRawHeader("User-Agent", "PenMods ChatBot/1.0");
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, opts.redirectPolicy);
    return request;
}

QNetworkReply* HttpRequestRunner::get(
    QObject*                                 context,
    const QUrl&                              url,
    const HttpRequestOptions&                opts,
    std::function<void(const HttpResponse&)> onFinished
) {
    if (!m_manager) return nullptr;
    QNetworkReply* reply = m_manager->get(buildRequest(url, opts));
    attach(context, reply, opts, std::move(onFinished));
    return reply;
}

QNetworkReply* HttpRequestRunner::post(
    QObject*                                 context,
    const QUrl&                              url,
    const QByteArray&                        body,
    const HttpRequestOptions&                opts,
    std::function<void(const HttpResponse&)> onFinished
) {
    if (!m_manager) return nullptr;
    QNetworkReply* reply = m_manager->post(buildRequest(url, opts), body);
    attach(context, reply, opts, std::move(onFinished));
    return reply;
}

QNetworkReply* HttpRequestRunner::postMultipart(
    QObject*                                 context,
    const QUrl&                              url,
    QHttpMultiPart*                          multipart,
    const HttpRequestOptions&                opts,
    std::function<void(const HttpResponse&)> onFinished
) {
    if (!m_manager) return nullptr;
    QNetworkReply* reply = m_manager->post(buildRequest(url, opts), multipart);
    if (multipart) multipart->setParent(reply);
    attach(context, reply, opts, std::move(onFinished));
    return reply;
}

void HttpRequestRunner::track(QNetworkReply* reply, bool auxiliary) {
    if (!reply) return;
    if (!m_activeReplies.contains(reply)) m_activeReplies.append(reply);
    if (auxiliary) m_auxiliaryReplies.insert(reply);
    else m_auxiliaryReplies.remove(reply);
}

bool HttpRequestRunner::untrack(QNetworkReply* reply) {
    if (!reply) return false;
    m_auxiliaryReplies.remove(reply);
    return m_activeReplies.removeOne(reply);
}

bool HttpRequestRunner::cancel(QNetworkReply* reply, QObject* receiver) {
    if (!reply) return false;
    const bool wasTracked = untrack(reply);
    if (receiver) reply->disconnect(receiver);
    else reply->disconnect();
    if (!reply->isFinished()) reply->abort();
    reply->deleteLater();
    return wasTracked;
}

QList<QNetworkReply*> HttpRequestRunner::abortAll(QObject* receiver) {
    const QList<QNetworkReply*> replies = m_activeReplies;
    m_activeReplies.clear();
    m_auxiliaryReplies.clear();
    for (QNetworkReply* reply : replies) {
        if (!reply) continue;
        if (receiver) reply->disconnect(receiver);
        else reply->disconnect();
        if (!reply->isFinished()) reply->abort();
        reply->deleteLater();
    }
    return replies;
}

void HttpRequestRunner::attach(
    QObject*                                 context,
    QNetworkReply*                           reply,
    const HttpRequestOptions&                opts,
    std::function<void(const HttpResponse&)> onFinished
) {
    track(reply, opts.auxiliary);

    auto timedOut = std::make_shared<bool>(false);
    auto tooLarge = std::make_shared<bool>(false);
    auto buffer   = std::make_shared<QByteArray>();

    if (opts.maxBytes > 0) {
        const qint64 limit = opts.maxBytes;
        reply->setReadBufferSize(limit + 1);
        QObject::connect(reply, &QNetworkReply::readyRead, context, [reply, limit, tooLarge, buffer] {
            if (buffer->size() + reply->bytesAvailable() > limit) {
                *tooLarge = true;
                reply->abort();
                return;
            }
            *buffer += reply->readAll();
        });
    }

    if (opts.timeoutMs > 0) {
        QTimer::singleShot(opts.timeoutMs, reply, [reply, timedOut] {
            if (!reply->isFinished()) {
                *timedOut = true;
                reply->abort();
            }
        });
    }

    QObject::connect(
        reply,
        &QNetworkReply::finished,
        context,
        [this, reply, opts, timedOut, tooLarge, buffer, onFinished = std::move(onFinished)] {
            if (!untrack(reply)) {
                reply->deleteLater();
                return;
            }
            HttpResponse resp;
            resp.error       = reply->error();
            resp.httpStatus  = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            resp.errorString = reply->errorString();
            resp.timedOut    = *timedOut;
            resp.tooLarge    = *tooLarge;
            if (opts.maxBytes > 0) {
                if (buffer->size() + reply->bytesAvailable() > opts.maxBytes) {
                    resp.tooLarge = true;
                } else {
                    *buffer += reply->readAll();
                    resp.body = *buffer;
                }
            } else {
                resp.body = reply->readAll();
            }
            reply->deleteLater();
            if (onFinished) onFinished(resp);
        }
    );
}

} // namespace mod::chatbot
