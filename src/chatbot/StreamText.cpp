// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "chatbot/StreamText.h"

#include <QJsonArray>
#include <QJsonValue>

namespace mod::chatbot {
namespace {

struct ThinkTag {
    const char* open;
    const char* close;
};

const ThinkTag kThinkTags[] = {
    {"<thinking>",             "</thinking>"            },
    {"<think>",                "</think>"               },
    {"<reasoning>",            "</reasoning>"           },
    {"<reasoning_scratchpad>", "</reasoning_scratchpad>"},
    {"<thought>",              "</thought>"             },
    {"<analysis>",             "</analysis>"            },
};

struct ThinkAlias {
    const char* from;
    const char* to;
};

const ThinkAlias kThinkAliases[] = {
    {"<|thinking|>",                   "<thinking>" },
    {"<|/thinking|>",                  "</thinking>"},
    {"<|think|>",                      "<think>"    },
    {"<|/think|>",                     "</think>"   },
    {"<think >",                       "<think>"    },
    {"<thinking >",                    "<thinking>" },
    {"\xe2\x97\x81think\xe2\x96\xb7",  "<think>"    },
    {"\xe2\x97\x81/think\xe2\x96\xb7", "</think>"   },
    {"\xef\xbd\x9cthink\xef\xbd\x9c",  "<think>"    },
    {"\xef\xbd\x9c/think\xef\xbd\x9c", "</think>"   },
};

// 尾部保留字符数，不小于最长标签长度
constexpr int kTagRetainChars = 32;
static_assert(
    kTagRetainChars >= 24,
    "kTagRetainChars must stay >= the longest think tag/alias, otherwise tag text leaks into the answer"
);

} // namespace

QString normalizeThinkTags(const QString& text) {
    if (!text.contains(QLatin1Char('<')) && !text.contains(QChar(0x25C1)) && !text.contains(QChar(0xFF5C))) return text;

    QString normalized = text;
    for (const auto& alias : kThinkAliases) {
        const QString from = QString::fromUtf8(alias.from);
        if (!normalized.contains(from, Qt::CaseInsensitive)) continue;
        normalized.replace(from, QString::fromUtf8(alias.to), Qt::CaseInsensitive);
    }
    return normalized;
}

TagMatch findEarliestThinkTag(const QString& buffer, bool closing) {
    TagMatch best;
    for (const auto& tag : kThinkTags) {
        const QString needle = QString::fromLatin1(closing ? tag.close : tag.open);
        const int     pos    = buffer.indexOf(needle, 0, Qt::CaseInsensitive);
        if (pos < 0) continue;
        // 同一位置取更长的标签
        if (best.pos < 0 || pos < best.pos || (pos == best.pos && needle.size() > best.length)) {
            best.pos    = pos;
            best.length = needle.size();
        }
    }
    return best;
}

int retainForPossibleTag(const QString& buffer) {
    const int keep = qMin(buffer.size(), kTagRetainChars);
    if (keep <= 0) return 0;
    const QString tail = buffer.right(keep);
    if (!tail.contains(QLatin1Char('<')) && !tail.contains(QChar(0x25C1)) && !tail.contains(QChar(0xFF5C))) return 0;
    return keep;
}

bool couldExtendThinkTag(const QString& tag) {
    if (tag.isEmpty()) return false;
    const QString stem = tag.left(tag.size() - 1);
    for (const auto& candidate : kThinkTags) {
        const QString open = QString::fromLatin1(candidate.open);
        if (open.size() > tag.size() && open.startsWith(stem, Qt::CaseInsensitive)) return true;
    }
    return false;
}

bool isTruncatedThinkTag(const QString& text) {
    if (text.isEmpty()) return false;
    for (const auto& tag : kThinkTags) {
        const QString open = QString::fromLatin1(tag.open);
        if (text.size() < open.size() && open.startsWith(text, Qt::CaseInsensitive)) return true;
    }
    return false;
}

QString extractReasoningField(const QJsonObject& obj) {
    static const char* kStringKeys[] = {
        "reasoning_content",
        "reasoning",
        "reasoning_text",
        "thinking",
        "analysis",
        "thought",
    };
    for (const char* key : kStringKeys) {
        const QJsonValue value = obj.value(QLatin1String(key));
        if (!value.isString()) continue;
        const QString text = value.toString();
        if (!text.isEmpty()) return text;
    }

    // reasoning 为对象时取其中的 text/content
    for (const char* key : {"reasoning", "thinking"}) {
        const QJsonValue value = obj.value(QLatin1String(key));
        if (!value.isObject()) continue;
        const QJsonObject nested = value.toObject();
        for (const char* textKey : {"text", "content", "summary", "thinking"}) {
            const QJsonValue textValue = nested.value(QLatin1String(textKey));
            if (textValue.isString() && !textValue.toString().isEmpty()) return textValue.toString();
        }
    }

    // reasoning_details 数组，取其中的 text
    const QJsonValue details = obj.value(QLatin1String("reasoning_details"));
    if (details.isArray()) {
        QString text;
        for (const QJsonValue& itemValue : details.toArray()) {
            const QJsonObject item = itemValue.toObject();
            const QString     type = item.value(QLatin1String("type")).toString();
            if (type.startsWith("reasoning") || type.isEmpty()) text += item.value(QLatin1String("text")).toString();
        }
        if (!text.isEmpty()) return text;
    }

    return QString();
}

EmbeddedContent splitEmbeddedContent(const QString& rawContent) {
    EmbeddedContent result;
    const QString   content = normalizeThinkTags(rawContent);
    result.answer           = content;

    const TagMatch open = findEarliestThinkTag(content, false);
    if (open.pos < 0) {
        // 只有结束标签时，之前的整段都算思维链
        const TagMatch strayClose = findEarliestThinkTag(content, true);
        if (strayClose.pos >= 0) {
            result.reasoning = content.left(strayClose.pos);
            result.answer    = content.mid(strayClose.pos + strayClose.length);
        }
        return result;
    }

    const TagMatch close          = findEarliestThinkTag(content.mid(open.pos + open.length), true);
    const int      reasoningStart = open.pos + open.length;
    if (close.pos < 0) {
        // 没有结束标签：整段都算思维链
        result.reasoning = content.mid(reasoningStart);
        result.answer    = content.left(open.pos);
        return result;
    }

    const int closePos = reasoningStart + close.pos;
    result.reasoning   = content.mid(reasoningStart, closePos - reasoningStart);
    result.answer      = content.left(open.pos) + content.mid(closePos + close.length);
    return result;
}

} // namespace mod::chatbot
