// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include <QSet>
#include <QtGlobal>
#include <QString>
#include <QUuid>
#include <QVariantList>
#include <QVector>

#include "chatbot/ContextBudget.h"

namespace mod::chatbot {

// 消息内容部分（多模态）
struct MessagePart {
    QString type;      // "text" | "image_url" | "input_audio" | "file"
    QString text;      // type=text
    QString url;       // type=image_url：HTTP URL 或 data:image/...;base64,...
    QString data;      // type=input_audio：base64 音频数据
    QString format;    // type=input_audio：格式 (mp3/wav/ogg 等)
    QString localPath; // 持久化附件的绝对路径
    QString name;      // 附件显示名称
    QString mimeType;  // 附件 MIME 类型
    QString language;  // 文本附件的语法语言
    qint64  size = 0;  // 附件字节数
};

// 单条消息（纯文本或多模态）
struct MessageData {
    QString              messageId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    // Local display metadata. messageToJson deliberately excludes these fields.
    QVariantList         toolStates;
    QString              role;          // "user" | "assistant" | "system" | "tool"
    QString              content;       // 纯文本（无多模态时使用）
    QString              reasoning;     // 模型推理摘要（不发送回 API）
    QVector<MessagePart> parts;         // 多模态内容（非空时优先于 content）
    QString              toolCallId;    // role=tool 时
    QString              toolCallsJson; // role=assistant 且有 tool_calls 时，原始 JSON 字符串

    bool isMultimodal() const { return !parts.isEmpty(); }
};

// 单个会话的完整数据
struct SessionData {
    QString              id;
    QString              title;
    QString              createdAt;
    QString              updatedAt;
    QString              lastConversationAt;
    bool                 manualTitle       = false;
    /// 标题是"发送时用用户原话前几十字兜出来的预览"（QML setSessionPreviewTitle），
    /// 不是真正生成/用户改过的标题：原生会话标题到了以后应当覆盖它。
    bool                 previewTitle      = false;
    int                  completedRounds   = 0;
    int                  titleAttemptRound = 0;
    QString              lastCompletedUserId;
    QSet<QString>        completedUserIds; // Survives message truncation and regeneration.
    QVector<MessageData> messages;
    ContextSummary       contextSummary;
};

} // namespace mod::chatbot
