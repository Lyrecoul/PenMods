// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include "chatbot/HttpRequestRunner.h"

#include <QList>
#include <QNetworkReply>
#include <QObject>
#include <QString>
#include <QUrl>

#include <functional>
#include <string>

namespace mod::chatbot {

class BalanceClient {
public:
    // 余额只是展示信息：响应体必须在解析前限长，避免异常网关把整页内容读进内存。
    static constexpr qint64 kMaxBalanceBytes = 16 * 1024;
    static constexpr int    kTimeoutMs       = 10000;

    struct Callbacks {
        std::function<QString()>                currentEndpoint;
        std::function<QString()>                currentApiKey;
        std::function<void()>                   onChanged;
        std::function<void(const std::string&)> logDebug;
    };

    using Fetcher = std::function<QNetworkReply*(
        QObject*                                 context,
        const QUrl&                              url,
        const HttpRequestOptions&                opts,
        std::function<void(const HttpResponse&)> onFinished
    )>;

    explicit BalanceClient(HttpRequestRunner* runner = nullptr);

    void setRunner(HttpRequestRunner* runner) { m_runner = runner; }
    void setCallbacks(Callbacks callbacks) { m_callbacks = std::move(callbacks); }
    void setFetcher(Fetcher fetcher) { m_fetcher = std::move(fetcher); }

    QString text() const { return m_text; }
    bool    loading() const { return m_loading; }
    QString endpoint() const;

    void invalidate(QObject* receiver = nullptr);
    void refresh(QObject* context);
    void onRepliesAborted(const QList<QNetworkReply*>& aborted);

private:
    QString currentEndpoint() const;
    QString currentApiKey() const;
    void    emitChanged() const;

    HttpRequestRunner* m_runner  = nullptr;
    QNetworkReply*     m_reply   = nullptr;
    QString            m_replyKey;
    QString            m_text    = QStringLiteral("未获取到");
    bool               m_loading = false;
    Callbacks          m_callbacks;
    Fetcher            m_fetcher;
};

} // namespace mod::chatbot
