// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "chatbot/MessageSanitizer.h"

#include <QHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSet>

namespace mod::chatbot {

QString pendingToolResultText() {
    return QStringLiteral("该工具调用已被用户取消或未完成，请直接根据已有信息继续回答，不要重复调用该工具。");
}

QString normalizedToolArguments(const QJsonValue& value, bool* repaired) {
    QString text;
    if (value.isString()) {
        text = value.toString();
    } else if (value.isObject()) {
        text = QString::fromUtf8(QJsonDocument(value.toObject()).toJson(QJsonDocument::Compact));
        if (repaired) *repaired = true;
    } else if (value.isArray()) {
        text = QString::fromUtf8(QJsonDocument(value.toArray()).toJson(QJsonDocument::Compact));
        if (repaired) *repaired = true;
    } else if (value.isDouble() || value.isBool()) {
        text = value.toVariant().toString();
        if (repaired) *repaired = true;
    }
    if (text.trimmed().isEmpty()) {
        if (repaired) *repaired = true;
        return QStringLiteral("{}");
    }
    QJsonParseError     parseError;
    const QJsonDocument document = QJsonDocument::fromJson(text.toUtf8(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        if (repaired) *repaired = true;
        return QStringLiteral("{}");
    }
    return QString::fromUtf8(document.toJson(QJsonDocument::Compact));
}

QJsonArray normalizedToolCalls(const QJsonArray& calls, int* repaired) {
    QJsonArray    result;
    QSet<QString> ids;
    for (const QJsonValue& value : calls) {
        const QJsonObject call     = value.toObject();
        const QString     id       = call.value(QLatin1String("id")).toString().trimmed();
        const QJsonObject function = call.value(QLatin1String("function")).toObject();
        const QString     name     = function.value(QLatin1String("name")).toString().trimmed();
        if (id.isEmpty() || name.isEmpty() || ids.contains(id)) {
            if (repaired) ++(*repaired);
            continue;
        }
        ids.insert(id);
        bool          argumentsRepaired = false;
        const QString arguments =
            normalizedToolArguments(function.value(QLatin1String("arguments")), &argumentsRepaired);
        if (argumentsRepaired && repaired) ++(*repaired);
        if (repaired
            && (call.size() != 3 || call.value(QLatin1String("type")).toString() != QLatin1String("function")))
            ++(*repaired);
        result.append(
            QJsonObject{
                {"id",       id                                                       },
                {"type",     "function"                                               },
                {"function",
                 QJsonObject{{"name", name}, {"arguments", arguments}}}
        }
        );
    }
    return result;
}

QString normalizedToolContent(const QJsonValue& value, bool* repaired) {
    QString text;
    if (value.isString()) {
        text = value.toString();
    } else if (value.isArray()) {
        for (const QJsonValue& partValue : value.toArray()) {
            const QJsonObject part = partValue.toObject();
            if (part.value(QLatin1String("type")).toString() == QLatin1String("text")) {
                text += part.value(QLatin1String("text")).toString();
            } else if (!text.isEmpty()) {
                text += QLatin1Char('\n');
            }
        }
        if (repaired) *repaired = true;
    } else if (value.isObject()) {
        text = QString::fromUtf8(QJsonDocument(value.toObject()).toJson(QJsonDocument::Compact));
        if (repaired) *repaired = true;
    } else if (value.isDouble() || value.isBool()) {
        text = value.toVariant().toString();
        if (repaired) *repaired = true;
    }
    if (text.isEmpty()) return QStringLiteral("[工具没有返回内容]");
    return text;
}

// 把 tool_calls / tool 结果整理成服务端一定接受的结构，只作用在请求体副本上
// （session.messages 不受影响）：
//   • 补齐缺失的 tool 结果（否则 assistant tool_calls 后面缺结果 → 400）
//   • 丢弃孤立、重复、错位的 tool 消息（找不到宿主的 tool_call_id → 400）
//   • tool_calls 逐项校验 id/函数名/arguments，并剥掉服务端附加字段
//   • 跨消息重复的 tool_call_id 改成唯一 id（严格网关按"重复 tool_call_id"拒绝）
//   • 既无正文也无 tool_calls 的 assistant 空壳直接丢掉（部分服务端不接受空消息）
void normalizeToolMessageSequence(QJsonArray& messages) {
    QJsonArray    normalized;
    QSet<QString> usedIds; // 整个请求内已占用的 tool_call_id
    for (int index = 0; index < messages.size(); ++index) {
        const QJsonObject message = messages.at(index).toObject();
        const QString     role    = message.value(QLatin1String("role")).toString();

        // tool 消息统一在下面重建
        if (role == QLatin1String("tool")) continue;

        if (role != QLatin1String("assistant")) {
            normalized.append(message);
            continue;
        }

        int        repaired = 0;
        QJsonArray calls;
        if (message.value(QLatin1String("tool_calls")).isArray())
            calls = normalizedToolCalls(message.value(QLatin1String("tool_calls")).toArray(), &repaired);

        // 会话里可能来自不同中转的响应复用了同一个 id（比如都是 call_0）；这里给重复的
        // 调用换一个唯一 id，并把属于它的 tool 结果一起改名，结构因此始终自洽。
        QHash<QString, QString> remap;
        QStringList             pendingIds;
        for (int callIndex = 0; callIndex < calls.size(); ++callIndex) {
            QJsonObject call = calls.at(callIndex).toObject();
            QString     id   = call.value(QLatin1String("id")).toString();
            if (usedIds.contains(id)) {
                QString unique = id + QLatin1Char('_') + QString::number(index) + QLatin1Char('_')
                               + QString::number(callIndex);
                while (usedIds.contains(unique)) unique += QLatin1Char('x');
                remap.insert(id, unique);
                call[QLatin1String("id")] = unique;
                calls.replace(callIndex, call);
                id = unique;
            }
            usedIds.insert(id);
            pendingIds.append(id);
        }

        QJsonObject cleaned = message;
        if (calls.isEmpty()) {
            cleaned.remove(QLatin1String("tool_calls"));
        } else if (calls != message.value(QLatin1String("tool_calls")).toArray()) {
            cleaned["tool_calls"] = calls;
        }

        // assistant 空壳会把 "既无正文也无工具调用" 的非法消息发给服务端。
        const QJsonValue content    = cleaned.value(QLatin1String("content"));
        const bool       hasContent = content.isString() ? !content.toString().isEmpty()
                                                         : content.isArray() && !content.toArray().isEmpty();
        if (calls.isEmpty() && !hasContent) continue;

        normalized.append(cleaned);
        if (calls.isEmpty()) continue;

        QHash<QString, QString> results;
        while (index + 1 < messages.size()) {
            const QJsonObject next = messages.at(index + 1).toObject();
            if (next.value(QLatin1String("role")).toString() != QLatin1String("tool")) break;
            ++index;
            const QString rawId = next.value(QLatin1String("tool_call_id")).toString().trimmed();
            const QString id    = remap.value(rawId, rawId);
            if (id.isEmpty() || results.contains(id)) continue;
            results.insert(id, normalizedToolContent(next.value(QLatin1String("content")), nullptr));
        }

        for (const QString& id : pendingIds) {
            QJsonObject toolMessage;
            toolMessage["role"]         = QStringLiteral("tool");
            toolMessage["tool_call_id"] = id;
            toolMessage["content"]      = results.contains(id) ? results.value(id) : pendingToolResultText();
            normalized.append(toolMessage);
        }
    }
    messages = normalized;
}

int sanitizeRequestMessages(QJsonArray& messages, QStringList* issues) {
    static const QSet<QString> allowedRoles = {
        QStringLiteral("system"),  QStringLiteral("developer"), QStringLiteral("user"),
        QStringLiteral("assistant"), QStringLiteral("tool"),     QStringLiteral("latest_reminder")
    };
    // 允许出现在 content 数组里的 part 类型。penmods_pdf 是内部占位，PDF 本应在
    // makeApiRequest/resolvePdfAttachments 里换成 wire 格式；漏到这里说明解析已失败，
    // 发出去必然 400，只能丢弃。
    static const QSet<QString> allowedPartTypes = {
        QStringLiteral("text"), QStringLiteral("image_url"), QStringLiteral("file"), QStringLiteral("input_audio")
    };

    QJsonArray cleaned;
    int        repaired = 0;
    for (int index = 0; index < messages.size(); ++index) {
        QJsonObject   message = messages.at(index).toObject();
        const QString role    = message.value(QLatin1String("role")).toString();
        if (!allowedRoles.contains(role)) {
            ++repaired;
            if (issues) issues->append(QStringLiteral("第 %1 条消息的 role=%2 未知，已丢弃").arg(index).arg(role));
            continue;
        }
        if (role == QLatin1String("tool")) {
            bool contentRepaired = false;
            message["content"]   = normalizedToolContent(message.value(QLatin1String("content")), &contentRepaired);
            if (contentRepaired) ++repaired;
            cleaned.append(message);
            continue;
        }

        const QJsonValue content = message.value(QLatin1String("content"));
        if (content.isArray()) {
            QJsonArray parts;
            for (const QJsonValue& partValue : content.toArray()) {
                const QJsonObject part = partValue.toObject();
                const QString     type = part.value(QLatin1String("type")).toString();
                bool              keep = false;
                if (type == QLatin1String("text")) {
                    keep = !part.value(QLatin1String("text")).toString().isEmpty();
                } else if (type == QLatin1String("image_url")) {
                    keep = !part.value(QLatin1String("image_url"))
                                .toObject()
                                .value(QLatin1String("url"))
                                .toString()
                                .isEmpty();
                } else if (type == QLatin1String("file")) {
                    // OpenAI 兼容端点是 {"file":{...}}，DeepSeek 官方 Chat Completions
                    // 用顶层 file_id；两种都必须放行，否则 PDF 会被误删。
                    keep = part.value(QLatin1String("file")).isObject()
                        || !part.value(QLatin1String("file_id")).toString().isEmpty();
                } else if (type == QLatin1String("input_audio")) {
                    keep = !part.value(QLatin1String("input_audio"))
                                .toObject()
                                .value(QLatin1String("data"))
                                .toString()
                                .isEmpty();
                }
                if (!keep) {
                    ++repaired;
                    if (issues && allowedPartTypes.contains(type))
                        issues->append(QStringLiteral("第 %1 条消息的 %2 附件内容为空，已丢弃").arg(index).arg(type));
                    else if (issues && !allowedPartTypes.contains(type))
                        issues->append(QStringLiteral("第 %1 条消息的 %2 内容类型不受支持，已丢弃").arg(index).arg(type));
                    continue;
                }
                parts.append(part);
            }
            if (parts.isEmpty()) {
                // content: [] 会被严格服务端拒绝；换成一句占位文本保住这一轮。
                ++repaired;
                if (issues) issues->append(QStringLiteral("第 %1 条消息的附件全部失效，已换为占位文本").arg(index));
                message["content"] = QStringLiteral("[附件内容已失效]");
            } else {
                message["content"] = parts;
            }
        } else if (!content.isString()) {
            ++repaired;
            if (issues) issues->append(QStringLiteral("第 %1 条消息的 content 不是字符串，已转换").arg(index));
            message["content"] =
                (content.isNull() || content.isUndefined()) ? QString() : content.toVariant().toString();
        }

        const QJsonValue finalContent = message.value(QLatin1String("content"));
        const bool       hasText      = finalContent.isString() ? !finalContent.toString().trimmed().isEmpty()
                                                                : !finalContent.toArray().isEmpty();
        const bool       hasCalls     = message.value(QLatin1String("tool_calls")).isArray()
                                  && !message.value(QLatin1String("tool_calls")).toArray().isEmpty();
        if (role == QLatin1String("user") && !hasText) {
            // 空 user 消息不携带信息，还是严格服务端的 400 来源；只从请求里删掉，历史不动。
            ++repaired;
            if (issues) issues->append(QStringLiteral("第 %1 条 user 消息没有内容，已从请求中移除").arg(index));
            continue;
        }
        if (role == QLatin1String("assistant") && !hasText && !hasCalls) {
            ++repaired;
            if (issues) issues->append(QStringLiteral("第 %1 条 assistant 消息为空，已从请求中移除").arg(index));
            continue;
        }
        cleaned.append(message);
    }
    messages = cleaned;
    return repaired;
}

QString validateRequestMessages(const QJsonArray& messages) {
    QVector<QString> pendingResults; // 按 tool_calls 顺序等待的 tool_call_id
    QSet<QString>    callIds;
    for (int index = 0; index < messages.size(); ++index) {
        const QJsonObject message = messages.at(index).toObject();
        const QString     role    = message.value(QLatin1String("role")).toString();
        const QJsonValue  content = message.value(QLatin1String("content"));

        if (role == QLatin1String("tool")) {
            const QString id = message.value(QLatin1String("tool_call_id")).toString();
            if (id.isEmpty()) return QStringLiteral("第 %1 条 tool 消息缺少 tool_call_id").arg(index);
            if (pendingResults.isEmpty() || pendingResults.first() != id)
                return QStringLiteral("第 %1 条 tool 消息与前面的 tool_calls 不对应").arg(index);
            pendingResults.removeFirst();
            if (!content.isString() || content.toString().isEmpty())
                return QStringLiteral("第 %1 条 tool 消息的 content 不是非空字符串").arg(index);
            continue;
        }
        if (!pendingResults.isEmpty())
            return QStringLiteral("第 %1 条消息（%2）打断了 assistant tool_calls 与工具结果的顺序")
                .arg(index)
                .arg(role);
        if (role != QLatin1String("user") && role != QLatin1String("assistant")
            && role != QLatin1String("system") && role != QLatin1String("developer")
            && role != QLatin1String("latest_reminder"))
            return QStringLiteral("第 %1 条消息的 role=%2 不被支持").arg(index).arg(role);

        if (role == QLatin1String("assistant")) {
            const QJsonValue callsValue = message.value(QLatin1String("tool_calls"));
            if (!callsValue.isUndefined() && !callsValue.isArray())
                return QStringLiteral("第 %1 条 assistant 的 tool_calls 不是数组").arg(index);
            const QJsonArray calls = callsValue.toArray();
            for (const QJsonValue& callValue : calls) {
                const QJsonObject call      = callValue.toObject();
                const QString     id        = call.value(QLatin1String("id")).toString();
                const QJsonObject function  = call.value(QLatin1String("function")).toObject();
                const QString     name      = function.value(QLatin1String("name")).toString();
                const QJsonValue  arguments = function.value(QLatin1String("arguments"));
                if (id.isEmpty())
                    return QStringLiteral("第 %1 条 assistant 的 tool_calls 存在空 id").arg(index);
                if (callIds.contains(id)) return QStringLiteral("tool_call_id 重复: %1").arg(id);
                callIds.insert(id);
                if (name.isEmpty())
                    return QStringLiteral("第 %1 条 assistant 的 tool_calls 存在空函数名").arg(index);
                if (!arguments.isString())
                    return QStringLiteral("第 %1 条 assistant 的 tool_calls 参数不是字符串").arg(index);
                QJsonParseError     parseError;
                const QJsonDocument document = QJsonDocument::fromJson(arguments.toString().toUtf8(), &parseError);
                if (parseError.error != QJsonParseError::NoError || !document.isObject())
                    return QStringLiteral("第 %1 条 assistant 的 tool_calls 参数不是合法 JSON 对象").arg(index);
                pendingResults.append(id);
            }
            const bool hasContent = content.isString() ? !content.toString().trimmed().isEmpty()
                                                       : !content.toArray().isEmpty();
            if (!hasContent && calls.isEmpty())
                return QStringLiteral("第 %1 条 assistant 既无正文也无 tool_calls").arg(index);
        }
        if (role == QLatin1String("user")) {
            const bool hasContent = content.isString() ? !content.toString().trimmed().isEmpty()
                                                       : !content.toArray().isEmpty();
            if (!hasContent) return QStringLiteral("第 %1 条 user 消息没有内容").arg(index);
        }
    }
    if (!pendingResults.isEmpty())
        return QStringLiteral("最后一条 assistant 的 tool_calls 还缺 %1 个工具结果").arg(pendingResults.size());
    return QString();
}

QString validateResponsesInput(const QJsonArray& input) {
    QVector<QString> pendingOutputs;
    QSet<QString>    callIds;
    for (int index = 0; index < input.size(); ++index) {
        const QJsonObject item = input.at(index).toObject();
        const QString     type = item.value(QLatin1String("type")).toString();
        if (type == QLatin1String("function_call")) {
            const QString     callId    = item.value(QLatin1String("call_id")).toString();
            const QString     name      = item.value(QLatin1String("name")).toString();
            const QJsonValue  arguments = item.value(QLatin1String("arguments"));
            if (callId.isEmpty()) return QStringLiteral("第 %1 个 Responses 输入项缺少 call_id").arg(index);
            if (callIds.contains(callId)) return QStringLiteral("Responses call_id 重复: %1").arg(callId);
            callIds.insert(callId);
            if (name.isEmpty() || !arguments.isString())
                return QStringLiteral("第 %1 个 Responses function_call 缺少函数名或参数").arg(index);
            QJsonParseError     parseError;
            const QJsonDocument document = QJsonDocument::fromJson(arguments.toString().toUtf8(), &parseError);
            if (parseError.error != QJsonParseError::NoError || !document.isObject())
                return QStringLiteral("第 %1 个 Responses function_call 参数不是合法 JSON 对象").arg(index);
            pendingOutputs.append(callId);
            continue;
        }
        if (type == QLatin1String("function_call_output")) {
            const QString callId = item.value(QLatin1String("call_id")).toString();
            if (pendingOutputs.isEmpty() || pendingOutputs.first() != callId)
                return QStringLiteral("第 %1 个 Responses 工具结果与前面的调用不对应").arg(index);
            pendingOutputs.removeFirst();
            if (!item.value(QLatin1String("output")).isString())
                return QStringLiteral("第 %1 个 Responses 工具结果的 output 不是字符串").arg(index);
            continue;
        }
        if (!pendingOutputs.isEmpty())
            return QStringLiteral("第 %1 个 Responses 输入项打断了调用与结果的顺序").arg(index);
        if (type == QLatin1String("message")) {
            const QString role = item.value(QLatin1String("role")).toString();
            if (role != QLatin1String("user") && role != QLatin1String("assistant")
                && role != QLatin1String("system") && role != QLatin1String("developer"))
                return QStringLiteral("第 %1 个 Responses message 的 role=%2 不被支持").arg(index).arg(role);
            continue;
        }
        return QStringLiteral("第 %1 个 Responses 输入项的 type=%2 不被支持").arg(index).arg(type);
    }
    if (!pendingOutputs.isEmpty())
        return QStringLiteral("最后还有 %1 个 Responses 工具调用缺少结果").arg(pendingOutputs.size());
    return QString();
}

} // namespace mod::chatbot
