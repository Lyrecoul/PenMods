// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include <QByteArray>
#include <QJsonArray>
#include <QJsonValue>
#include <QStringList>

class QJsonObject;

namespace mod::chatbot {

struct ContextSummary {
    int        coveredItems = 0;
    QByteArray digest;
    QString    text;
};

struct ContextCompaction {
    enum Status { Ready, Compact, TooLarge };

    Status         status       = Ready;
    bool           fallbackFits = false;
    int            insertAt     = 0;
    int            outputTokens = 0;
    QStringList    chunks;
    // 摘要请求要复用的主请求前缀（system + 旧摘要 + 本次被压缩的区间）。摘要调用把这段原样
    // 发出去、末尾只追加一条指令，于是它就是上一次主请求的延长，服务端上下文缓存能命中；
    // 旧实现另起 system prompt 发新请求，每次压缩都要把被压缩区间整段重新计费。
    QJsonArray     replayInput;
    QJsonArray     retainedInput;
    ContextSummary summary;
};

// 估算一段请求内容（文本 / message / tools 数组）的 token 数。压缩判定与缓存前缀日志共用
// 同一套估算口径，避免出现"日志说还能放、压缩却判超限"的分歧。
qint64 estimateContextTokens(const QJsonValue& value);
// 一个完整请求体（messages/input、tools、输出上限）是否还在 maxTokens 预算内。
// 摘要请求复用主请求前缀前要先过这一关，超预算时回退到分块压缩。
bool contextRequestFits(const QJsonObject& request, bool responses, int maxTokens);

ContextCompaction prepareContext(QJsonObject& request, bool responses, int maxTokens, const ContextSummary& saved);
QString           contextSummaryPrompt();
// 摘要请求的最终指令：接在"复用的主请求前缀"之后，作为最后一条 user 消息发出去。
// 与 contextSummaryPrompt() 的区别是它不再当 system 用，而是接在真实对话后面，所以措辞
// 写成"上面的对话"；同时要求只输出摘要、不调用工具（摘要请求可能沿用主请求的 tools）。
QString contextSummaryInstruction();
bool applyContextSummary(QJsonObject& request, bool responses, int maxTokens, const ContextCompaction& plan);

} // namespace mod::chatbot
