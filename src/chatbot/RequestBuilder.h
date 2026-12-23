// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include "chatbot/ContextBudget.h"
#include "chatbot/SessionData.h"
#include "chatbot/ToolRegistry.h"

#include <QByteArray>
#include <QDate>
#include <QJsonArray>
#include <QJsonObject>
#include <QNetworkReply>
#include <QString>
#include <QStringList>
#include <QUrl>
#include <QVector>

#include <functional>

namespace mod::chatbot {

enum class PdfTransport { Unsupported, Inline, DeepSeek };

struct PdfTransportOptions {
    QString apiEndpoint;
    QString model;
    bool    usesResponsesApi = false;
    bool    deepseekAdapter  = false;
    bool    capFileParsing   = false;
    bool    capPdf           = false;
    bool    capVision        = false;
};

// Endpoint / DeepSeek / PDF pure helpers
bool         isOfficialHttps(const QUrl& endpoint, const QString& host);
bool         isDeepSeekAdapterActive(bool deepseekAdapterFlag, const QString& apiEndpoint);
PdfTransport selectPdfTransport(const PdfTransportOptions& opts);
QString      stripInlineCitationMarkers(const QString& text);
QString      buildLatestReminderContent(const QDate& date = QDate::currentDate());
bool         isPlaceholderSessionTitle(const QString& title);

// Message-to-wire serialization & history assembly
struct MessageSerializeOptions {
    bool                                              capVision = false;
    bool                                              capAudio  = false;
    std::function<QString(const MessagePart&)>        resolveImageUrl;
};

QJsonObject serializeMessageToJson(const MessageData& msg, const MessageSerializeOptions& opts);
QJsonArray  buildApiMessages(
     const QVector<MessageData>&    history,
     const QString&                 systemPrompt,
     const MessageSerializeOptions& opts,
     const QString&                 userText,
     const QVector<MessagePart>&    userParts = {}
 );
QJsonArray buildApiMessagesFromHistory(
    const QVector<MessageData>&    history,
    const QString&                 systemPrompt,
    const MessageSerializeOptions& opts
);

// Wire conversion & chat request builder
QJsonArray messagesToResponsesInput(const QJsonArray& messages);

struct ChatRequestOptions {
    QString             model;
    double              temperature        = 0.7;
    bool                isStreaming        = true;
    bool                usesResponsesApi   = false;
    bool                capReasoning       = false;
    QString             reasoningEffort;
    bool                deepseekAdapter    = false;
    bool                capMetaMarker      = false;
    bool                requestNativeTitle = false;
    bool                hasPdf             = false;
    bool                toolsEnabled       = true;
    QJsonObject         extraParams;
    bool                injectTools        = false;
    ToolRegistryOptions toolOptions;
    QDate               reminderDate; // invalid => QDate::currentDate()
};

struct ChatRequestBuildResult {
    bool        ok                         = false;
    QJsonObject body;
    QString     error;
    int         sanitizeRepairs            = 0;
    QStringList sanitizeIssues;
    bool        metaMarkerRouteUnsupported = false;
    bool        metaMarkerMissingUser      = false;
    bool        metaMarkerInjected         = false;
    int         metaMarkerInsertAt         = -1;
    int         metaMarkerTotalBefore      = 0;
    QString     metaMarkerContent;
    QString     metaMarkerNextRole;
};

ChatRequestBuildResult buildChatRequest(const ChatRequestOptions& opts, const QJsonArray& rawMessages);
QString                buildRequestFacts(
                   const QJsonObject& requestBody,
                   const QString&     model,
                   bool               usesResponsesApi,
                   qint64             payloadBytes,
                   int                sanitizeRepairs
               );

// Context summary request & response helpers
struct ContextSummaryBuildResult {
    bool        ok                 = false;
    bool        replayUsed         = false;
    bool        skippedServerTools = false;
    int         skippedToolsCount  = 0;
    qint64      prefixTokens       = 0;
    QJsonObject body;
};

ContextSummaryBuildResult buildContextSummaryReplayRequest(
    const QJsonObject&       mainBody,
    const ContextCompaction& plan,
    bool                     responses,
    int                      maxTokens
);

bool buildContextSummaryChunkRequest(
    const QJsonObject& mainBody,
    const QString&     previousSummary,
    const QString&     chunk,
    int                outputTokens,
    bool               responses,
    int                maxTokens,
    QJsonObject*       outBody
);

QString extractContextSummaryText(const QJsonObject& response, bool responses);

// Auto-title helpers
QString     buildAutoTitlePrompt(const QVector<MessageData>& messages);
QJsonObject buildAutoTitleRequestBody(
    const QString&     modelId,
    const QJsonObject& extraParams,
    const QString&     prompt,
    bool               responses,
    bool               anthropic
);
QString extractAutoTitleResponse(const QByteArray& body, bool responses, bool anthropic);

// HTTP error formatter
QString formatApiHttpError(
    int                         httpStatus,
    QNetworkReply::NetworkError netError,
    const QString&              netErrorString,
    const QByteArray&           responseBody,
    int                         sanitizeRepairs,
    QString*                    outDetailMsg = nullptr
);

} // namespace mod::chatbot
