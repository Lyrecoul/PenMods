// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include "chatbot/SessionData.h"

#include <QByteArray>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVector>

namespace mod::chatbot {

constexpr qint64 kMaxFileContextBytes = 1024 * 1024;
constexpr qint64 kMaxPdfBytes         = 9LL * 1024 * 1024;

QString pdfUnsupportedMessage();

const QStringList& textAttachmentExtensionsList();
bool               isTextAttachmentName(const QString& name);
bool               isPdfName(const QString& name);
bool               isPdfPart(const MessagePart& part);
bool               hasPdf(const QVector<MessagePart>& parts);
bool               isAttachmentExtensionAllowed(const QString& fileName, bool capPdf, bool fileParsingActive);

QString    pdfFileError(const QFileInfo& info, QFile& file);
QByteArray readPdfFile(const QString& path, QString& error);
QString    buildFileContext(const QVector<MessagePart>& parts, QStringList& failedFiles, QStringList& binaryFiles);
QString    convertLegacyFileRefsToMediaParts(const QString& fileRefs);

QVector<MessagePart> parseAttachmentParts(
    const QString& mediaParts,
    bool           capPdf,
    bool           fileParsingActive,
    QString*       error,
    bool*          hasReplacementAttachments = nullptr
);

QSet<QString> referencedAttachmentPaths(const SessionData& session);
QVariantList  attachmentVariants(const QVector<MessagePart>& parts);

void persistInlineImages(
    const QString&        rootPath,
    const QString&        sessionId,
    QVector<MessagePart>& parts,
    QStringList*          warnings = nullptr
);
QVector<MessagePart> persistGeneratedImages(
    const QString&    rootPath,
    const QString&    sessionId,
    const QJsonArray& output,
    QStringList*      warnings = nullptr
);
QVector<MessagePart> persistUserImages(
    const QString&              rootPath,
    const QString&              sessionId,
    const QVector<MessagePart>& parts,
    QStringList*                warnings = nullptr
);

} // namespace mod::chatbot
