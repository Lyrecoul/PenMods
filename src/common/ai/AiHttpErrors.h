// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include <QByteArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>

namespace mod::ai {

inline QString extractJsonErrorMessage(const QByteArray& body) {
    if (body.isEmpty()) return QString();
    const QJsonDocument doc = QJsonDocument::fromJson(body);
    if (!doc.isObject()) return QString();
    const QJsonObject root  = doc.object();
    const QJsonValue  error = root.value(QLatin1String("error"));
    QString           message;
    if (error.isObject()) message = error.toObject().value(QLatin1String("message")).toString();
    else if (error.isString()) message = error.toString();
    if (message.isEmpty()) message = root.value(QLatin1String("message")).toString();
    if (message.isEmpty()) message = root.value(QLatin1String("msg")).toString();
    if (message.isEmpty()) message = root.value(QLatin1String("detail")).toString();
    return message;
}

inline QString extractHttpErrorDetail(const QByteArray& body, int maxLen = 200, bool appendEllipsis = false) {
    if (body.isEmpty()) return QString();
    QString detail = extractJsonErrorMessage(body);
    if (detail.isEmpty()) detail = QString::fromUtf8(body);
    detail = detail.simplified();
    if (detail.isEmpty()) return QString();
    if (maxLen > 0 && detail.size() > maxLen) {
        return appendEllipsis ? (detail.left(maxLen) + QStringLiteral("…")) : detail.left(maxLen);
    }
    return detail;
}

inline bool isRetryableHttpStatus(int httpStatus) {
    return httpStatus == 408 || httpStatus == 429 || httpStatus >= 500;
}

} // namespace mod::ai
