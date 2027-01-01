// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "chatbot/VisionProxyClient.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QUrl>

#include <algorithm>

namespace mod::chatbot {

QVector<MessagePart> stripImageParts(const QVector<MessagePart>& parts) {
    QVector<MessagePart> next = parts;
    next.erase(
        std::remove_if(next.begin(), next.end(), [](const MessagePart& p) { return p.type == QLatin1String("image_url"); }),
        next.end()
    );
    return next;
}

VisionProxyModelSpec parseVisionProxyModel(const nlohmann::json& proxyModel) {
    VisionProxyModelSpec spec;
    if (proxyModel.empty() || !proxyModel.is_object()) return spec;
    if (!proxyModel.contains("endpoint") || !proxyModel["endpoint"].is_string() || !proxyModel.contains("modelId")
        || !proxyModel["modelId"].is_string()
        || (proxyModel.contains("apiKey") && !proxyModel["apiKey"].is_string())) {
        return spec;
    }

    spec.endpoint    = QString::fromStdString(proxyModel.value("endpoint", ""));
    spec.apiKey      = QString::fromStdString(proxyModel.value("apiKey", ""));
    spec.modelId     = QString::fromStdString(proxyModel.value("modelId", ""));
    spec.isAnthropic = spec.endpoint.contains(QLatin1String("/messages"));
    if (proxyModel.contains("temperature") && proxyModel["temperature"].is_number()) {
        spec.hasTemperature = true;
        spec.temperature    = proxyModel["temperature"].get<double>();
    }
    spec.valid = true;
    return spec;
}

QJsonObject buildVisionProxyRequestBody(
    const VisionProxyModelSpec&                       spec,
    const QString&                                    prompt,
    const QVector<MessagePart>&                       parts,
    const std::function<QString(const MessagePart&)>& resolveImageUrl,
    QStringList*                                      warnings
) {
    auto urlFor = [&](const MessagePart& part) { return resolveImageUrl ? resolveImageUrl(part) : part.url; };

    QJsonArray contentArray;
    if (spec.isAnthropic) {
        for (const auto& p : parts) {
            if (p.type != QLatin1String("image_url")) continue;
            QString base64Data = urlFor(p);
            QString mediaType  = QStringLiteral("image/jpeg");
            if (base64Data.startsWith(QLatin1String("data:image/jpeg;base64,"))) {
                base64Data = base64Data.mid(23);
            } else if (base64Data.startsWith(QLatin1String("data:image/png;base64,"))) {
                base64Data = base64Data.mid(22);
                mediaType  = QStringLiteral("image/png");
            } else if (base64Data.startsWith(QLatin1String("data:image/webp;base64,"))) {
                base64Data = base64Data.mid(23);
                mediaType  = QStringLiteral("image/webp");
            } else if (base64Data.startsWith(QLatin1String("data:image/gif;base64,"))) {
                base64Data = base64Data.mid(22);
                mediaType  = QStringLiteral("image/gif");
            } else {
                if (warnings) warnings->append(QStringLiteral("Anthropic 视觉代理仅支持 data URL 图片"));
                continue;
            }
            contentArray.append(QJsonObject{
                {"type",   "image"},
                {"source", QJsonObject{{"type", "base64"}, {"media_type", mediaType}, {"data", base64Data}}},
            });
        }
    } else {
        for (const auto& p : parts) {
            if (p.type != QLatin1String("image_url")) continue;
            const QString imageUrl = urlFor(p);
            if (imageUrl.isEmpty()) continue;
            contentArray.append(QJsonObject{
                {"type",      "image_url"},
                {"image_url", QJsonObject{{"url", imageUrl}}},
            });
        }
    }
    contentArray.append(QJsonObject{
        {"type", "text"},
        {"text", prompt},
    });

    QJsonObject requestBody;
    requestBody[QLatin1String("model")]    = spec.modelId;
    requestBody[QLatin1String("messages")] = QJsonArray{
        QJsonObject{{"role", "user"}, {"content", contentArray}},
    };
    requestBody[QLatin1String("stream")] = false;
    if (spec.isAnthropic) requestBody[QLatin1String("max_tokens")] = 4096;
    if (spec.hasTemperature) requestBody[QLatin1String("temperature")] = spec.temperature;
    return requestBody;
}

QString parseVisionProxyResponse(const HttpResponse& resp, bool isAnthropic, QString* outFailureReason) {
    if (outFailureReason) outFailureReason->clear();
    if (resp.error != QNetworkReply::NoError) {
        if (outFailureReason) *outFailureReason = resp.timedOut ? QStringLiteral("请求超时") : resp.errorString;
        return {};
    }

    QJsonParseError     parseError;
    const QJsonDocument responseDoc = QJsonDocument::fromJson(resp.body, &parseError);
    if (parseError.error != QJsonParseError::NoError || !responseDoc.isObject()) {
        if (outFailureReason) *outFailureReason = QStringLiteral("响应不是有效的 JSON");
        return {};
    }

    const QJsonObject responseJson = responseDoc.object();
    if (responseJson[QLatin1String("error")].isObject()) {
        if (outFailureReason)
            *outFailureReason =
                responseJson[QLatin1String("error")].toObject()[QLatin1String("message")].toString(
                    QStringLiteral("服务返回错误")
                );
        return {};
    }

    QString description;
    if (isAnthropic) {
        const QJsonArray content = responseJson[QLatin1String("content")].toArray();
        for (const auto& item : content) {
            const QJsonObject block = item.toObject();
            if (block[QLatin1String("type")].toString() == QLatin1String("text"))
                description += block[QLatin1String("text")].toString();
        }
        if (description.isEmpty() && outFailureReason) *outFailureReason = QStringLiteral("响应中没有文本内容");
        return description;
    }

    const QJsonArray choices = responseJson[QLatin1String("choices")].toArray();
    if (choices.isEmpty()) {
        if (outFailureReason) *outFailureReason = QStringLiteral("响应中没有 choices");
        return {};
    }
    const QJsonValue content =
        choices.first().toObject()[QLatin1String("message")].toObject()[QLatin1String("content")];
    if (content.isString()) {
        description = content.toString();
    } else if (content.isArray()) {
        for (const auto& item : content.toArray()) {
            const QJsonObject block = item.toObject();
            if (block[QLatin1String("type")].toString() == QLatin1String("text"))
                description += block[QLatin1String("text")].toString();
        }
    }
    if (description.isEmpty() && outFailureReason) *outFailureReason = QStringLiteral("响应中没有文本内容");
    return description;
}

QString formatVisionProxyEffectiveMessage(const QString& userMessage, const QString& description, bool ok) {
    if (ok) return QStringLiteral("[图片描述]\n") + description + QStringLiteral("\n\n[用户消息]\n") + userMessage;
    return QStringLiteral("[图片分析失败]\n") + userMessage;
}

VisionProxyClient::VisionProxyClient(HttpRequestRunner* runner) : m_runner(runner) {}

void VisionProxyClient::analyze(
    QObject*                                          context,
    const std::string&                                proxyId,
    const nlohmann::json*                             proxyModel,
    const QString&                                    prompt,
    const QString&                                    message,
    const QVector<MessagePart>&                       parts,
    const QString&                                    sessionId,
    int                                               requestSeq,
    const std::function<QString(const MessagePart&)>& resolveImageUrl
) {
    const VisionProxyModelSpec spec = proxyModel ? parseVisionProxyModel(*proxyModel) : VisionProxyModelSpec{};
    if (!spec.valid || !m_runner) {
        if (m_callbacks.logWarn) m_callbacks.logWarn("代理视觉模型未找到: " + proxyId);
        if (m_callbacks.onToast) m_callbacks.onToast(QStringLiteral("视觉代理模型配置无效，已仅发送文字"));
        if (m_callbacks.onCompleted) m_callbacks.onCompleted(QString());
        if (m_callbacks.onFinish) {
            m_callbacks.onFinish(
                message,
                stripImageParts(parts),
                formatVisionProxyEffectiveMessage(message, QString(), false),
                sessionId,
                parts
            );
        }
        return;
    }

    QStringList       warnings;
    const QJsonObject requestBody = buildVisionProxyRequestBody(spec, prompt, parts, resolveImageUrl, &warnings);
    for (const auto& w : warnings) {
        if (m_callbacks.logWarn) m_callbacks.logWarn(w.toStdString());
    }

    const QByteArray   data = QJsonDocument(requestBody).toJson(QJsonDocument::Compact);
    HttpRequestOptions opts;
    opts.contentType = QStringLiteral("application/json");
    opts.timeoutMs   = 30000;
    opts.maxBytes    = 2 * 1024 * 1024;
    if (spec.isAnthropic) opts.anthropicApiKey = spec.apiKey.toUtf8();
    else if (!spec.apiKey.isEmpty()) opts.bearerToken = spec.apiKey.toUtf8();

    if (m_callbacks.logInfo) {
        m_callbacks.logInfo(
            "调用视觉代理模型 " + proxyId + " (" + (spec.isAnthropic ? "Anthropic " : "OpenAI ")
            + spec.endpoint.toStdString() + "): " + prompt.left(30).toStdString()
        );
    }

    m_runner->post(
        context,
        QUrl(spec.endpoint),
        data,
        opts,
        [this, requestSeq, sessionId, message, parts, isAnthropic = spec.isAnthropic](const HttpResponse& resp) {
            if (m_callbacks.isCurrent && !m_callbacks.isCurrent(requestSeq)) return;

            QString failureReason;
            QString description = parseVisionProxyResponse(resp, isAnthropic, &failureReason);

            QString effectiveMessage;
            if (failureReason.isEmpty()) {
                description      = description.trimmed();
                effectiveMessage = formatVisionProxyEffectiveMessage(message, description, true);
                if (m_callbacks.logInfo)
                    m_callbacks.logInfo("视觉代理模型返回 " + std::to_string(description.length()) + " 个字符");
                if (m_callbacks.onCompleted) m_callbacks.onCompleted(description);
            } else {
                if (m_callbacks.logWarn)
                    m_callbacks.logWarn("视觉代理模型调用失败: " + failureReason.toStdString());
                if (m_callbacks.onToast) m_callbacks.onToast(QStringLiteral("视觉代理模型调用失败，已仅发送文字"));
                effectiveMessage = formatVisionProxyEffectiveMessage(message, QString(), false);
                if (m_callbacks.onCompleted) m_callbacks.onCompleted(QString());
            }

            if (m_callbacks.onFinish)
                m_callbacks.onFinish(message, stripImageParts(parts), effectiveMessage, sessionId, parts);
        }
    );
}

} // namespace mod::chatbot
