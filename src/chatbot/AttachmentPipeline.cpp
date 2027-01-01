// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "chatbot/AttachmentPipeline.h"

#include "chatbot/AttachmentManager.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <QMimeDatabase>
#include <QTextCodec>
#include <QUrl>
#include <QVariantMap>

#include <algorithm>

namespace mod::chatbot {

QString pdfUnsupportedMessage() {
    return QStringLiteral("当前模型不支持 PDF 附件，请切换到支持 PDF 的模型或移除附件");
}

const QStringList& textAttachmentExtensionsList() {
    static const QStringList kExtensions = {
        QStringLiteral("txt"),  QStringLiteral("md"),   QStringLiteral("markdown"), QStringLiteral("json"),
        QStringLiteral("py"),   QStringLiteral("js"),   QStringLiteral("ts"),       QStringLiteral("qml"),
        QStringLiteral("cpp"),  QStringLiteral("h"),    QStringLiteral("c"),        QStringLiteral("java"),
        QStringLiteral("html"), QStringLiteral("htm"),  QStringLiteral("css"),      QStringLiteral("xml"),
        QStringLiteral("yaml"), QStringLiteral("yml"),  QStringLiteral("ini"),      QStringLiteral("log"),
        QStringLiteral("csv"),
    };
    return kExtensions;
}

bool isTextAttachmentName(const QString& name) {
    const QString suffix = QFileInfo(name).suffix().toLower();
    return !suffix.isEmpty() && textAttachmentExtensionsList().contains(suffix);
}

bool isPdfName(const QString& name) {
    return QFileInfo(name).suffix().compare(QLatin1String("pdf"), Qt::CaseInsensitive) == 0;
}

bool isPdfPart(const MessagePart& part) {
    return part.type == QLatin1String("file") && part.mimeType == QLatin1String("application/pdf");
}

bool hasPdf(const QVector<MessagePart>& parts) { return std::any_of(parts.cbegin(), parts.cend(), isPdfPart); }

bool isAttachmentExtensionAllowed(const QString& fileName, bool capPdf, bool fileParsingActive) {
    if (isPdfName(fileName)) return capPdf;
    return fileParsingActive || isTextAttachmentName(fileName);
}

QString pdfFileError(const QFileInfo& info, QFile& file) {
    if (!info.isAbsolute() || !info.isFile() || !info.isReadable() || !file.open(QIODevice::ReadOnly))
        return QStringLiteral("PDF 附件不可读：%1").arg(info.fileName());
    if (file.size() > kMaxPdfBytes) return QStringLiteral("PDF 附件过大（上限 9 MiB）：%1").arg(info.fileName());
    if (!file.peek(1024).contains("%PDF-")) return QStringLiteral("无效的 PDF 附件：%1").arg(info.fileName());
    return {};
}

QByteArray readPdfFile(const QString& path, QString& error) {
    QFile           file(path);
    const QFileInfo info(path);
    error = pdfFileError(info, file);
    if (!error.isEmpty()) return {};
    const QByteArray bytes = file.read(kMaxPdfBytes + 1);
    if (file.error() == QFile::NoError && bytes.size() == file.size() && bytes.size() <= kMaxPdfBytes) return bytes;
    error = QStringLiteral("PDF 附件读取失败或超过 9 MiB：%1").arg(info.fileName());
    return {};
}

QString buildFileContext(const QVector<MessagePart>& parts, QStringList& failedFiles, QStringList& binaryFiles) {
    QString     context;
    qint64      totalBytes = 0;
    QTextCodec* utf8       = QTextCodec::codecForName("UTF-8");
    for (const auto& part : parts) {
        if (part.type != QLatin1String("file") || isPdfPart(part)) continue;

        const QFileInfo info(part.localPath);
        if (!info.isAbsolute() || !info.isFile() || !info.isReadable() || info.size() > kMaxFileContextBytes
            || totalBytes + info.size() > kMaxFileContextBytes) {
            failedFiles.append(part.name.isEmpty() ? info.fileName() : part.name);
            continue;
        }

        QFile file(info.absoluteFilePath());
        if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
            failedFiles.append(part.name.isEmpty() ? info.fileName() : part.name);
            continue;
        }
        const QByteArray data = file.read(kMaxFileContextBytes + 1);
        if (file.error() != QFile::NoError || data.size() > kMaxFileContextBytes
            || totalBytes + data.size() > kMaxFileContextBytes) {
            failedFiles.append(part.name.isEmpty() ? info.fileName() : part.name);
            continue;
        }
        QTextCodec::ConverterState state;
        const QString              text = utf8->toUnicode(data.constData(), data.size(), &state);
        if (data.contains('\0') || data.left(1024).contains("%PDF-") || state.invalidChars || state.remainingChars) {
            binaryFiles.append(part.name.isEmpty() ? info.fileName() : part.name);
            continue;
        }
        totalBytes += data.size();
        context += QStringLiteral("---\n## 文件: %1\n```%2\n%3\n```\n\n")
                       .arg(info.absoluteFilePath(), part.language, text);
    }
    return context.isEmpty() ? QString() : QStringLiteral("用户引用了以下文件作为上下文：\n\n") + context;
}

