// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include <QMap>
#include <QSet>
#include <QString>

#include "chatbot/SessionData.h"
#include "common/service/Logger.h"

namespace mod::chatbot {

// 会话持久化写入器：持有"上次成功提交的快照 + 会话 id → 磁盘文件名 + 保留文件集合"，
// 负责增量写 content-addressed 文件、提交索引并保守 GC。
//
// 线程约定：load 阶段（recordFile/retain/setGcBlocked/setReadFailed）只由主线程在
// 保存线程启动前调用；之后只有 write() 触及内部状态，由单线程保存池执行（或在
// waitForDone 之后由 finishSessionSaves 同步执行）。
class SessionStore : private Logger {
public:
    SessionStore();

    // 加载阶段：记录某个会话当前对应的磁盘文件名。
    void recordFile(const QString& sessionId, const QString& fileName);
    // 加载阶段：以已从磁盘载入的快照作为初始已持久化状态，避免首轮无变化写入重复落盘。
    void seedPersisted(const QMap<QString, SessionData>& sessions);
    // 加载阶段：把一个没能载入的会话文件加入保留集（GC 永不删除）。
    void retain(const QString& fileName);
    // 没有索引却存在会话文件：本次进程跳过 GC。
    void setGcBlocked();
    // 索引损坏：暂停保存以保护原始记录。
    void setReadFailed();
    // 保留集（只读；启动日志用）。
    const QSet<QString>& retainedFiles() const { return m_retainedSessionFiles; }

    // 提交一份完整快照。成功时更新内部状态，失败时保持上一次成功状态以便重试。
    bool write(const QMap<QString, SessionData>& sessions, const QString& activeId, const QString& path);

private:
    QMap<QString, SessionData> m_persistedSessions;
    QMap<QString, QString>     m_sessionFiles;
    QSet<QString>              m_retainedSessionFiles;
    bool                       m_gcBlocked  = false;
    bool                       m_readFailed = false;
};

} // namespace mod::chatbot
