// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include <QByteArray>
#include <QJsonArray>
#include <QJsonValue>
#include <QString>
#include <QVector>

#include <string>

namespace mod::chatbot {

// 一次请求与"上一次请求"的前缀对比结果。
// DeepSeek / OpenAI 兼容端的上下文缓存按字节比较请求前缀：能命中多少只看两件事——
// system prompt + tools 有没有变、消息序列从第几条开始不同。本结构只用于日志诊断，
// 不影响请求本身，也不保存、不打印任何消息正文。
struct PrefixDiff {
    bool   hasPrevious    = false; // false：本会话/本路由的第一次请求，没有可复用前缀
    bool   systemChanged  = false;
    bool   toolsChanged   = false;
    bool   appendOnly     = false; // 本轮消息 = 上次消息 + 尾部新增（正常轮次应恒为 true）
    bool   identical      = false; // 与上次请求完全一致（重发/重试）
    int    reusableCount  = 0;     // 与上次请求一致的连续消息条数
    int    previousCount  = 0;
    int    totalCount     = 0;
    int    firstBreak     = -1; // 第一条不一致消息的下标；-1 = 没有分叉
    qint64 reusableTokens = 0;  // 可复用前缀的估算 token（含 system/tools，若它们未变）
    qint64 totalTokens    = 0;  // 本轮请求体的估算 token
    // 短哈希（8 位十六进制）：只用于日志里区分"哪一次变了"，不可逆、不含正文。
    QString systemHash;
    QString toolsHash;
    QString previousSystemHash;
    QString previousToolsHash;
};

// 逐条记录同一条会话/路由最近一次请求的短哈希，用来找"第一次分叉"的位置。
// 设备上同一时刻只有一个活跃对话，只保留一份快照，内存开销可忽略。
class PromptPrefixTracker {
public:
    PrefixDiff
    observe(const QString& sessionId, const QString& route, const QJsonArray& messages, const QJsonValue& tools);

    void reset();

private:
    static QByteArray digestOf(const QJsonValue& value);

    bool                m_valid = false;
    QString             m_sessionId;
    QString             m_route;
    QByteArray          m_systemDigest;
    QByteArray          m_toolsDigest;
    QVector<QByteArray> m_messageDigests;
};

enum class PrefixLogLevel { Debug, Info, Warn };

struct PrefixDiffLog {
    PrefixLogLevel level = PrefixLogLevel::Info;
    std::string    message;
};

PrefixDiffLog formatPrefixDiffLog(const PrefixDiff& diff, bool expectedRewrite);

} // namespace mod::chatbot