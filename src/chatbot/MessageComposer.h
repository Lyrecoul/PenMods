// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include "chatbot/SessionData.h"

#include <QString>
#include <QStringList>
#include <QVector>

namespace mod::chatbot {

struct OutgoingMediaOptions {
    bool capPdf            = false;
    bool fileParsingActive = false;
    bool capAudio          = false;
    bool usesResponsesApi  = false;
    bool capVision         = false;
    bool hasVisionProxy    = false;
};

struct OutgoingMediaPrep {
    bool                 ok                          = false;
    QString              error;
    QVector<MessagePart> parts;
    bool                 delegateToVisionProxy       = false;
    int                  droppedAudioCount           = 0;
    bool                 strippedImagesWithoutVision = false;
    QStringList          binaryFiles;
    QStringList          failedFiles;
};

OutgoingMediaPrep prepareOutgoingMedia(const QString& mediaPartsJson, const OutgoingMediaOptions& opts);

struct ComposedSendResult {
    bool        ok = false;
    QString     error;
    QString     requestText;
    MessageData userMessage;
    QStringList imageWarnings;
};

ComposedSendResult composeSentUserMessage(
    const QString&              message,
    const QVector<MessagePart>& parts,
    const QString&              effectiveMessage,
    const QVector<MessagePart>& localOnlyParts,
    const QString&              attachmentRoot,
    const QString&              sessionId,
    bool                        capPdf
);

struct ComposedEditResult {
    bool        ok = false;
    QString     error;
    MessageData updatedMessage;
    QStringList binaryFiles;
    QStringList failedFiles;
    QStringList imageWarnings;
};

ComposedEditResult composeEditedUserMessage(
    const MessageData&          existing,
    const QString&              newContent,
    const QVector<MessagePart>& editedParts,
    bool                        fullReplace,
    const QString&              attachmentRoot,
    const QString&              sessionId,
    bool                        capPdf,
    bool                        capAudio,
    bool                        usesResponsesApi
);

} // namespace mod::chatbot
