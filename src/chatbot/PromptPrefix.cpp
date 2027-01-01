// SPDX-License-Identifier: GPL-3.0-only

#include "chatbot/PromptPrefix.h"

#include "chatbot/ContextBudget.h"

#include <QCryptographicHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>

#include <cstdio>

namespace mod::chatbot {
namespace {

// 内联附件（data: base64 图片/音频、PDF 的 file_data）会让单条消息变成 MB 级字符串。
// 前缀日志只需要判断"是不是同一条消息"，不必逐字节校验这些载荷：超过这个长度的字符串
// 折叠成 <long:字符数>，长度变化仍然能发现，同时避免每次请求都哈希整段 base64。
constexpr int kMaxLiteralChars = 4096;

QJsonValue foldLongStrings(const QJsonValue& value, int depth) {
    if (depth > 8) return QJsonValue(QStringLiteral("<depth-limit>"));
    if (value.isString()) {
        const QString text = value.toString();
        if (text.size() <= kMaxLiteralChars) return value;
        return QJsonValue(QStringLiteral("<long:%1>").arg(text.size()));
    }
    if (value.isArray()) {
        QJsonArray folded;
        for (const auto& item : value.toArray()) folded.append(foldLongStrings(item, depth + 1));
        return folded;
    }
    if (value.isObject()) {
        QJsonObject       folded;
        const QJsonObject object = value.toObject();
        for (auto it = object.constBegin(); it != object.constEnd(); ++it)
            folded.insert(it.key(), foldLongStrings(it.value(), depth + 1));
        return folded;
    }
    return value;
}

QByteArray digestOfValue(const QJsonValue& value) {
    const QJsonValue folded = foldLongStrings(value, 0);
    QByteArray       bytes;
    if (folded.isObject()) bytes = QJsonDocument(folded.toObject()).toJson(QJsonDocument::Compact);
    else if (folded.isArray()) bytes = QJsonDocument(folded.toArray()).toJson(QJsonDocument::Compact);
    else bytes = folded.toString().toUtf8();
    // 只留 8 字节：日志只打 8 位十六进制，64 位足够区分"是不是同一条"，也省内存。
    return QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).left(8);
}

QString shortHash(const QByteArray& digest) {
    // 手写十六进制而不是 QString::fromLatin1(digest.toHex())：Qt 5.15 的该重载会内联出一次
    // strlen 检查，GCC 对 8 字节的小数组会误报 -Wstringop-overread，没必要让构建日志变吵。
    static const char kHexDigits[] = "0123456789abcdef";
    QString           result;
    result.reserve(digest.size() * 2);
    for (const char byte : digest) {
        const auto value = static_cast<unsigned char>(byte);
        result.append(QLatin1Char(kHexDigits[value >> 4]));
        result.append(QLatin1Char(kHexDigits[value & 0x0f]));
    }
    return result;
}

} // namespace

QByteArray PromptPrefixTracker::digestOf(const QJsonValue& value) { return digestOfValue(value); }

void PromptPrefixTracker::reset() {
    m_valid = false;
    m_sessionId.clear();
    m_route.clear();
    m_systemDigest.clear();
    m_toolsDigest.clear();
    m_messageDigests.clear();
}

