// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include "chatbot/HttpRequestRunner.h"
#include "chatbot/SessionData.h"

#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVector>

#include <functional>
#include <string>

#include <nlohmann/json.hpp>

namespace mod::chatbot {

struct VisionProxyModelSpec {
    bool    valid          = false;
    QString endpoint;
    QString apiKey;
    QString modelId;
    bool    isAnthropic    = false;
    bool    hasTemperature = false;
    double  temperature    = 0.0;
};

// Pure helpers (host-testable without network).
QVector<MessagePart> stripImageParts(const QVector<MessagePart>& parts);
VisionProxyModelSpec parseVisionProxyModel(const nlohmann::json& proxyModel);
QJsonObject          buildVisionProxyRequestBody(
             const VisionProxyModelSpec&                       spec,
             const QString&                                    prompt,
             const QVector<MessagePart>&                       parts,
             const std::function<QString(const MessagePart&)>& resolveImageUrl,
             QStringList*                                      warnings = nullptr
         );
QString parseVisionProxyResponse(const HttpResponse& resp, bool isAnthropic, QString* outFailureReason);
QString formatVisionProxyEffectiveMessage(const QString& userMessage, const QString& description, bool ok);

class VisionProxyClient {
public:
    struct Callbacks {
        std::function<bool(int requestSeq)>       isCurrent;
        std::function<void(const QString& toast)> onToast;
        std::function<void(const QString& description)> onCompleted;
        std::function<void(
            const QString&              message,
            const QVector<MessagePart>& nextParts,
            const QString&              effectiveMessage,
            const QString&              sessionId,
            const QVector<MessagePart>& localOnlyParts
        )>
                                                onFinish;
        std::function<void(const std::string&)> logInfo;
        std::function<void(const std::string&)> logWarn;
    };

    explicit VisionProxyClient(HttpRequestRunner* runner = nullptr);

    void setRunner(HttpRequestRunner* runner) { m_runner = runner; }
    void setCallbacks(Callbacks callbacks) { m_callbacks = std::move(callbacks); }

    void analyze(
        QObject*                                          context,
        const std::string&                                proxyId,
        const nlohmann::json*                             proxyModel,
        const QString&                                    prompt,
        const QString&                                    message,
        const QVector<MessagePart>&                       parts,
        const QString&                                    sessionId,
        int                                               requestSeq,
        const std::function<QString(const MessagePart&)>& resolveImageUrl = {}
    );

private:
    HttpRequestRunner* m_runner = nullptr;
    Callbacks          m_callbacks;
};

} // namespace mod::chatbot