QString convertLegacyFileRefsToMediaParts(const QString& fileRefs) {
    if (fileRefs.isEmpty()) return {};
    const QJsonDocument doc = QJsonDocument::fromJson(fileRefs.toUtf8());
    if (!doc.isArray() || doc.array().isEmpty()) return {};

    QJsonArray attachmentParts;
    for (const auto& fileVal : doc.array()) {
        auto       file = fileVal.toObject();
        const auto path = file.take(QLatin1String("path"));
        file[QLatin1String("type")]      = QStringLiteral("file");
        file[QLatin1String("localPath")] = path;
        attachmentParts.append(file);
    }
    return QString::fromUtf8(QJsonDocument(attachmentParts).toJson(QJsonDocument::Compact));
}

QVector<MessagePart> parseAttachmentParts(
    const QString& mediaParts,
    bool           capPdf,
    bool           fileParsingActive,
    QString*       error,
    bool*          hasReplacementAttachments
) {
    QVector<MessagePart> parts;
    if (error) error->clear();
    if (hasReplacementAttachments) *hasReplacementAttachments = false;

    const QString trimmed = mediaParts.trimmed();
    if (trimmed.isEmpty() || trimmed == QLatin1String("[]")) return parts;
    if (trimmed.size() > AttachmentManager::kMaxMediaJsonBytes) {
        if (error) *error = QStringLiteral("媒体附件总大小超出上限（12 MiB），请减少附件后再试");
        return {};
    }

    QJsonParseError     parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(trimmed.toUtf8(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isArray()) {
        if (error) *error = QStringLiteral("附件数据格式错误");
        return {};
    }

    qint64        mediaDataChars = 0;
    QSet<QString> seenPaths;
    QStringList   unsupportedNames;

    for (const auto& val : doc.array()) {
        const QJsonObject obj  = val.toObject();
        const QString     type = obj[QLatin1String("type")].toString();

        if (type == QLatin1String("image_url")) {
            MessagePart part;
            part.type      = QStringLiteral("image_url");
            part.url       = obj[QLatin1String("url")].toString();
            part.localPath = obj[QLatin1String("localPath")].toString();
            part.name      = obj[QLatin1String("name")].toString();
            part.mimeType  = obj[QLatin1String("mimeType")].toString();

            if (part.url.startsWith(QLatin1String("data:"), Qt::CaseInsensitive)) {
                const int     separator = part.url.indexOf(QLatin1Char(','));
                const QString header    = separator > 5 ? part.url.mid(5, separator - 5) : QString();
                const QString mime      = header.section(QLatin1Char(';'), 0, 0).toLower();
                if (mime != QLatin1String("image/jpeg") && mime != QLatin1String("image/png")
                    && mime != QLatin1String("image/webp") && mime != QLatin1String("image/gif")) {
                    if (error)
                        *error = QStringLiteral("不支持的图片格式：%1").arg(part.name.isEmpty() ? mime : part.name);
                    return {};
                }
                if (part.mimeType.isEmpty()) part.mimeType = mime;
                if (separator > 5) {
                    const qint64 base64Chars = part.url.size() - separator - 1;
                    const qint64 approxBytes = (base64Chars / 4) * 3;
                    if (approxBytes > AttachmentManager::kMaxImageBytes) {
                        if (error)
                            *error = QStringLiteral("图片过大（单张上限 9 MiB）：%1")
                                         .arg(part.name.isEmpty() ? QStringLiteral("图片") : part.name);
                        return {};
                    }
                    part.size = approxBytes;
                }
                mediaDataChars += part.url.size();
            } else if (part.url.isEmpty() && !part.localPath.isEmpty()) {
                const QFileInfo info(part.localPath);
                if (!info.isAbsolute() || !info.isFile() || !info.isReadable()) {
                    if (error) *error = QStringLiteral("图片附件不可读：%1").arg(info.fileName());
                    return {};
                }
                if (info.size() <= 0 || info.size() > AttachmentManager::kMaxImageBytes) {
                    if (error) *error = QStringLiteral("图片过大（单张上限 9 MiB）：%1").arg(info.fileName());
                    return {};
                }
                if (part.mimeType.isEmpty())
                    part.mimeType =
                        QMimeDatabase().mimeTypeForFile(part.localPath, QMimeDatabase::MatchExtension).name();
                if (!part.mimeType.startsWith(QLatin1String("image/"))) {
                    if (error) *error = QStringLiteral("不支持的图片格式：%1").arg(info.fileName());
                    return {};
                }
                if (part.name.isEmpty()) part.name = info.fileName();
                part.size = info.size();
                const QString canonical =
                    info.canonicalFilePath().isEmpty() ? info.absoluteFilePath() : info.canonicalFilePath();
                if (seenPaths.contains(canonical)) continue;
                seenPaths.insert(canonical);
            } else if (part.url.isEmpty()) {
                continue;
            } else if (part.name.isEmpty()) {
                part.name = part.url.section(QLatin1Char('/'), -1);
            }
            if (mediaDataChars > AttachmentManager::kMaxMediaJsonBytes) {
                if (error) *error = QStringLiteral("媒体附件总大小超出上限（12 MiB），请减少附件后再试");
                return {};
            }
            parts.append(part);
        } else if (type == QLatin1String("file")) {
            MessagePart part;
            part.type      = QStringLiteral("file");
            part.localPath = obj[QLatin1String("localPath")].toString();
            part.name      = obj[QLatin1String("name")].toString();
            part.mimeType  = obj[QLatin1String("mimeType")].toString(QStringLiteral("text/plain"));
            part.language  = obj[QLatin1String("language")].toString();
            if (part.localPath.isEmpty()) continue;
            const QFileInfo info(part.localPath);
            if (!info.isAbsolute() || !info.isFile() || !info.isReadable()) {
                if (error)
                    *error = QStringLiteral("附件不可读：%1").arg(part.name.isEmpty() ? info.fileName() : part.name);
                return {};
            }
            if (part.name.isEmpty()) part.name = info.fileName();
            const bool pdf = isPdfName(info.fileName()) || isPdfName(part.name)
                          || part.mimeType == QLatin1String("application/pdf");
            if (pdf) {
                if (!capPdf) {
                    if (error) *error = pdfUnsupportedMessage();
                    return {};
                }
                part.mimeType = QStringLiteral("application/pdf");
                part.language.clear();
                QFile         file(part.localPath);
                const QString pdfError = pdfFileError(info, file);
                if (!pdfError.isEmpty()) {
                    if (error) *error = pdfError;
                    return {};
                }
            } else {
                if (!isAttachmentExtensionAllowed(info.fileName(), capPdf, fileParsingActive)) {
                    unsupportedNames.append(part.name);
                    continue;
                }
                part.mimeType = QStringLiteral("text/plain");
            }
            const QString canonical =
                info.canonicalFilePath().isEmpty() ? info.absoluteFilePath() : info.canonicalFilePath();
            if (seenPaths.contains(canonical)) continue;
            seenPaths.insert(canonical);
            part.size = info.size();
            if (hasReplacementAttachments) *hasReplacementAttachments = true;
            parts.append(part);
        } else if (type == QLatin1String("input_audio")) {
            MessagePart part;
            part.type   = QStringLiteral("input_audio");
            part.data   = obj[QLatin1String("data")].toString();
            part.format = obj[QLatin1String("format")].toString(QStringLiteral("mp3"));
            part.name   = obj[QLatin1String("name")].toString(QStringLiteral("音频"));
            if (part.data.isEmpty()) continue;
            mediaDataChars += part.data.size();
            if (mediaDataChars > AttachmentManager::kMaxMediaJsonBytes) {
                if (error) *error = QStringLiteral("附件数据过大，请压缩后再发送");
                return {};
            }
            if (hasReplacementAttachments) *hasReplacementAttachments = true;
            parts.append(part);
        } else if (type == QLatin1String("text")) {
            MessagePart part;
            part.type = QStringLiteral("text");
            part.text = obj[QLatin1String("text")].toString();
            if (part.text.isEmpty()) continue;
            parts.append(part);
        } else {
            unsupportedNames.append(type);
        }
    }

    if (!unsupportedNames.isEmpty()) {
        if (error) *error = QStringLiteral("不支持的附件类型：%1").arg(unsupportedNames.mid(0, 3).join(QStringLiteral("、")));
        return {};
    }
    return parts;
}

QSet<QString> referencedAttachmentPaths(const SessionData& session) {
    QSet<QString> paths;
    for (const auto& msg : session.messages) {
        for (const auto& part : msg.parts) {
            if (part.localPath.isEmpty()) continue;
            const QFileInfo info(part.localPath);
            if (!info.isAbsolute()) continue;
            paths.insert(info.absoluteFilePath());
        }
    }
    return paths;
}

QVariantList attachmentVariants(const QVector<MessagePart>& parts) {
    QVariantList variants;
    for (const auto& part : parts) {
        QVariantMap attachment;
        attachment[QStringLiteral("type")]      = part.type;
        attachment[QStringLiteral("localPath")] = part.localPath;
        attachment[QStringLiteral("source")]    = QUrl::fromLocalFile(part.localPath).toString();
        attachment[QStringLiteral("name")]      = part.name;
        attachment[QStringLiteral("mimeType")]  = part.mimeType;
        attachment[QStringLiteral("size")]      = part.size;
        variants.append(attachment);
    }
    return variants;
}

void persistInlineImages(
    const QString&        rootPath,
    const QString&        sessionId,
    QVector<MessagePart>& parts,
    QStringList*          warnings
) {
    for (auto& part : parts) {
        if (part.type != QLatin1String("image_url") || !part.url.startsWith(QLatin1String("data:"), Qt::CaseInsensitive))
            continue;
        QString attachmentError;
        if (!AttachmentManager::persistImage(rootPath, sessionId, part, &attachmentError)) {
            if (warnings) warnings->append(attachmentError);
            part.localPath.clear();
        }
        part.url.clear();
    }
    parts.erase(
        std::remove_if(
            parts.begin(),
            parts.end(),
            [](const MessagePart& part) {
                return part.type == QLatin1String("image_url") && part.url.isEmpty() && part.localPath.isEmpty();
            }
        ),
        parts.end()
    );
}

QVector<MessagePart> persistGeneratedImages(
    const QString&    rootPath,
    const QString&    sessionId,
    const QJsonArray& output,
    QStringList*      warnings
) {
    QVector<MessagePart> parts;
    for (const QJsonValue& itemValue : output) {
        const QJsonObject item = itemValue.toObject();
        if (item[QLatin1String("type")].toString() != QLatin1String("image_generation_call")) continue;

        const QString result = item[QLatin1String("result")].toString();
        if (result.isEmpty()) continue;

        MessagePart part;
        part.type = QStringLiteral("image_url");
        part.url  = QStringLiteral("data:image/png;base64,") + result;
        part.name = QStringLiteral("生成图片.png");
        QString attachmentError;
        if (!AttachmentManager::persistImage(rootPath, sessionId, part, &attachmentError)) {
            if (warnings) warnings->append(attachmentError);
            continue;
        }
        part.url.clear();
        parts.append(part);
    }
    return parts;
}

QVector<MessagePart> persistUserImages(
    const QString&              rootPath,
    const QString&              sessionId,
    const QVector<MessagePart>& parts,
    QStringList*                warnings
) {
    QVector<MessagePart> persisted;
    if (parts.isEmpty()) return persisted;

    for (const auto& source : parts) {
        if (source.type != QLatin1String("image_url")) continue;

        MessagePart part = source;
        if (part.url.startsWith(QLatin1String("data:"), Qt::CaseInsensitive)) {
            QString attachmentError;
            if (!AttachmentManager::persistImage(rootPath, sessionId, part, &attachmentError)) {
                if (warnings) warnings->append(attachmentError);
                continue;
            }
            part.url.clear();
        }
        if (part.localPath.isEmpty()) continue;
        persisted.append(part);
    }
    return persisted;
}

} // namespace mod::chatbot
