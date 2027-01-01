// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "chatbot/SessionStore.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QSaveFile>

#include <algorithm>
#include <exception>

#include <nlohmann/json.hpp>

namespace mod::chatbot {
namespace {

using json = nlohmann::json;

json messageDataToJson(const MessageData& msg) {
    json obj;
    obj["messageId"] = msg.messageId.toStdString();
    if (!msg.toolStates.isEmpty())
        obj["toolStates"] =
            json::parse(QJsonDocument::fromVariant(msg.toolStates).toJson(QJsonDocument::Compact).toStdString());
    obj["role"]    = msg.role.toStdString();
    obj["content"] = msg.content.toStdString();
    if (!msg.toolCallId.isEmpty()) obj["toolCallId"] = msg.toolCallId.toStdString();
    if (!msg.toolCallsJson.isEmpty()) obj["toolCallsJson"] = msg.toolCallsJson.toStdString();
    if (!msg.reasoning.isEmpty()) obj["reasoning"] = msg.reasoning.toStdString();

    if (msg.isMultimodal()) {
        json partsArr = json::array();
        for (const auto& part : msg.parts) {
            if (part.type == "image_url" && part.url.startsWith("data:", Qt::CaseInsensitive)) continue;

            json p;
            p["type"]      = part.type.toStdString();
            p["text"]      = part.text.toStdString();
            p["url"]       = part.url.toStdString();
            p["data"]      = part.data.toStdString();
            p["format"]    = part.format.toStdString();
            p["localPath"] = part.localPath.toStdString();
            p["name"]      = part.name.toStdString();
            p["mimeType"]  = part.mimeType.toStdString();
            p["language"]  = part.language.toStdString();
            p["size"]      = part.size;
            partsArr.push_back(p);
        }
        if (!partsArr.empty()) obj["parts"] = partsArr;
    }
    return obj;
}

} // namespace

SessionStore::SessionStore() : Logger("ChatBot") {}

void SessionStore::recordFile(const QString& sessionId, const QString& fileName) {
    m_sessionFiles.insert(sessionId, fileName);
}

void SessionStore::seedPersisted(const QMap<QString, SessionData>& sessions) { m_persistedSessions = sessions; }

void SessionStore::retain(const QString& fileName) { m_retainedSessionFiles.insert(fileName); }

void SessionStore::setGcBlocked() { m_gcBlocked = true; }

void SessionStore::setReadFailed() { m_readFailed = true; }

bool SessionStore::write(const QMap<QString, SessionData>& sessions, const QString& activeId, const QString& path) {
    if (m_readFailed) return false;
    try {
        const QString directory = path + ".d";
        if (!QDir().mkpath(directory)) return false;
        auto writeJson = [](const QString& name, const std::string& payload) {
            QSaveFile file(name);
            return file.open(QIODevice::WriteOnly)
                && file.write(payload.data(), static_cast<qint64>(payload.size()))
                       == static_cast<qint64>(payload.size())
                && file.commit();
        };
        json root;
        const auto activeIt = sessions.constFind(activeId);
        root["activeSessionId"] = (activeIt != sessions.constEnd() && !activeIt->messages.isEmpty())
                                    ? activeId.toStdString()
                                    : std::string();
        root["sessions"]        = json::array();
        QMap<QString, QString> files;
        for (auto it = sessions.constBegin(); it != sessions.constEnd(); ++it) {
            const auto& session = it.value();
            if (session.messages.isEmpty()) continue;
            const auto old       = m_persistedSessions.constFind(it.key());
            QString    name      = m_sessionFiles.value(it.key());
            const bool unchanged = old != m_persistedSessions.constEnd() && old->title == session.title
                                && old->createdAt == session.createdAt && old->updatedAt == session.updatedAt
                                && old->lastConversationAt == session.lastConversationAt
                                && old->manualTitle == session.manualTitle
                                && old->previewTitle == session.previewTitle
                                && old->completedRounds == session.completedRounds
                                && old->titleAttemptRound == session.titleAttemptRound
                                && old->lastCompletedUserId == session.lastCompletedUserId
                                && old->completedUserIds == session.completedUserIds
                                && old->contextSummary.coveredItems == session.contextSummary.coveredItems
                                && old->contextSummary.digest == session.contextSummary.digest
                                && old->contextSummary.text == session.contextSummary.text
                                && old->messages.size() == session.messages.size()
                                && old->messages.constData() == session.messages.constData();
            if (!unchanged || name.isEmpty()) {
                json data = {
                    {"id",                  session.id.toStdString()                 },
                    {"title",               session.title.toStdString()              },
                    {"createdAt",           session.createdAt.toStdString()          },
                    {"updatedAt",           session.updatedAt.toStdString()          },
                    {"lastConversationAt",  session.lastConversationAt.toStdString() },
                    {"manualTitle",         session.manualTitle                      },
                    {"previewTitle",        session.previewTitle                     },
                    {"completedRounds",     session.completedRounds                  },
                    {"titleAttemptRound",   session.titleAttemptRound                },
                    {"lastCompletedUserId", session.lastCompletedUserId.toStdString()},
                    {"messages",            json::array()                            }
                };
                data["completedUserIds"] = json::array();
                auto completedUserIds = session.completedUserIds.values();
                std::sort(completedUserIds.begin(), completedUserIds.end());
                for (const auto& id : completedUserIds) data["completedUserIds"].push_back(id.toStdString());
                for (const auto& message : session.messages) data["messages"].push_back(messageDataToJson(message));
                if (!session.contextSummary.text.isEmpty())
                    data["contextSummary"] = {
                        {"coveredItems", session.contextSummary.coveredItems},
                        {"digest", session.contextSummary.digest.toStdString()},
                        {"text", session.contextSummary.text.toStdString()}
                    };
                const auto payload = data.dump();
                QCryptographicHash hasher(QCryptographicHash::Sha256);
                hasher.addData(payload.data(), static_cast<int>(payload.size()));
                name = QString::fromLatin1(hasher.result().toHex()) + ".json";
                // Immutable content-addressed files keep the old index valid until the new index commits.
                if (!QFile::exists(directory + "/" + name) && !writeJson(directory + "/" + name, payload)) return false;
            }
            files.insert(it.key(), name);
            root["sessions"].push_back({
                {"file", name.toStdString()}
            });
        }
        // 本次没能载入的会话文件仍写进索引：索引条目一消失，下一次启动就会把它的文件当孤儿
        // 删掉，而那些内容只在磁盘上。下一次启动会照常再试一次加载。
        auto retained = m_retainedSessionFiles.values();
        std::sort(retained.begin(), retained.end());
        for (const auto& name : retained) root["sessions"].push_back({{"file", name.toStdString()}});
        if (!writeJson(directory + "/index.json", root.dump())) return false;
        // 保守 GC：只删"既不在新索引、也不在已知集合"的文件。本次没能加载的会话（坏 JSON /
        // 归一化后为空 / id 缺失）的内容只存在于磁盘，删掉它的文件就是永久丢历史，所以它的
        // 索引条目照旧保留（下一次启动会再试一次），上一次索引里的文件名只要其会话不在本次
        // 快照里也一律保留。能立刻删的只有两种：被本次新文件取代的旧版本，以及用户显式删掉
        // 的会话（在上一份已提交快照里、却不在本次快照里）。
        QSet<QString> keep;
        for (auto it = files.constBegin(); it != files.constEnd(); ++it) keep.insert(it.value());
        keep.unite(m_retainedSessionFiles);
        for (auto it = m_sessionFiles.constBegin(); it != m_sessionFiles.constEnd(); ++it)
            if (!sessions.contains(it.key())) keep.insert(it.value());
        for (auto it = m_persistedSessions.constBegin(); it != m_persistedSessions.constEnd(); ++it)
            if (!sessions.contains(it.key())) keep.remove(m_sessionFiles.value(it.key()));
        if (m_gcBlocked) {
            warn("会话目录里有无法归属的旧文件，跳过本次 GC");
        } else {
            int removed = 0;
            for (const auto& name : QDir(directory).entryList({"*.json"}, QDir::Files)) {
                if (name == "index.json" || keep.contains(name)) continue;
                if (QFile::remove(directory + "/" + name)) ++removed;
            }
            if (removed > 0) info("会话存储已清理 {} 个不再被引用的文件", removed);
        }
        m_persistedSessions = sessions;
        m_sessionFiles      = files;
        return true;
    } catch (const std::exception& e) {
        error("保存会话失败: {}", e.what());
        return false;
    }
}

} // namespace mod::chatbot
