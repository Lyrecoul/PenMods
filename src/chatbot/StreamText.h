// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include <QJsonObject>
#include <QString>

namespace mod::chatbot {

struct EmbeddedContent {
    QString answer;
    QString reasoning;
};

struct TagMatch {
    int pos    = -1;
    int length = 0;
};

// 模型在正文里用多种标签包裹思维链（<think>、<|think|>、全角等），统一成标准形式。
QString normalizeThinkTags(const QString& text);

// 在文本中找最早出现的思维链开/闭标签；同一位置取更长的那个。
TagMatch findEarliestThinkTag(const QString& buffer, bool closing);

// 流式输出尾部可能停在半个标签上：需要保留这么多尾部字符等下一个 chunk。
int  retainForPossibleTag(const QString& buffer);
bool couldExtendThinkTag(const QString& tag);
bool isTruncatedThinkTag(const QString& text);

// 从各兼容字段中提取思维链文本（reasoning_content/reasoning/... 与 reasoning_details 数组）。
QString extractReasoningField(const QJsonObject& obj);

// 把一段完整文本拆成正文与思维链（支持多标签与无闭标签的截断情况）。
EmbeddedContent splitEmbeddedContent(const QString& rawContent);

} // namespace mod::chatbot
