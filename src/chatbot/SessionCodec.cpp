// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "chatbot/SessionCodec.h"

#include <QDir>
#include <QFile>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QUuid>
#include <QVariantMap>

#include <algorithm>
#include <climits>
#include <stdexcept>

#include "chatbot/MessageSanitizer.h"

namespace mod::chatbot {

using json = nlohmann::json;

MessageData messageDataFromJson(const json& obj) {
    MessageData msg;
    if (obj.contains("messageId") && obj["messageId"].is_string() && !obj["messageId"].get<std::string>().empty())
        msg.messageId = QString::fromStdString(obj["messageId"]);
    if (obj.contains("toolStates") && obj["toolStates"].is_array())
        msg.toolStates = QJsonDocument::fromJson(QByteArray::fromStdString(obj["toolStates"].dump())).toVariant().toList();
    msg.role    = QString::fromStdString(obj.value("role", ""));
    msg.content = QString::fromStdString(obj.value("content", ""));
    if (obj.contains("toolCallId")) msg.toolCallId = QString::fromStdString(obj["toolCallId"]);
    if (obj.contains("toolCallsJson")) msg.toolCallsJson = QString::fromStdString(obj["toolCallsJson"]);
    if (obj.contains("reasoning")) msg.reasoning = QString::fromStdString(obj["reasoning"]);

    if (obj.contains("parts") && obj["parts"].is_array()) {
        for (const auto& p : obj["parts"]) {
            MessagePart part;
            part.type      = QString::fromStdString(p.value("type", "text"));
            part.text      = QString::fromStdString(p.value("text", ""));
            part.url       = QString::fromStdString(p.value("url", ""));
            part.data      = QString::fromStdString(p.value("data", ""));
            part.format    = QString::fromStdString(p.value("format", ""));
            part.localPath = QString::fromStdString(p.value("localPath", ""));
            part.name      = QString::fromStdString(p.value("name", ""));
            part.mimeType  = QString::fromStdString(p.value("mimeType", ""));
            part.language  = QString::fromStdString(p.value("language", ""));
            part.size      = p.value("size", 0LL);
            msg.parts.append(part);
        }
        if (msg.content.isEmpty()) {
            for (const auto& part : msg.parts) {
                if (part.type == "text" && !part.text.isEmpty()) {
                    msg.content = part.text;
                    break;
                }
            }
        }
    }
    return msg;
}

bool sanitizeMessageHistory(MessageData& msg) {
    bool removedImage = false;
    msg.parts.erase(
        std::remove_if(
            msg.parts.begin(),
            msg.parts.end(),
            [&removedImage](const MessagePart& part) {
                if (part.type != "image_url" || !part.url.startsWith("data:", Qt::CaseInsensitive)) return false;
                removedImage = true;
                return true;
            }
        ),
        msg.parts.end()
    );

    if (!removedImage) return false;
    if (!msg.content.isEmpty()) return true;

    for (const auto& part : msg.parts) {
        if (part.type == "text" && !part.text.isEmpty()) {
            msg.content = part.text;
            return true;
        }
    }
    msg.content = "[图片]";
    return true;
}

bool normalizeHistoryMessages(QVector<MessageData>& messages, int* droppedOrphans) {
    QVector<MessageData> result;
    bool                 changed = false;
    QSet<QString>        usedCallIds; // 整个会话内已占用的 tool_call_id

    for (int index = 0; index < messages.size(); ++index) {
        const MessageData& message = messages.at(index);

        if (message.role == "tool") {
            if (droppedOrphans) ++(*droppedOrphans);
            changed = true;
            continue;
        }

        if (message.role != "assistant" || message.toolCallsJson.isEmpty()) {
            result.append(message);
            continue;
        }

        QVector<MessageData> following;
        int                  next = index + 1;
        while (next < messages.size() && messages.at(next).role == "tool") {
            following.append(messages.at(next));
            ++next;
        }

        const QJsonArray        calls = QJsonDocument::fromJson(message.toolCallsJson.toUtf8()).array();
        QJsonArray              validCalls;
        QSet<QString>           seenIds;
        QVector<MessageData>    resolved;
        QHash<QString, QString> idRemap; // 原始 id → 去重后的唯一 id
        int                     usedFollowing = 0;

        for (const QJsonValue& callValue : calls) {
            const QJsonObject call     = callValue.toObject();
            const QString     id       = call.value(QLatin1String("id")).toString().trimmed();
            const QJsonObject function = call.value(QLatin1String("function")).toObject();
            const QString     name     = function.value(QLatin1String("name")).toString().trimmed();
            if (id.isEmpty() || seenIds.contains(id) || name.isEmpty()) {
                changed = true;
                continue;
            }
            seenIds.insert(id);

            bool          argumentsRepaired = false;
            const QString arguments         = normalizedToolArguments(function.value(QLatin1String("arguments")),
                                                                      &argumentsRepaired);
            if (argumentsRepaired) changed = true;
            QJsonObject cleanedCall{
                {"id",       id},
                {"type",     "function"},
                {"function", QJsonObject{{"name", name}, {"arguments", arguments}}}
            };
            if (cleanedCall != call) changed = true;

            if (usedCallIds.contains(id)) {
                QString unique = id + QLatin1Char('_') + QString::number(index) + QLatin1Char('_')
                               + QString::number(validCalls.size());
                while (usedCallIds.contains(unique)) unique += QLatin1Char('x');
                idRemap.insert(id, unique);
                cleanedCall[QLatin1String("id")] = unique;
                changed                          = true;
            }
            const QString finalId = cleanedCall.value(QLatin1String("id")).toString();
            usedCallIds.insert(finalId);
            validCalls.append(cleanedCall);

            bool answered = false;
            for (const auto& candidate : following) {
                if (candidate.toolCallId != id) continue;
                MessageData toolMessage = candidate;
                toolMessage.toolCallId  = finalId;
                if (toolMessage.content.isEmpty()) {
                    toolMessage.content = QStringLiteral("[工具没有返回内容]");
                    changed             = true;
                }
                resolved.append(toolMessage);
                ++usedFollowing;
                answered = true;
                break;
            }
            if (answered) continue;

            MessageData placeholder;
            placeholder.role       = "tool";
            placeholder.toolCallId = finalId;
            placeholder.content    = pendingToolResultText();
            for (const auto& value : message.toolStates) {
                const auto state = value.toMap();
                if (state.value("callId").toString() == id && !state.value("result").toString().isEmpty()) {
                    placeholder.content = state.value("result").toString();
                    break;
                }
            }
            resolved.append(placeholder);
            changed = true;
        }
        if (usedFollowing != following.size()) {
            if (droppedOrphans) (*droppedOrphans) += following.size() - usedFollowing;
            changed = true;
        }

        MessageData assistant = message;
        if (validCalls.isEmpty()) {
            assistant.toolCallsJson.clear();
            changed = true;
            if (assistant.content.isEmpty() && assistant.parts.isEmpty()) {
                index = next - 1;
                continue;
            }
        } else {
            const QString normalized = QString::fromUtf8(QJsonDocument(validCalls).toJson(QJsonDocument::Compact));
            if (normalized != assistant.toolCallsJson) changed = true;
            assistant.toolCallsJson = normalized;
        }

        result.append(assistant);
        result += resolved;
        index   = next - 1;
    }

    messages = result;
    return changed;
}

SessionDecodeResult decodeSession(const json& sessionObj) {
    SessionDecodeResult out;
    SessionData&        session = out.session;
    session.id        = QString::fromStdString(sessionObj.value("id", ""));
    session.title     = QString::fromStdString(sessionObj.value("title", "未命名对话"));
    session.createdAt = QString::fromStdString(sessionObj.value("createdAt", ""));
    session.updatedAt = QString::fromStdString(sessionObj.value("updatedAt", ""));
    session.lastConversationAt =
        QString::fromStdString(sessionObj.value("lastConversationAt", session.updatedAt.toStdString()));
    session.manualTitle =
        sessionObj.value("manualTitle", session.title != "新对话" && session.title != "未命名对话");
    session.previewTitle        = sessionObj.value("previewTitle", false);
    session.completedRounds     = std::max(0, sessionObj.value("completedRounds", 0));
    session.titleAttemptRound   = std::max(0, sessionObj.value("titleAttemptRound", 0));
    session.lastCompletedUserId = QString::fromStdString(sessionObj.value("lastCompletedUserId", ""));

    const auto summary = sessionObj.find("contextSummary");
    if (summary != sessionObj.end() && summary->is_object()) {
        const auto covered = summary->find("coveredItems");
        const auto digest  = summary->find("digest");
        const auto text    = summary->find("text");
        if (covered != summary->end() && covered->is_number_integer() && *covered > 0 && *covered <= INT_MAX
            && digest != summary->end() && digest->is_string() && digest->get_ref<const std::string&>().size() == 64
            && text != summary->end() && text->is_string() && text->get_ref<const std::string&>().size() <= 64 * 1024) {
            session.contextSummary = {
                covered->get<int>(),
                QByteArray::fromStdString(digest->get<std::string>()),
                QString::fromStdString(text->get<std::string>())
            };
        }
    }

    const bool hasCompletedUserIds =
        sessionObj.contains("completedUserIds") && sessionObj["completedUserIds"].is_array();
    if (hasCompletedUserIds) {
        for (const auto& id : sessionObj["completedUserIds"]) {
            if (!id.is_string()) continue;
            const auto userId = QString::fromStdString(id.get<std::string>());
            if (!userId.isEmpty()) session.completedUserIds.insert(userId);
        }
    }
    if (!session.lastCompletedUserId.isEmpty())
        session.completedUserIds.insert(session.lastCompletedUserId);

    if (sessionObj.contains("messages") && sessionObj["messages"].is_array()) {
        for (const auto& msgObj : sessionObj["messages"]) {
            MessageData msg = messageDataFromJson(msgObj);
            out.sanitized |= !msgObj.contains("messageId");
            out.sanitized |= sanitizeMessageHistory(msg);
            // A process restart cannot resume pending tool executions.
            for (auto& value : msg.toolStates) {
                auto       state  = value.toMap();
                const auto status = state.value("state").toString();
                if (status != "done" && status != "error" && status != "cancelled") {
                    state["state"] = "cancelled";
                    state["text"]  = "调用已中断";
                    value          = state;
                    out.sanitized  = true;
                }
            }
            session.messages.append(msg);
        }
    }

    const auto oldSize = session.messages.size();
    session.messages.erase(
        std::remove_if(
            session.messages.begin(),
            session.messages.end(),
            [](const MessageData& message) {
                return message.role == "system"
                    && (message.content.startsWith("用户引用了以下文件作为上下文：")
                        || message.content.startsWith("用户引用了以下文件作为代码审查/分析的上下文："));
            }
        ),
        session.messages.end()
    );
    out.sanitized |= session.messages.size() != oldSize;

    const auto beforeNormalize = session.messages;
    out.originalCount          = static_cast<int>(beforeNormalize.size());
    out.sanitized |= normalizeHistoryMessages(session.messages, &out.droppedOrphans);
    if (session.messages.isEmpty() && !beforeNormalize.isEmpty()) {
        out.restoredEmpty = true;
        session.messages  = beforeNormalize;
    }

    QSet<QString> messageIds;
    for (int i = 0; i < session.messages.size(); ++i) {
        auto& message = session.messages[i];
        if (message.messageId.isEmpty() || messageIds.contains(message.messageId)) {
            message.messageId = QUuid::createUuid().toString(QUuid::WithoutBraces);
            out.sanitized     = true;
        }
        messageIds.insert(message.messageId);
        if (message.role != "assistant" || message.toolCallsJson.isEmpty() || !message.toolStates.isEmpty()) continue;
        const auto calls = QJsonDocument::fromJson(message.toolCallsJson.toUtf8()).array();
        for (int c = 0; c < calls.size(); ++c) {
            const auto call = calls[c].toObject();
            const auto id   = call["id"].toString();
            QString    result;
            for (int k = i + 1; k < session.messages.size() && session.messages[k].role == "tool"; ++k)
                if (session.messages[k].toolCallId == id) result = session.messages[k].content;
            const bool cancelled = result.contains("取消") || result.contains("中断") || result.contains("拒绝");
            message.toolStates.append(QVariantMap{
                {"key", message.messageId + ":tool:" + QString::number(c)},
                {"batchId", message.messageId}, {"sessionId", session.id}, {"callId", id},
                {"name", call["function"].toObject()["name"].toString()},
                {"arguments", call["function"].toObject()["arguments"].toString()},
                {"state", cancelled ? "cancelled" : "error"},
                {"text", cancelled ? "历史调用已取消" : "历史调用（状态未记录）"}, {"result", result}});
            out.sanitized = true;
        }
    }

    if (!hasCompletedUserIds) {
        out.sanitized = true;
        QString pendingUser;
        for (const auto& message : session.messages) {
            if (message.role == "user") pendingUser = message.messageId;
            else if (
                message.role == "assistant" && !pendingUser.isEmpty()
                && (message.toolCallsJson.isEmpty() || message.toolCallsJson == "[]")
                && (!message.content.isEmpty() || !message.parts.isEmpty())
            ) {
                session.completedUserIds.insert(pendingUser);
                if (!sessionObj.contains("completedRounds")) {
                    ++session.completedRounds;
                    session.lastCompletedUserId = pendingUser;
                }
                pendingUser.clear();
            }
        }
        if (!sessionObj.contains("completedRounds"))
            session.titleAttemptRound = session.completedRounds;
    }

    out.empty = session.id.isEmpty() || session.messages.isEmpty();
    return out;
}

SessionStoreLoadResult loadSessionStore(const QString& path) {
    SessionStoreLoadResult out;
    const QString          directory = path + ".d";
    out.splitStore                   = QFile::exists(directory + "/index.json");

    if (!out.splitStore && !QDir(directory).entryList({"*.json"}, QDir::Files).isEmpty()) {
        out.gcBlocked = true;
        out.warnings.append(QString("会话目录 %1 里有无法对应到索引的文件，本次不清理").arg(directory));
    }

    QFile file(out.splitStore ? directory + "/index.json" : path);
    if (!file.exists() || !file.open(QIODevice::ReadOnly)) return out;

    try {
        const json root = json::parse(file.readAll().toStdString());
        file.close();

        if (root.contains("sessions") && root["sessions"].is_array()) {
            for (const auto& entry : root["sessions"]) {
                const QString name =
                    out.splitStore ? QString::fromStdString(entry.at("file").get<std::string>()) : QString();
                static const QRegularExpression kSessionFileRe(QStringLiteral("^[0-9a-f]{64}\\.json$"));
                if (out.splitStore && !kSessionFileRe.match(name).hasMatch())
                    throw std::runtime_error("invalid session file name");
                const QString displayName = name.isEmpty() ? QStringLiteral("<legacy>") : name;
                if (out.splitStore && !QFile::exists(directory + "/" + name)) {
                    out.warnings.append(QString("会话文件 %1 不存在，已丢弃索引条目").arg(displayName));
                    continue;
                }
                try {
                    json sessionObj = entry;
                    if (out.splitStore) {
                        QFile sessionFile(directory + "/" + name);
                        if (!sessionFile.open(QIODevice::ReadOnly))
                            throw std::runtime_error("cannot read session file");
                        sessionObj = json::parse(sessionFile.readAll().toStdString());
                    }
                    const SessionDecodeResult decoded = decodeSession(sessionObj);
                    out.historySanitized |= decoded.sanitized;
                    if (decoded.restoredEmpty) {
                        out.warnings.append(
                            QString("会话 %1 归一化后为空，已保留原始 %2 条消息")
                                .arg(decoded.session.id)
                                .arg(decoded.originalCount)
                        );
                    }
                    if (decoded.droppedOrphans > 0) {
                        out.warnings.append(
                            QString("会话 %1 丢弃了 %2 条找不到宿主的工具结果")
                                .arg(decoded.session.id)
                                .arg(decoded.droppedOrphans)
                        );
                    }
                    if (decoded.empty) {
                        out.warnings.append(QString("会话 %1 没有可用内容，已跳过加载，原文件保留").arg(displayName));
                        if (!name.isEmpty()) out.retainedFiles.insert(name);
                        continue;
                    }
                    if (out.sessions.contains(decoded.session.id)) {
                        out.warnings.append(QString("会话 id 重复，保留先读到的一份: %1").arg(decoded.session.id));
                        if (!name.isEmpty()) out.retainedFiles.insert(name);
                        continue;
                    }
                    out.sessions.insert(decoded.session.id, decoded.session);
                    if (!name.isEmpty()) out.sessionFiles.insert(decoded.session.id, name);
                } catch (const std::exception& e) {
                    out.warnings.append(
                        QString("会话文件 %1 加载失败，已跳过，原文件保留: %2").arg(displayName, e.what())
                    );
                    if (out.splitStore) out.retainedFiles.insert(name);
                }
            }
        }

        if (root.contains("activeSessionId")) {
            const QString activeId = QString::fromStdString(root["activeSessionId"]);
            if (out.sessions.contains(activeId)) out.activeSessionId = activeId;
        }
    } catch (const std::exception& e) {
        if (out.splitStore) out.readFailed = true;
        out.error = QString::fromUtf8(e.what());
    }

    return out;
}

} // namespace mod::chatbot
