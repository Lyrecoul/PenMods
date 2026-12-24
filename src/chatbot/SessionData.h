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

// QVector can detach on a non-const read. Compare values before treating a new backing store as a conversation edit.
inline bool sameConversation(const QVector<MessageData>& left, const QVector<MessageData>& right) {
    if (left.size() != right.size()) return false;
    if (left.constData() == right.constData()) return true;
    for (int i = 0; i < left.size(); ++i) {
        const auto& a = left[i];
        const auto& b = right[i];
        if (a.messageId != b.messageId || a.role != b.role || a.content != b.content || a.reasoning != b.reasoning
            || a.toolCallId != b.toolCallId || a.toolCallsJson != b.toolCallsJson || a.toolStates != b.toolStates
            || a.parts.size() != b.parts.size())
            return false;
        for (int j = 0; j < a.parts.size(); ++j) {
            const auto& p = a.parts[j];
            const auto& q = b.parts[j];
            if (p.type != q.type || p.text != q.text || p.url != q.url || p.data != q.data || p.format != q.format
                || p.localPath != q.localPath || p.name != q.name || p.mimeType != q.mimeType
                || p.language != q.language || p.size != q.size)
                return false;
        }
    }
    return true;
}

// 历史列表展示的"实际对话消息数"：只统计用户消息和带正文/附件的 AI 回答。
// role=tool 的工具结果与只承载 tool_calls 的 assistant 行是协议脚手架，一次工具批次就能
// 顶出好几条；按它们计数会让长会话的数字虚高，历史列表也就反映不出真实的对话轮次。
inline int conversationMessageCount(const QVector<MessageData>& messages) {
    int count = 0;
    for (const auto& message : messages) {
        if (message.role == "user") {
            ++count;
        } else if (message.role == "assistant") {
            if (!message.content.trimmed().isEmpty() || !message.parts.isEmpty()) ++count;
        }
    }
    return count;
}

} // namespace mod::chatbot
