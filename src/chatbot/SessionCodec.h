// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include <QMap>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVector>

#include <nlohmann/json.hpp>

#include "chatbot/SessionData.h"

namespace mod::chatbot {

struct SessionDecodeResult {
    SessionData session;
    bool        sanitized     = false;
    bool        empty         = false;
    bool        restoredEmpty = false;
    int         originalCount = 0;
    int         droppedOrphans = 0;
};

struct SessionStoreLoadResult {
    QMap<QString, SessionData> sessions;
    QString                    activeSessionId;
    QMap<QString, QString>     sessionFiles;
    QSet<QString>              retainedFiles;
    bool                       splitStore       = false;
    bool                       gcBlocked        = false;
    bool                       readFailed       = false;
    bool                       historySanitized = false;
    QStringList                warnings;
    QString                    error;
};

MessageData messageDataFromJson(const nlohmann::json& obj);
bool        sanitizeMessageHistory(MessageData& msg);
bool        normalizeHistoryMessages(QVector<MessageData>& messages, int* droppedOrphans = nullptr);

SessionDecodeResult    decodeSession(const nlohmann::json& sessionObj);
SessionStoreLoadResult loadSessionStore(const QString& path);

} // namespace mod::chatbot