PrefixDiff PromptPrefixTracker::observe(
    const QString&    sessionId,
    const QString&    route,
    const QJsonArray& messages,
    const QJsonValue& tools
) {
    PrefixDiff diff;
    diff.totalCount = messages.size();

    // Single pass: compute per-message digest and estimated token count together.
    QVector<QByteArray> currentDigests;
    QVector<qint64>     currentTokens;
    currentDigests.reserve(messages.size());
    currentTokens.reserve(messages.size());
    qint64     messagesTokens = 0;
    QByteArray systemDigest;
    bool       foundSystem = false;
    for (int i = 0; i < messages.size(); ++i) {
        const QJsonValue msg    = messages.at(i);
        const QByteArray digest = digestOf(msg);
        const qint64     tokens = estimateContextTokens(msg);
        currentDigests.append(digest);
        currentTokens.append(tokens);
        messagesTokens += tokens;
        if (!foundSystem) {
            const QString role = msg.toObject().value(QLatin1String("role")).toString();
            if (role == QLatin1String("system") || role == QLatin1String("developer")) {
                systemDigest = digest;
                foundSystem  = true;
            }
        }
    }
    const qint64     toolsTokens = estimateContextTokens(tools);
    const QByteArray toolsDigest = tools.isArray() && !tools.toArray().isEmpty() ? digestOf(tools) : QByteArray();
    diff.totalTokens             = messagesTokens + toolsTokens;

    diff.systemHash         = shortHash(systemDigest);
    diff.toolsHash          = shortHash(toolsDigest);
    diff.previousSystemHash = shortHash(m_systemDigest);
    diff.previousToolsHash  = shortHash(m_toolsDigest);

    if (m_valid && m_sessionId == sessionId && m_route == route) {
        diff.hasPrevious   = true;
        diff.previousCount = m_messageDigests.size();
        diff.systemChanged = m_systemDigest != systemDigest;
        diff.toolsChanged  = m_toolsDigest != toolsDigest;
        diff.appendOnly    = true;
        for (int i = 0; i < currentDigests.size() && i < m_messageDigests.size(); ++i) {
            if (currentDigests.at(i) != m_messageDigests.at(i)) {
                diff.firstBreak = i;
                break;
            }
            ++diff.reusableCount;
        }
        if (diff.firstBreak >= 0) diff.appendOnly = false;
        else if (messages.size() < m_messageDigests.size()) diff.appendOnly = false; // 历史被截断
        else if (messages.size() == m_messageDigests.size()) diff.identical = true;
        // tools 排在消息之前：tools 变了，消息前缀也一定失效；system 同理。
        if (diff.toolsChanged || diff.systemChanged) {
            diff.reusableCount = 0;
            diff.firstBreak    = -1;
            diff.appendOnly    = false;
            diff.identical     = false;
        }
        if (diff.reusableCount > 0) {
            qint64 tokens = 0;
            for (int i = 0; i < diff.reusableCount; ++i) tokens += currentTokens.at(i);
            if (!diff.toolsChanged) tokens += toolsTokens;
            diff.reusableTokens = tokens;
        }
    }

    diff.totalTokens = qMax(diff.totalTokens, diff.reusableTokens);

    m_valid          = true;
    m_sessionId      = sessionId;
    m_route          = route;
    m_systemDigest   = systemDigest;
    m_toolsDigest    = toolsDigest;
    m_messageDigests = std::move(currentDigests);
    return diff;
}

PrefixDiffLog formatPrefixDiffLog(const PrefixDiff& diff, bool expectedRewrite) {
    if (!diff.hasPrevious) {
        return {
            PrefixLogLevel::Debug,
            "[CachePrefix] 首次请求，无可复用前缀（" + std::to_string(diff.totalCount) + " 条消息，≈"
                + std::to_string(diff.totalTokens) + " tok）",
        };
    }
    const qint64 lostTokens = qMax<qint64>(0, diff.totalTokens - diff.reusableTokens);
    if (expectedRewrite) {
        return {
            PrefixLogLevel::Info,
            "[CachePrefix] 压缩后前缀重建（预期）：其后约 " + std::to_string(lostTokens) + " tok 不在缓存内（共 "
                + std::to_string(diff.totalCount) + " 条消息）",
        };
    }
    if (diff.systemChanged) {
        return {
            PrefixLogLevel::Warn,
            "[CachePrefix] system prompt 变化（" + diff.previousSystemHash.toStdString() + " -> "
                + diff.systemHash.toStdString() + "），本轮前缀缓存全部失效",
        };
    }
    if (diff.toolsChanged) {
        return {
            PrefixLogLevel::Warn,
            "[CachePrefix] 工具定义变化（" + diff.previousToolsHash.toStdString() + " -> "
                + diff.toolsHash.toStdString() + "），本轮前缀缓存全部失效（开关切换或换模型）",
        };
    }
    if (diff.identical) {
        return {
            PrefixLogLevel::Info,
            "[CachePrefix] 与上次请求完全一致（重发），前缀可全复用 ≈ " + std::to_string(diff.totalTokens) + " tok",
        };
    }
    if (diff.appendOnly) {
        double rate = 0.0;
        if (diff.totalTokens > 0)
            rate = 100.0 * static_cast<double>(diff.reusableTokens) / static_cast<double>(diff.totalTokens);
        char buf[256];
        std::snprintf(
            buf,
            sizeof(buf),
            "[CachePrefix] msgs=%d 尾部追加 %d 条，可复用前缀 %d/%d 条 ≈ %lld/%lld tok（%.1f%%）",
            diff.totalCount,
            diff.totalCount - diff.previousCount,
            diff.reusableCount,
            diff.previousCount,
            static_cast<long long>(diff.reusableTokens),
            static_cast<long long>(diff.totalTokens),
            rate
        );
        return {PrefixLogLevel::Info, buf};
    }
    return {
        PrefixLogLevel::Warn,
        "[CachePrefix] 前缀在第 " + std::to_string(diff.firstBreak) + " 条消息处分叉（历史被改写），其后约 "
            + std::to_string(lostTokens) + " tok 无法命中",
    };
}

} // namespace mod::chatbot