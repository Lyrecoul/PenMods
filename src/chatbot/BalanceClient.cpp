// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "chatbot/BalanceClient.h"

#include "chatbot/UsageTracker.h"

namespace mod::chatbot {

namespace {

QString unavailableBalanceText() { return QStringLiteral("未获取到"); }

} // namespace

BalanceClient::BalanceClient(HttpRequestRunner* runner) : m_runner(runner) {}

QString BalanceClient::currentEndpoint() const {
    return m_callbacks.currentEndpoint ? m_callbacks.currentEndpoint() : QString();
}

QString BalanceClient::currentApiKey() const {
    return m_callbacks.currentApiKey ? m_callbacks.currentApiKey() : QString();
}

void BalanceClient::emitChanged() const {
    if (m_callbacks.onChanged) m_callbacks.onChanged();
}

QString BalanceClient::endpoint() const { return deriveBalanceEndpoint(currentEndpoint()); }

void BalanceClient::invalidate(QObject* receiver) {
    bool changed = false;
    if (m_reply) {
        QNetworkReply* reply = m_reply;
        m_reply              = nullptr;
        if (m_runner) m_runner->cancel(reply, receiver);
        changed = true;
    }
    m_replyKey.clear();
    if (m_loading) {
        m_loading = false;
        changed   = true;
    }
    if (m_text != unavailableBalanceText()) {
        m_text  = unavailableBalanceText();
        changed = true;
    }
    if (changed) emitChanged();
}

void BalanceClient::onRepliesAborted(const QList<QNetworkReply*>& aborted) {
    if (m_reply && aborted.contains(m_reply)) {
        m_reply = nullptr;
        m_replyKey.clear();
        m_loading = false;
        emitChanged();
    }
}

void BalanceClient::refresh(QObject* context) {
    const QString url = endpoint();
    const QString key = currentApiKey();
    if (url.isEmpty() || key.isEmpty()) {
        invalidate(context);
        return;
    }

    const QString account = url + QLatin1Char('\n') + key;
    if (m_reply) {
        if (m_replyKey == account) return; // 同一账号已有一次查询在途
        // 账号切换后旧查询的结果不能发布，也不能挡住新账号的刷新。
        invalidate(context);
    }

    HttpRequestOptions opts;
    opts.bearerToken    = key.toUtf8();
    opts.acceptJson     = true;
    opts.redirectPolicy = QNetworkRequest::NoLessSafeRedirectPolicy;
    opts.timeoutMs      = kTimeoutMs;
    opts.maxBytes       = kMaxBalanceBytes;
    opts.auxiliary      = true;

    auto onFinished = [this, url, key](const HttpResponse& resp) {
        m_reply = nullptr;
        m_replyKey.clear();
        m_loading              = false;
        const bool sameAccount = url == endpoint() && key == currentApiKey();
        const auto validity    = evaluateReplyValidity({
            true,
            false,
            false,
            0,
            0,
            false,
            QString(),
            QString(),
            resp.timedOut,
            resp.tooLarge,
            resp.error == QNetworkReply::NoError,
        });
        const bool    ok   = sameAccount && validity == ReplyValidity::Valid;
        const QString text = ok ? formatBalanceResponse(resp.body) : QString();
        if (!sameAccount) {
            // 请求期间账号已切换：丢弃旧结果，展示值保持“未获取到”。
            m_text = unavailableBalanceText();
            emitChanged();
            return;
        }
        // 失败静默：界面显示“未获取到”，日志最多留一条 debug（不含密钥/响应体）。
        if (!ok && m_callbacks.logDebug) {
            m_callbacks.logDebug(
                std::string("余额查询失败: ") + (resp.tooLarge ? "响应体超过上限" : resp.errorString.toStdString())
            );
        }
        m_text = text.isEmpty() ? unavailableBalanceText() : text;
        emitChanged();
    };

    m_loading = true;
    emitChanged();
    m_replyKey = account;
    if (m_fetcher) {
        m_reply = m_fetcher(context, QUrl(url), opts, std::move(onFinished));
    } else if (m_runner) {
        m_reply = m_runner->get(context, QUrl(url), opts, std::move(onFinished));
    } else {
        m_reply = nullptr;
        m_replyKey.clear();
        m_loading = false;
        emitChanged();
    }
}

} // namespace mod::chatbot
