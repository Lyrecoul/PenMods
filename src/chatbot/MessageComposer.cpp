// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "chatbot/MessageComposer.h"

#include "chatbot/AttachmentPipeline.h"

#include <algorithm>

namespace mod::chatbot {

OutgoingMediaPrep prepareOutgoingMedia(const QString& mediaPartsJson, const OutgoingMediaOptions& opts) {
    OutgoingMediaPrep result;
    QString           parseError;
    bool              hasReplacementAttachments = false;
    result.parts = parseAttachmentParts(
        mediaPartsJson,
        opts.capPdf,
        opts.fileParsingActive,
        &parseError,
        &hasReplacementAttachments
    );
    Q_UNUSED(hasReplacementAttachments);
    if (!parseError.isEmpty()) {
        result.error = parseError;
        return result;
    }

    // 音频能力/协议兜底：不支持音频的模型、或 Responses API（该协议不支持 input_audio）丢弃音频并提示。
    if (!opts.capAudio || opts.usesResponsesApi) {
        for (int i = result.parts.size() - 1; i >= 0; --i) {
            if (result.parts[i].type == QLatin1String("input_audio")) {
                result.parts.remove(i);
                ++result.droppedAudioCount;
            }
        }
    }

    const QString fileContext = buildFileContext(result.parts, result.failedFiles, result.binaryFiles);
    if (!fileContext.isEmpty()) {
        MessagePart contextPart;
        contextPart.type = QStringLiteral("text");
        contextPart.text = fileContext;
        result.parts.prepend(contextPart);
    }

    const bool hasImageParts = std::any_of(result.parts.cbegin(), result.parts.cend(), [](const MessagePart& p) {
        return p.type == QLatin1String("image_url");
    });

    if (!opts.capVision && hasImageParts) {
        if (opts.hasVisionProxy) {
            result.delegateToVisionProxy = true;
        } else {
            result.strippedImagesWithoutVision = true;
            result.parts.erase(
                std::remove_if(
                    result.parts.begin(),
                    result.parts.end(),
                    [](const MessagePart& p) { return p.type == QLatin1String("image_url"); }
                ),
                result.parts.end()
            );
        }
    }

    result.ok = true;
    return result;
}

ComposedSendResult composeSentUserMessage(
    const QString&              message,
    const QVector<MessagePart>& parts,
    const QString&              effectiveMessage,
    const QVector<MessagePart>& localOnlyParts,
    const QString&              attachmentRoot,
    const QString&              sessionId,
    bool                        capPdf
) {
    ComposedSendResult result;
    const bool         hasSendablePart = std::any_of(parts.cbegin(), parts.cend(), [](const MessagePart& part) {
        // Non-PDF file parts are local references. Their sendable text is a separate part.
        return part.type != QLatin1String("file") || isPdfPart(part);
    });
    if (effectiveMessage.trimmed().isEmpty() && !hasSendablePart) {
        result.error = QStringLiteral("没有可发送的文字或媒体内容");
        return result;
    }

    const bool includesPdf = hasPdf(parts);
    if (includesPdf && !capPdf) {
        result.error = pdfUnsupportedMessage();
        return result;
    }

    result.requestText = (includesPdf && effectiveMessage.trimmed().isEmpty())
                           ? QStringLiteral("请阅读附件内容")
                           : effectiveMessage;

    // 内嵌图片先落盘为附件，不写入历史
    QVector<MessagePart> historyParts = parts;
    persistInlineImages(attachmentRoot, sessionId, historyParts, &result.imageWarnings);

    // 视觉代理路径：原图不进这一轮请求，但必须落盘进历史，否则气泡里的图在轮末按历史重建时
    // 会消失（发给模型时由 serializeMessageToJson 按"活动模型不支持视觉"跳过）。
    for (const auto& part : persistUserImages(attachmentRoot, sessionId, localOnlyParts, &result.imageWarnings)) {
        historyParts.append(part);
    }

    const bool finalHasImage = std::any_of(historyParts.cbegin(), historyParts.cend(), [](const MessagePart& part) {
        return part.type == QLatin1String("image_url");
    });

    MessageData userMsg;
    userMsg.role = QStringLiteral("user");
    // 空正文的占位：有图 "[图片]"；只有文件/音频 "请阅读附件内容"（与 QML 侧占位一致，行签名靠它比对）。
    if (message.isEmpty()) {
        if (finalHasImage) userMsg.content = QStringLiteral("[图片]");
        else if (!historyParts.isEmpty()) userMsg.content = QStringLiteral("请阅读附件内容");
        else userMsg.content = message;
    } else {
        userMsg.content = message;
    }
    userMsg.parts = historyParts;
    if (!result.requestText.isEmpty()) {
        if (historyParts.isEmpty()) {
            userMsg.content = result.requestText;
        } else {
            MessagePart textPart;
            textPart.type = QStringLiteral("text");
            textPart.text = result.requestText;
            userMsg.parts.prepend(textPart);
        }
    }

    result.userMessage = std::move(userMsg);
    result.ok          = true;
    return result;
}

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
) {
    ComposedEditResult   result;
    QVector<MessagePart> parts;
    if (fullReplace) {
        // 全量替换：解析结果里的 image/file/audio 都在；text 条目（附件内容上下文）在下面按文件重算。
        for (const auto& part : editedParts) {
            if (part.type != QLatin1String("text")) parts.append(part);
        }
        const QString fileContext = buildFileContext(parts, result.failedFiles, result.binaryFiles);
        if (!fileContext.isEmpty()) {
            MessagePart contextPart;
            contextPart.type = QStringLiteral("text");
            contextPart.text = fileContext;
            parts.prepend(contextPart);
        }
    } else {
        // 旧语义：保留原行里的非图片部分（附件内容上下文 + 文件/音频），只替换用户正文与图片。
        bool droppedUserText = false;
        for (const auto& part : existing.parts) {
            if (part.type == QLatin1String("image_url")) continue;
            if (part.type == QLatin1String("text") && !droppedUserText && part.text == existing.content) {
                droppedUserText = true;
                continue;
            }
            parts.append(part);
        }
        for (const auto& part : editedParts) {
            if (part.type == QLatin1String("image_url")) parts.append(part);
        }
    }

    if (hasPdf(parts) && !capPdf) {
        result.error = pdfUnsupportedMessage();
        return result;
    }

    // 图片落盘：data URL → 本会话附件目录；只带 localPath 的原样保留。
    persistInlineImages(attachmentRoot, sessionId, parts, &result.imageWarnings);

    const bool hadImage = std::any_of(parts.cbegin(), parts.cend(), [](const MessagePart& part) {
        return part.type == QLatin1String("image_url");
    });
    const bool hasAnyAttachment =
        std::any_of(parts.cbegin(), parts.cend(), [capAudio, usesResponsesApi](const MessagePart& part) {
            return (part.type == QLatin1String("text") && !part.text.isEmpty())
                || part.type == QLatin1String("image_url") || isPdfPart(part)
                || (part.type == QLatin1String("input_audio") && capAudio && !usesResponsesApi);
        });
    // 文字与附件都空：拒绝（编辑里“全删”等于删除消息，不走该接口）。
    if (newContent.trimmed().isEmpty() && !hasAnyAttachment) {
        result.error = QStringLiteral("没有可发送的文字或媒体内容");
        return result;
    }

    MessageData updated = existing;
    if (newContent.isEmpty()) {
        // 空正文占位与 composeSentUserMessage / QML 保持一致，行签名靠它比对。
        updated.content = hadImage ? QStringLiteral("[图片]") : QStringLiteral("请阅读附件内容");
    } else {
        updated.content = newContent;
    }
    updated.parts = parts;
    if (!newContent.isEmpty() && !updated.parts.isEmpty()) {
        MessagePart textPart;
        textPart.type = QStringLiteral("text");
        textPart.text = newContent;
        updated.parts.prepend(textPart);
    }

    result.updatedMessage = std::move(updated);
    result.ok             = true;
    return result;
}

} // namespace mod::chatbot
