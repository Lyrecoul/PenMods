// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "chatbot/Backend.h"

#include "chatbot/AttachmentManager.h"
#include "chatbot/MarkdownParser.h"
#include "chatbot/MathServerRuntime.h"
#include "common/Event.h"
#include "common/Utils.h"
#include "common/service/Logger.h"
#include "common/util/System.h"
#include "mod/Config.h"
#include "mod/Mod.h"
#include "shell/ShellCommandPolicy.h"
#include "shell/ShellPrivileges.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHttpMultiPart>
#include <QHttpPart>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMimeDatabase>
#include <QMutexLocker>
#include <QNetworkReply>
#include <QPointer>
#include <QProcess>
#include <signal.h>
#include <unistd.h>
#include <QProcessEnvironment>
#include <QQmlContext>
#include <QRegularExpression>
#include <QRunnable>
#include <QSaveFile>
#include <QTemporaryDir>
#include <QTextDocument>
#include <QTextCodec>
#include <QTextStream>
#include <QTimer>
#include <QUrl>
#include <QUuid>

#include <type_traits>
#include <utility>

#include <signal.h>
#include <sys/types.h>

#include <algorithm>
#include <cctype>
#include <climits>
#include <cmath>
#include <exception>
#include <set>

namespace mod::chatbot {
namespace {

template <typename Function>
class MarkdownTask final : public QRunnable {
public:
    explicit MarkdownTask(Function function) : m_function(std::move(function)) {}

    void run() override { m_function(); }

private:
    Function m_function;
};

template <typename Function>
QRunnable* makeMarkdownTask(Function&& function) {
    using Task = MarkdownTask<std::decay_t<Function>>;
    return new Task(std::forward<Function>(function));
}

} // namespace

// -----------------------------------------------------------------------
// Markdown → HTML
// -----------------------------------------------------------------------

QString ChatBot::markdownToHtml(const QString& markdown) {
    QTextDocument doc;
    QFont         defaultFont;
    defaultFont.setPixelSize(12);
    defaultFont.setFamily("OPPOSans, OPPOSans M, Microsoft YaHei, SimSun, Arial");
    doc.setDefaultFont(defaultFont);
    doc.setDefaultStyleSheet("body { line-height: 1; }");
    doc.setMarkdown(markdown);
    return doc.toHtml();
}

QVariantMap ChatBot::getApiCacheStats() const {
    const double totalRate = m_totalInputTokens > 0 ? 100.0 * static_cast<double>(m_totalCachedTokens)
                                                          / static_cast<double>(m_totalInputTokens)
                                                    : 0.0;
    const double lastRate = m_lastInputTokens > 0
                              ? 100.0 * static_cast<double>(m_lastCachedTokens) / static_cast<double>(m_lastInputTokens)
                              : 0.0;
    return {
        {"sampleCount",       QVariant::fromValue<qulonglong>(m_cacheSampleCount) },
        {"totalInputTokens",  QVariant::fromValue<qulonglong>(m_totalInputTokens) },
        {"totalCachedTokens", QVariant::fromValue<qulonglong>(m_totalCachedTokens)},
        {"totalRate",         totalRate                                           },
        {"lastInputTokens",   QVariant::fromValue<qulonglong>(m_lastInputTokens)  },
        {"lastCachedTokens",  QVariant::fromValue<qulonglong>(m_lastCachedTokens) },
        {"lastRate",          lastRate                                            }
    };
}

void ChatBot::resetApiCacheStats() {
    m_cacheSampleCount  = 0;
    m_totalInputTokens  = 0;
    m_totalCachedTokens = 0;
    m_lastInputTokens   = 0;
    m_lastCachedTokens  = 0;
    emit apiCacheStatsChanged();
}

QVariantMap ChatBot::getUsageStats() const {
    // 只读快照，按“当前会话”语义：last* 是本会话最近一次已完成请求，session* 是本会话累计。
    // 生成中不更新 last*，所以界面会保持上一轮完成的数值，等本轮 usage 到达再刷新。
    // 键名与 QML 的契约见 task-11：新老键都在，assistant-ui 直接按名字取。
    const auto found = m_sessionUsage.constFind(m_currentSessionId);
    if (found == m_sessionUsage.constEnd()) {
        return {
            {"inputTokens",         QVariant::fromValue<qulonglong>(0)},
            {"outputTokens",        QVariant::fromValue<qulonglong>(0)},
            {"cachedTokens",        QVariant::fromValue<qulonglong>(0)},
            {"cacheHitTokens",      QVariant::fromValue<qulonglong>(0)},
            {"cacheMissTokens",     QVariant::fromValue<qulonglong>(0)},
            {"totalInputTokens",    QVariant::fromValue<qulonglong>(0)},
            {"totalOutputTokens",   QVariant::fromValue<qulonglong>(0)},
            {"totalCachedTokens",   QVariant::fromValue<qulonglong>(0)},
            {"sessionInputTokens",  QVariant::fromValue<qulonglong>(0)},
            {"sessionCachedTokens", QVariant::fromValue<qulonglong>(0)},
            {"sessionCacheRate",    0.0                                },
            {"tokPerSec",           0.0                                },
            {"contextTokens",       QVariant::fromValue<qulonglong>(0) },
            {"maxContextSize",      m_maxContextSize                   },
            {"lastDurationMs",      QVariant::fromValue<qlonglong>(0)  }
        };
    }
    const auto& usage = *found;
    const double cacheRate = usage.sessionInputTokens > 0
                               ? 100.0 * static_cast<double>(usage.sessionCachedTokens)
                                     / static_cast<double>(usage.sessionInputTokens)
                               : 0.0;
    return {
        {"inputTokens",         QVariant::fromValue<qulonglong>(usage.lastInputTokens)   },
        {"outputTokens",        QVariant::fromValue<qulonglong>(usage.lastOutputTokens)  },
        {"cachedTokens",        QVariant::fromValue<qulonglong>(usage.lastCachedTokens)  },
        {"cacheHitTokens",      QVariant::fromValue<qulonglong>(usage.lastCacheHitTokens) },
        {"cacheMissTokens",     QVariant::fromValue<qulonglong>(usage.lastCacheMissTokens)},
        {"totalInputTokens",    QVariant::fromValue<qulonglong>(usage.sessionInputTokens) },
        {"totalOutputTokens",   QVariant::fromValue<qulonglong>(usage.sessionOutputTokens)},
        {"totalCachedTokens",   QVariant::fromValue<qulonglong>(usage.sessionCachedTokens)},
        {"sessionInputTokens",  QVariant::fromValue<qulonglong>(usage.sessionInputTokens) },
        {"sessionCachedTokens", QVariant::fromValue<qulonglong>(usage.sessionCachedTokens)},
        {"sessionCacheRate",    cacheRate                                               },
        {"tokPerSec",           usage.tokPerSec                                         },
        {"contextTokens",       QVariant::fromValue<qulonglong>(usage.lastContextTokens) },
        {"maxContextSize",      m_maxContextSize                                        },
        {"lastDurationMs",      QVariant::fromValue<qlonglong>(usage.lastDurationMs)     }
    };
}

// endpoint → 余额接口。DeepSeek 官方的余额固定在站点根（不带 /v1）；其它 OpenAI 兼容
// 网关把 endpoint 的操作路径（/chat/completions 等）剥掉得到 baseUrl，再拼 /user/balance。
QString ChatBot::balanceEndpoint() const {
    const QUrl endpoint(m_apiEndpoint);
    if (!endpoint.isValid() || endpoint.host().isEmpty()
        || !endpoint.scheme().startsWith(QStringLiteral("http"), Qt::CaseInsensitive))
        return QString();
    if (endpoint.host().compare(QStringLiteral("api.deepseek.com"), Qt::CaseInsensitive) == 0)
        return QStringLiteral("https://api.deepseek.com/user/balance");

    static const QStringList operationSuffixes = {
        QStringLiteral("/chat/completions"), QStringLiteral("/responses"), QStringLiteral("/messages"),
        QStringLiteral("/completions")
    };
    QString path = endpoint.path();
    for (const auto& suffix : operationSuffixes) {
        if (path.endsWith(suffix, Qt::CaseInsensitive)) {
            path.chop(suffix.size());
            break;
        }
    }
    while (path.endsWith(QLatin1Char('/'))) path.chop(1);
    QString base = endpoint.scheme() + QStringLiteral("://") + endpoint.host();
    if (endpoint.port() > 0) base += QLatin1Char(':') + QString::number(endpoint.port());
    return base + path + QStringLiteral("/user/balance");
}

QString ChatBot::formatBalance(const QByteArray& body) const {
    // 只解析金额字段；调用方保证原始响应不落日志（可能含账户信息）。
    const QJsonObject object = QJsonDocument::fromJson(body).object();
    if (object.isEmpty()) return QString();
    QStringList balances;
    for (const QJsonValue& value : object.value(QLatin1String("balance_infos")).toArray()) {
        const QJsonObject info  = value.toObject();
        const QString     total = info.value(QLatin1String("total_balance")).toVariant().toString();
        if (total.isEmpty()) continue;
        const QString currency = info.value(QLatin1String("currency")).toString();
        balances << (currency.isEmpty() ? total : total + QLatin1Char(' ') + currency);
    }
    if (balances.isEmpty()) {
        // 其它网关常见格式：{"balance":12.34,"currency":"USD"}，或包在 data 里。
        const QJsonObject data    = object.value(QLatin1String("data")).toObject();
        const QJsonObject source  = data.isEmpty() ? object : data;
        const QString     balance = source.value(QLatin1String("balance")).toVariant().toString();
        if (balance.isEmpty()) return QString();
        const QString currency = source.value(QLatin1String("currency")).toString();
        return currency.isEmpty() ? balance : balance + QLatin1Char(' ') + currency;
    }
    QString text = balances.join(QStringLiteral(" / "));
    const QJsonValue available = object.value(QLatin1String("is_available"));
    if (available.isBool() && !available.toBool()) text += QStringLiteral("（不可用）");
    return text;
}

void ChatBot::invalidateBalance() {
    bool changed = false;
    if (m_balanceReply) {
        QNetworkReply* reply = m_balanceReply;
        m_balanceReply       = nullptr;
        m_activeReplies.removeAll(reply);
        reply->disconnect(this);
        if (!reply->isFinished()) reply->abort();
        reply->deleteLater();
        changed = true;
    }
    m_balanceReplyKey.clear();
    if (m_balanceLoading) {
        m_balanceLoading = false;
        changed          = true;
    }
    if (m_balanceText != QStringLiteral("未获取到")) {
        m_balanceText = QStringLiteral("未获取到");
        changed       = true;
    }
    if (changed) emit balanceChanged();
}

void ChatBot::refreshBalance() {
    const QString url = balanceEndpoint();
    if (url.isEmpty() || m_apiKey.isEmpty()) {
        invalidateBalance();
        return;
    }

    const QString account = url + QLatin1Char('\n') + m_apiKey;
    if (m_balanceReply) {
        if (m_balanceReplyKey == account) return; // 同一账号已有一次查询在途
        // 账号切换后旧查询的结果不能发布，也不能挡住新账号的刷新。
        invalidateBalance();
    }

    QNetworkRequest request{QUrl(url)};
    request.setRawHeader("Authorization", QStringLiteral("Bearer %1").arg(m_apiKey).toUtf8());
    request.setRawHeader("Accept", "application/json");
    request.setRawHeader("User-Agent", "PenMods ChatBot/1.0");
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);

    // 余额只是展示信息：响应体必须在解析前限长，避免异常网关把整页内容读进内存。
    constexpr qint64 kMaxBalanceBytes = 16 * 1024;
    m_balanceLoading = true;
    emit balanceChanged();
    m_balanceReply    = m_networkManager->get(request);
    m_balanceReplyKey = account;
    m_activeReplies.append(m_balanceReply);
    auto* reply = m_balanceReply;
    reply->setReadBufferSize(kMaxBalanceBytes + 1);
    connect(reply, &QNetworkReply::readyRead, this, [reply] {
        if (reply->bytesAvailable() > kMaxBalanceBytes) reply->abort();
    });
    // 10 秒超时：余额只是展示信息，不能拖住页面或堆积请求。
    QTimer::singleShot(10000, reply, [reply] {
        if (!reply->isFinished()) reply->abort();
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply, url, key = m_apiKey] {
        if (m_balanceReply != reply) {
            reply->deleteLater();
            return;
        }
        m_activeReplies.removeAll(reply);
        m_balanceReply    = nullptr;
        m_balanceReplyKey.clear();
        m_balanceLoading = false;
        const bool sameAccount = url == balanceEndpoint() && key == m_apiKey;
        const bool bodyFits    = reply->bytesAvailable() <= kMaxBalanceBytes;
        const bool ok          = sameAccount && reply->error() == QNetworkReply::NoError && bodyFits;
        const QString errorText = reply->errorString();
        const QString text      = ok ? formatBalance(reply->readAll()) : QString();
        reply->deleteLater();
        if (!sameAccount) {
            // 请求期间账号已切换：丢弃旧结果，展示值保持“未获取到”。
            m_balanceText = QStringLiteral("未获取到");
            emit balanceChanged();
            return;
        }
        // 失败静默：界面显示“未获取到”，日志最多留一条 debug（不含密钥/响应体）。
        if (!ok) debug("余额查询失败: {}", bodyFits ? errorText.toStdString() : "响应体超过上限");
        m_balanceText = text.isEmpty() ? QStringLiteral("未获取到") : text;
        emit balanceChanged();
    });
}

void ChatBot::noteFirstToken() {
    if (m_firstTokenMs >= 0 || !m_requestTimer.isValid()) return;
    m_firstTokenMs = m_requestTimer.elapsed();
}

void ChatBot::stageApiUsage(const QJsonObject& usage) {
    // 只保存最新快照：生成中的 usage 可能是临时值，成功完成后才统一提交。
    if (!usage.isEmpty()) m_pendingUsage = usage;
}

void ChatBot::commitApiUsage() {
    if (m_usageCommitted || m_pendingUsage.isEmpty()) return;
    m_usageCommitted = true;
    const QJsonObject usage = m_pendingUsage;
    m_pendingUsage          = QJsonObject();
    quint64 input = static_cast<quint64>(usage["prompt_tokens"].toVariant().toULongLong());
    if (input == 0) input = static_cast<quint64>(usage["input_tokens"].toVariant().toULongLong());

    quint64           cached        = 0;
    const QJsonObject promptDetails = usage["prompt_tokens_details"].toObject();
    const QJsonObject inputDetails  = usage["input_tokens_details"].toObject();
    cached                          = static_cast<quint64>(promptDetails["cached_tokens"].toVariant().toULongLong());
    if (cached == 0) cached = static_cast<quint64>(inputDetails["cached_tokens"].toVariant().toULongLong());

    const quint64 cacheHit  = static_cast<quint64>(usage["prompt_cache_hit_tokens"].toVariant().toULongLong());
    const quint64 cacheMiss = static_cast<quint64>(usage["prompt_cache_miss_tokens"].toVariant().toULongLong());
    if (cacheHit > 0 || cacheMiss > 0) {
        cached = cacheHit;
        input  = cacheHit + cacheMiss;
    }

    const quint64 cacheRead     = static_cast<quint64>(usage["cache_read_input_tokens"].toVariant().toULongLong());
    const quint64 cacheCreation = static_cast<quint64>(usage["cache_creation_input_tokens"].toVariant().toULongLong());
    if (cacheRead > 0 || cacheCreation > 0) {
        cached  = cacheRead;
        input  += cacheRead + cacheCreation;
    }

    // usageStats 属性：输出 token 从 completion_tokens（Chat Completions）或
    // output_tokens（Responses / Anthropic 兼容）解析；tokPerSec 用"首个 token 之后"
    // 的生成耗时算，避免把网络等待算进速度里。input 为 0 的网关也要记录输出。
    quint64 output = static_cast<quint64>(usage["completion_tokens"].toVariant().toULongLong());
    if (output == 0) output = static_cast<quint64>(usage["output_tokens"].toVariant().toULongLong());
    if (input != 0 || cached != 0 || output != 0) {
        const quint64 inputForStats = input > cached ? input : cached;
        quint64       hit           = cacheHit;
        quint64       miss          = cacheMiss;
        if (hit == 0 && miss == 0) {
            hit  = cached;
            miss = inputForStats > cached ? inputForStats - cached : 0;
        }
        // 按会话累计：记录挂在发起该请求的会话上（请求期间切会话也不会记错）。
        const QString usageSessionId = m_responseSessionId.isEmpty() ? m_currentSessionId : m_responseSessionId;
        auto&         sessionUsage   = m_sessionUsage[usageSessionId];
        const qint64  elapsed = m_requestTimer.isValid() ? static_cast<qint64>(m_requestTimer.elapsed()) : 0;
        const qint64  generation =
            (m_firstTokenMs >= 0 && elapsed > m_firstTokenMs) ? elapsed - m_firstTokenMs : elapsed;

        sessionUsage.lastInputTokens     = inputForStats;
        sessionUsage.lastOutputTokens    = output;
        sessionUsage.lastCachedTokens    = cached;
        sessionUsage.lastCacheHitTokens  = hit;
        sessionUsage.lastCacheMissTokens = miss;
        sessionUsage.lastContextTokens   = inputForStats;
        sessionUsage.tokPerSec           = (generation > 0 && output > 0)
                                               ? static_cast<double>(output) * 1000.0 / static_cast<double>(generation)
                                               : 0.0;
        sessionUsage.lastDurationMs      = elapsed;
        sessionUsage.sessionInputTokens  += inputForStats;
        sessionUsage.sessionOutputTokens += output;
        sessionUsage.sessionCachedTokens += cached;
        if (usageSessionId == m_currentSessionId) emit usageStatsChanged();
    }

    if (input == 0 && cached == 0) return;
    if (input < cached) input = cached;

    m_lastInputTokens    = input;
    m_lastCachedTokens   = cached;
    m_totalInputTokens  += input;
    m_totalCachedTokens += cached;
    ++m_cacheSampleCount;

    const double lastRate  = input > 0 ? 100.0 * static_cast<double>(cached) / static_cast<double>(input) : 0.0;
    const double totalRate = m_totalInputTokens > 0 ? 100.0 * static_cast<double>(m_totalCachedTokens)
                                                          / static_cast<double>(m_totalInputTokens)
                                                    : 0.0;
    info(
        "API 缓存: 本次 {}/{} tokens ({:.1f}%), 累计 {}/{} ({:.1f}%), 样本 {}",
        cached,
        input,
        lastRate,
        m_totalCachedTokens,
        m_totalInputTokens,
        totalRate,
        m_cacheSampleCount
    );
    emit apiCacheStatsChanged();
}

void ChatBot::parseMarkdownAsync(const QString& markdown, const QString& requestId, bool html) {
    if (requestId.isEmpty()) return;
    {
        QMutexLocker lock(&m_markdownRequestsMutex);
        m_markdownRequests.insert(requestId);
    }

    QPointer<ChatBot> guard(this);
    m_markdownPool.start(
        makeMarkdownTask([guard, markdown, requestId, html]() {
            if (!guard) return;
            {
                QMutexLocker lock(&guard->m_markdownRequestsMutex);
                if (!guard->m_markdownRequests.contains(requestId)) return;
            }

            const QString blocksJson =
                html ? guard->markdownToHtml(markdown)
                     : QString::fromUtf8(QJsonDocument(MarkdownParser::parse(markdown)).toJson(QJsonDocument::Compact));
            if (!guard) return;
            {
                QMutexLocker lock(&guard->m_markdownRequestsMutex);
                if (!guard->m_markdownRequests.remove(requestId)) return;
            }
            QMetaObject::invokeMethod(
                guard.data(),
                [guard, requestId, blocksJson, html]() {
                    if (!guard) return;
                    if (html) emit guard->markdownHtmlParsed(requestId, blocksJson);
                    else emit guard->markdownParsed(requestId, blocksJson);
                },
                Qt::QueuedConnection
            );
        }),
        1
    );
}

void ChatBot::cancelMarkdownParse(const QString& requestId) {
    if (requestId.isEmpty()) return;
    QMutexLocker lock(&m_markdownRequestsMutex);
    m_markdownRequests.remove(requestId);
}

// -----------------------------------------------------------------------
// 构造函数
// -----------------------------------------------------------------------

ChatBot::ChatBot()
: Logger("ChatBot"),
  m_networkManager(new QNetworkAccessManager(this)),
  m_apiKey(""),
  m_apiEndpoint("https://api.deepseek.com/v1/chat/completions"),
  m_model("deepseek-flash"),
  m_temperature(0.7),
  m_defaultPrompt("你是一个有用的助手，使用中文回复用户的问题。"),
  m_isStreaming(true),
  m_extraParams(json::object()),
  m_currentStreamBuffer(""),
  m_responseBuffer("") {
    m_markdownPool.setMaxThreadCount(1);
    m_markdownPool.setExpiryTimeout(10000);
    m_sessionSavePool.setMaxThreadCount(1);
    m_sessionSavePool.setExpiryTimeout(10000);
    m_saveTimer = new QTimer(this);
    m_saveTimer->setSingleShot(true);
    m_saveTimer->setInterval(800);
    connect(m_saveTimer, &QTimer::timeout, this, &ChatBot::flushSessions);
    connect(&Event::getInstance(), &Event::beforeUiInitialization, this, [this](QQuickView&, QQmlContext*) {
        connect(
            QCoreApplication::instance(),
            &QCoreApplication::aboutToQuit,
            this,
            &ChatBot::finishSessionSaves,
            Qt::UniqueConnection
        );
    });
    info("ChatBot 初始化完成");

    auto& config = mod::Config::getInstance();
    json  aiCfg  = config.read("ai");
    if (aiCfg.is_object()) {
        m_isStreaming            = aiCfg.value("streaming", true);
        const QString renderMode = QString::fromStdString(aiCfg.value("bubble_render_mode", std::string("full")));
        if (renderMode == "full" || renderMode == "basic" || renderMode == "plain") m_bubbleRenderMode = renderMode;
    }
    initAssistantPreferences();

    connect(&Event::getInstance(), &Event::beforeUiInitialization, [this](QQuickView& view, QQmlContext* context) {
        context->setContextProperty("chatbot", this);
    });

    initModels();
    initPrompts();
    initSearch();
    initShellTool();
    initMathRender();
    initSessions();
    connect(this, &ChatBot::messagesChanged, this, &ChatBot::toolStatesChanged);
    connect(this, &ChatBot::errorOccurred, this, [this](const QString& reason) {
        finishOutstandingTools("error", reason);
        persistPartialResponse();
    });
    connect(this, &ChatBot::webSearchStarted, this, [this](const QString& id, const QString& query) {
        updateTool(id, "running", "正在搜索：" + query);
    });
    connect(this, &ChatBot::shellCommandPending, this, [this](const QString& id, const QString& command) {
        updateTool(id, "pending", "请求执行：" + command, command);
    });
    connect(this, &ChatBot::shellCommandStarted, this, [this](const QString& id, const QString& command) {
        updateTool(id, "running", "正在执行：" + command, command);
    });
    connect(this, &ChatBot::webSearchFinished, this,
            [this](const QString& id, bool ok, const QString& summary, const QString& result) {
        updateTool(id, ok ? "done" : "error", (ok ? "搜索完成：" : "搜索失败：") + summary, result);
    });
    connect(this, &ChatBot::shellCommandFinished, this,
            [this](const QString& id, bool ok, const QString& summary, const QString& result) {
        updateTool(id, ok ? "done" : "error", (ok ? "执行完成：" : "执行失败：") + summary, result);
    });
}

ChatBot::~ChatBot() {
    cancelTitleRequest();
    invalidateBalance();
    finishSessionSaves();
    // 清理排队/待确认/正在执行的 shell 命令；进程组 kill 在 cleanupShellExec 中处理。
    m_pendingShellExecs.clear();
    m_queuedShellExecs.clear();
    const auto activeKeys = m_activeShellExecs.keys();
    for (const auto& key : activeKeys) cleanupShellExec(key);
}

// -----------------------------------------------------------------------
// 配置重载
// -----------------------------------------------------------------------

void ChatBot::reloadConfig() {
    applyAiConfigReload();
    info("配置已重载");
    showToast("配置已重载");
}

// 仅重读 ai 配置并刷新内存状态；不创建任何新连接/单例，供 reloadConfig 与 resetService 复用。
void ChatBot::applyAiConfigReload() {
    cancelTitleRequest();
    auto& config = mod::Config::getInstance();
    config.reload();
    emit autoTitleSettingsChanged();

    json aiCfg = config.read("ai");
    if (aiCfg.is_object()) {
        bool old      = m_isStreaming;
        m_isStreaming = aiCfg.value("streaming", true);
        if (old != m_isStreaming) emit isStreamingChanged();

        const QString renderMode = QString::fromStdString(aiCfg.value("bubble_render_mode", std::string("full")));
        const QString normalizedMode =
            (renderMode == "full" || renderMode == "basic" || renderMode == "plain") ? renderMode : "full";
        if (m_bubbleRenderMode != normalizedMode) {
            m_bubbleRenderMode = normalizedMode;
            emit bubbleRenderModeChanged();
        }
    }
    initAssistantPreferences();

    initModels();
    initPrompts();
    initSearch();
    initShellTool();
    initMathRender();

    emit apiKeyChanged();
    emit apiEndpointChanged();
    emit modelChanged();
    emit temperatureChanged();
    emit defaultPromptChanged();
    emit modelsChanged();
    emit promptsChanged();
}

void ChatBot::sanitizeConfig() {
    cancelTitleRequest();
    auto& config = mod::Config::getInstance();
    config.sanitize();
    config.reload();
    emit autoTitleSettingsChanged();

    json aiCfg = config.read("ai");
    if (aiCfg.is_object()) {
        bool old      = m_isStreaming;
        m_isStreaming = aiCfg.value("streaming", true);
        if (old != m_isStreaming) emit isStreamingChanged();
    }
    initAssistantPreferences();

    initModels();
    initPrompts();
    initSearch();
    initShellTool();
    initMathRender();

    emit apiKeyChanged();
    emit apiEndpointChanged();
    emit modelChanged();
    emit temperatureChanged();
    emit defaultPromptChanged();
    emit modelsChanged();
    emit promptsChanged();
    info("配置已清洗");
    showToast("配置已清洗");
}

// -----------------------------------------------------------------------
// 助手偏好（工具开关 / 简洁模式 / reasoning effort）
// -----------------------------------------------------------------------

void ChatBot::initAssistantPreferences() {
    json aiCfg = mod::Config::getInstance().read("ai");
    if (!aiCfg.is_object()) aiCfg = json::object();
    // 缺 key 一律用默认值（旧配置没有这两项时保持原行为：工具开启、详细模式），
    // 不用 value() 以免配置节损坏时抛异常。
    bool toolsEnabled = true;
    const auto toolsIt = aiCfg.find("tools_enabled");
    if (toolsIt != aiCfg.end() && toolsIt->is_boolean()) toolsEnabled = toolsIt->get<bool>();
    bool compactMode = false;
    const auto compactIt = aiCfg.find("compact_mode");
    if (compactIt != aiCfg.end() && compactIt->is_boolean()) compactMode = compactIt->get<bool>();

    if (m_toolsEnabled != toolsEnabled) {
        m_toolsEnabled = toolsEnabled;
        emit toolsEnabledChanged();
    }
    if (m_compactMode != compactMode) {
        m_compactMode = compactMode;
        emit compactModeChanged();
    }
}

void ChatBot::persistAssistantPreferences() {
    json aiCfg = mod::Config::getInstance().read("ai");
    if (!aiCfg.is_object()) aiCfg = json::object();
    // 只覆盖这两个 key，其余 ai 配置（模型/搜索/Shell 等）原样保留。
    aiCfg["tools_enabled"] = m_toolsEnabled;
    aiCfg["compact_mode"]  = m_compactMode;
    if (!mod::Config::getInstance().write("ai", aiCfg)) {
        warn("助手偏好写入失败（ai 配置节不可写），本次修改仅保留在内存中");
    }
}

void ChatBot::setToolsEnabled(bool enabled) {
    if (m_toolsEnabled == enabled) return;
    m_toolsEnabled = enabled;
    persistAssistantPreferences();
    emit toolsEnabledChanged();
    info("工具调用总开关已{}（只影响后续请求，已有历史不变）", enabled ? "开启" : "关闭");
}

void ChatBot::setCompactMode(bool compact) {
    if (m_compactMode == compact) return;
    m_compactMode = compact;
    persistAssistantPreferences();
    emit compactModeChanged();
    info("对话展示模式已切换为{}", compact ? "简洁" : "详细");
}


// -----------------------------------------------------------------------
// 消息序列化（OpenAI 格式）
// -----------------------------------------------------------------------

namespace {

// 工具调用参数必须是合法 JSON 对象字符串。流式中断/旧版本落库可能留下空串或半截 JSON，
// 严格实现的服务端（DeepSeek 官方、部分中转网关）会校验历史里的 arguments 并直接回
// 400 bad request——而且这条历史会让该会话永远发不出去。这里统一成可发送的形式：
// 解析不了就退化成 "{}"（唯一语义中性的合法参数），保住这条调用和它的工具结果。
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

// tool_calls 条目按 OpenAI 规范只保留 id/type/function，并逐项校验：空 id 无法和
// tool 结果配对，空函数名会被严格服务端拒绝，服务端附加字段（index 等）也会让按
// schema 校验的网关 400。返回清理后的数组，repaired 记录改动次数（只用于日志）。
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

// tool 结果只接受字符串；空结果补一句占位（空的 tool content 有些服务端不接受，
// 也会让模型以为工具没返回任何东西）。数组/对象形式的历史结果折叠成文本。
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

} // namespace

QJsonObject ChatBot::messageToJson(const MessageData& msg) const {
    QJsonObject obj;
    obj["role"] = msg.role;

    if (msg.role == "tool") {
        // tool 消息只按规范带 tool_call_id/content；缺 id 的条目会在
        // normalizeToolMessageSequence 里作为孤立结果丢弃（历史本身不动）。
        obj["tool_call_id"] = msg.toolCallId.trimmed();
        obj["content"]      = normalizedToolContent(QJsonValue(msg.content), nullptr);
        return obj;
    }

    if (!msg.toolCallsJson.isEmpty()) {
        const QJsonDocument tcDoc = QJsonDocument::fromJson(msg.toolCallsJson.toUtf8());
        if (tcDoc.isArray()) {
            int              repaired = 0;
            const QJsonArray calls    = normalizedToolCalls(tcDoc.array(), &repaired);
            // 空数组不是合法的 tool_calls 字段值：部分网关会对 "tool_calls": [] 直接 400。
            if (!calls.isEmpty()) obj["tool_calls"] = calls;
        }
    }

    if (msg.isMultimodal() && msg.role == "user") {
        QJsonArray contentArr;
        for (const auto& part : msg.parts) {
            // 活动模型不支持视觉时不发历史里的图（视觉代理下原图仅本地查看，发给文字模型会被拒）。
            if (part.type == "file" && part.mimeType != "application/pdf") continue;
            if (part.type == "image_url" && !m_capVision) continue;
            if (part.type == "input_audio" && !getCapAudio()) continue;
            QJsonObject p;
            p["type"] = part.type;
            if (part.type == "text") {
                p["text"] = part.text;
            } else if (part.type == "file") {
                // Internal reference. Resolve it to the active provider's PDF format before POSTing.
                p = {{"type", "penmods_pdf"}, {"path", part.localPath}, {"filename", part.name}};
            } else if (part.type == "image_url") {
                const QString url = AttachmentManager::requestUrl(part);
                // 附件被删/搬走后 requestUrl 返回空串，发空 url 会让本会话后续每条请求都 400，宁可少发。
                if (url.isEmpty()) continue;
                QJsonObject imgUrl;
                imgUrl["url"]  = url;
                p["image_url"] = imgUrl;
            } else if (part.type == "input_audio") {
                QJsonObject audio;
                audio["data"]    = part.data;
                audio["format"]  = part.format;
                p["input_audio"] = audio;
            }
            contentArr.append(p);
        }
        obj["content"] = contentArr.isEmpty() ? QJsonValue(msg.content) : QJsonValue(contentArr);
    } else {
        obj["content"] = msg.content;
    }

    return obj;
}

// -----------------------------------------------------------------------
// 构建 API messages 数组
// -----------------------------------------------------------------------

namespace {
void normalizeToolMessageSequence(QJsonArray& messages);
} // namespace

QJsonArray ChatBot::buildApiMessages(
    const QVector<MessageData>& history,
    const QString&              userText,
    const QVector<MessagePart>& userParts
) {
    QJsonArray messages;

    // system prompt
    QJsonObject sysMsg;
    sysMsg["role"]    = "system";
    sysMsg["content"] = m_defaultPrompt;
    messages.append(sysMsg);

    // history
    for (const auto& msg : history) {
        if (msg.role == "assistant" && msg.content.isEmpty() && msg.toolCallsJson.isEmpty() && msg.parts.isEmpty())
            continue;
        messages.append(messageToJson(msg));
    }

    // new user message
    MessageData userMsg;
    userMsg.role  = "user";
    userMsg.parts = userParts;
    if (userParts.isEmpty()) {
        userMsg.content = userText;
    } else {
        // prepend text part if userText is non-empty
        if (!userText.isEmpty()) {
            MessagePart textPart;
            textPart.type = "text";
            textPart.text = userText;
            userMsg.parts.prepend(textPart);
        }
    }
    messages.append(messageToJson(userMsg));

    normalizeToolMessageSequence(messages);

    return messages;
}

QJsonArray ChatBot::buildApiMessagesFromHistory() {
    QJsonArray  apiMessages;
    QJsonObject sysMsg;
    sysMsg["role"]    = "system";
    sysMsg["content"] = m_defaultPrompt;
    apiMessages.append(sysMsg);
    for (const auto& msg : currentMessages()) {
        if (msg.role == "assistant" && msg.content.isEmpty() && msg.toolCallsJson.isEmpty() && msg.parts.isEmpty())
            continue;
        apiMessages.append(messageToJson(msg));
    }
    normalizeToolMessageSequence(apiMessages);
    return apiMessages;
}

// -----------------------------------------------------------------------
// 会话辅助
// -----------------------------------------------------------------------

QVector<MessageData>&       ChatBot::currentMessages() { return m_sessions[m_currentSessionId].messages; }
const QVector<MessageData>& ChatBot::currentMessages() const {
    auto it = m_sessions.find(m_currentSessionId);
    Q_ASSERT(it != m_sessions.end());
    return it->messages;
}

void ChatBot::ensureCurrentSession() {
    if (m_currentSessionId.isEmpty() || !m_sessions.contains(m_currentSessionId)) {
        if (m_sessions.isEmpty()) {
            createSession("新对话");
        } else {
            m_currentSessionId = m_sessions.firstKey();
        }
    }
}

QString ChatBot::sessionsFilePath() {
    if (m_sessionsPath.isEmpty()) {
        m_sessionsPath =
            QString::fromStdString((mod::util::getStateDirectory() + "sessions.json").toStdString());
    }
    return m_sessionsPath;
}

// -----------------------------------------------------------------------
// 序列化 / 反序列化 MessageData ↔ JSON（sessions.json）
// -----------------------------------------------------------------------

static json messageDataToJson(const MessageData& msg) {
    json obj;
    obj["messageId"] = msg.messageId.toStdString();
    if (!msg.toolStates.isEmpty())
        obj["toolStates"] = json::parse(QJsonDocument::fromVariant(msg.toolStates).toJson().toStdString());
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

static MessageData messageDataFromJson(const json& obj) {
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

// 工具调用被取消或未完成时的占位结果
static QString pendingToolResultText() {
    return QStringLiteral("该工具调用已被用户取消或未完成，请直接根据已有信息继续回答，不要重复调用该工具。");
}

static bool sanitizeMessageHistory(MessageData& msg) {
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

// 修复历史里损坏的工具调用组。在加载会话时跑，把磁盘上已经坏了的历史就地洗干净
// （只清理工具调用脚手架，用户/模型正文一律保留）：空 id、空函数名、非法 arguments、
// 跨消息重复的 tool_call_id 都是服务端 400 的来源，而且会让整个会话永远发不出去。
static bool normalizeHistoryMessages(QVector<MessageData>& messages, int* droppedOrphans = nullptr) {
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
            const QJsonObject call = callValue.toObject();
            const QString     id   = call.value(QLatin1String("id")).toString().trimmed();
            const QJsonObject function = call.value(QLatin1String("function")).toObject();
            const QString     name     = function.value(QLatin1String("name")).toString().trimmed();
            if (id.isEmpty() || seenIds.contains(id) || name.isEmpty()) {
                changed = true;
                continue;
            }
            seenIds.insert(id);

            bool          argumentsRepaired = false;
            const QString arguments = normalizedToolArguments(function.value(QLatin1String("arguments")),
                                                              &argumentsRepaired);
            if (argumentsRepaired) changed = true;
            QJsonObject cleanedCall{
                {"id",       id                                                                              },
                {"type",     "function"                                                                      },
                {"function",
                 QJsonObject{{"name", name}, {"arguments", arguments}}}
            };
            if (cleanedCall != call) changed = true;

            // 不同中转/不同轮次可能复用同一个 tool_call_id；严格网关按重复 id 拒绝整条请求，
            // 这里给后来的调用换一个唯一 id，并把属于它的 tool 结果一起改名。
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
            // 多余的结果（宿主调用已失效/重复）被丢弃，计入加载日志里的孤立结果数。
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

// -----------------------------------------------------------------------
// 保存 sessions.json
// -----------------------------------------------------------------------

// QVector can detach on a non-const read. Compare values before treating a new backing store as a conversation edit.
static bool sameConversation(const QVector<MessageData>& left, const QVector<MessageData>& right) {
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

namespace {

// 历史列表展示的"实际对话消息数"：只统计用户消息和带正文/附件的 AI 回答。
// role=tool 的工具结果与只承载 tool_calls 的 assistant 行是协议脚手架，一次工具批次就能
// 顶出好几条；按它们计数会让长会话的数字虚高，历史列表也就反映不出真实的对话轮次。
int conversationMessageCount(const QVector<MessageData>& messages) {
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

} // namespace

void ChatBot::saveSessions() {
    bool changed = false;
    for (auto it = m_sessions.begin(); it != m_sessions.end(); ++it) {
        const auto old = m_observedMessages.constFind(it.key());
        if (old == m_observedMessages.constEnd() ? !it->messages.isEmpty()
                                                 : !sameConversation(old.value(), it->messages)) {
            it->lastConversationAt = QDateTime::currentDateTime().toString(Qt::ISODate);
            changed                = true;
        }
        m_observedMessages[it.key()] = it->messages;
    }
    if (changed) emit sessionsChanged();
    m_sessionsDirty = true;
    // Before QCoreApplication exists, there is no timer dispatcher.
    if (!QCoreApplication::instance()) return;
    m_saveTimer->start();
}

void ChatBot::flushSessions() {
    m_saveTimer->stop();
    if (!m_sessionsDirty || m_sessionSaveRunning) return;
    m_sessionsDirty      = false;
    m_sessionSaveRunning = true;
    // Qt containers are implicitly shared: no JSON conversion or history walk on the UI thread.
    const auto snapshot = m_sessions;
    const auto activeId = m_currentSessionId;
    const auto path     = sessionsFilePath();
    m_sessionSavePool.start(new MarkdownTask([this, snapshot, activeId, path] {
        const bool ok = writeSessions(snapshot, activeId, path);
        QMetaObject::invokeMethod(
            this,
            [this, ok] {
                m_sessionSaveRunning = false;
                if (!ok) m_sessionsDirty = true;
                if (m_sessionsDirty) m_saveTimer->start();
            },
            Qt::QueuedConnection
        );
    }));
}

bool ChatBot::finishSessionSaves() {
    m_saveTimer->stop();
    m_sessionSavePool.waitForDone();
    // Completion callbacks need the event loop; shutdown drains synchronously instead.
    m_sessionSaveRunning = false;
    // Retry the latest snapshot even if a worker failed before its queued completion was delivered.
    const bool ok = writeSessions(m_sessions, m_currentSessionId, sessionsFilePath());
    if (ok) m_sessionsDirty = false;
    return ok;
}

bool ChatBot::writeSessions(const QMap<QString, SessionData>& sessions, const QString& activeId, const QString& path) {
    if (m_sessionStoreReadFailed) return false;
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
        root["activeSessionId"] = sessions.contains(activeId) && !sessions[activeId].messages.isEmpty()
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
                name =
                    QString::fromLatin1(
                        QCryptographicHash::hash(QByteArray::fromStdString(payload), QCryptographicHash::Sha256).toHex()
                    )
                    + ".json";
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
        for (const auto& name : files.values()) keep.insert(name);
        keep.unite(m_retainedSessionFiles);
        for (auto it = m_sessionFiles.constBegin(); it != m_sessionFiles.constEnd(); ++it)
            if (!sessions.contains(it.key())) keep.insert(it.value());
        for (auto it = m_persistedSessions.constBegin(); it != m_persistedSessions.constEnd(); ++it)
            if (!sessions.contains(it.key())) keep.remove(m_sessionFiles.value(it.key()));
        if (m_sessionGcBlocked) {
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

// -----------------------------------------------------------------------
// 加载 sessions.json
// -----------------------------------------------------------------------

// 反序列化并归一化一条会话，返回是否改写过内容（需要重新落盘）。
// 只处理一条会话：坏 JSON、字段类型不符、超长都由调用方捕获，不能影响其它会话。
bool ChatBot::loadSession(const json& sessionObj, const QString& fileName) {
    bool        sanitized = false;
    SessionData session;
    session.id        = QString::fromStdString(sessionObj.value("id", ""));
    session.title     = QString::fromStdString(sessionObj.value("title", "未命名对话"));
    session.createdAt = QString::fromStdString(sessionObj.value("createdAt", ""));
    session.updatedAt = QString::fromStdString(sessionObj.value("updatedAt", ""));
    session.lastConversationAt =
        QString::fromStdString(sessionObj.value("lastConversationAt", session.updatedAt.toStdString()));
    session.manualTitle =
        sessionObj.value("manualTitle", session.title != "新对话" && session.title != "未命名对话");
    // 旧数据没有这个字段：一律 false（旧会话的标题可能正是当时兜出来的预览串，
    // 那一轮的原生标题早已错过，不需要再回头改写）。
    session.previewTitle = sessionObj.value("previewTitle", false);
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
            session.contextSummary = {covered->get<int>(), QByteArray::fromStdString(digest->get<std::string>()),
                                      QString::fromStdString(text->get<std::string>())};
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
            sanitized |= !msgObj.contains("messageId");
            sanitized |= sanitizeMessageHistory(msg);
            // A process restart cannot resume pending tool executions.
            for (auto& value : msg.toolStates) {
                auto state = value.toMap();
                const auto status = state.value("state").toString();
                if (status != "done" && status != "error" && status != "cancelled") {
                    state["state"] = "cancelled";
                    state["text"] = "调用已中断";
                    value = state;
                    sanitized = true;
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
    sanitized |= session.messages.size() != oldSize;
    // 归一化只保留被 assistant tool_calls 认领的 tool 消息，其余 tool 消息会被丢弃。
    // 如果它把整条会话清空，这份历史结构已残缺，但内容仍是用户的：留一份原文，清空时退回
    // （真正发请求前 buildApiMessages 会再归一化一次）。空会话既不进索引也不在列表显示，
    // 等于从历史里消失。
    const auto beforeNormalize = session.messages;
    // 修复历史里损坏的工具调用组
    int droppedOrphans  = 0;
    sanitized           |= normalizeHistoryMessages(session.messages, &droppedOrphans);
    if (session.messages.isEmpty() && !beforeNormalize.isEmpty()) {
        warn("会话 {} 归一化后为空，已保留原始 {} 条消息", session.id.toStdString(), beforeNormalize.size());
        session.messages = beforeNormalize;
    }
    QSet<QString> messageIds;
    for (int i = 0; i < session.messages.size(); ++i) {
        auto& message = session.messages[i];
        if (message.messageId.isEmpty() || messageIds.contains(message.messageId)) {
            message.messageId = QUuid::createUuid().toString(QUuid::WithoutBraces);
            sanitized = true;
        }
        messageIds.insert(message.messageId);
        if (message.role != "assistant" || message.toolCallsJson.isEmpty() || !message.toolStates.isEmpty()) continue;
        const auto calls = QJsonDocument::fromJson(message.toolCallsJson.toUtf8()).array();
        for (int c = 0; c < calls.size(); ++c) {
            const auto call = calls[c].toObject();
            const auto id = call["id"].toString();
            QString result;
            for (int k = i + 1; k < session.messages.size() && session.messages[k].role == "tool"; ++k)
                if (session.messages[k].toolCallId == id) result = session.messages[k].content;
            const bool cancelled = result.contains("取消") || result.contains("中断") || result.contains("拒绝");
            // Old sessions did not persist success. Keep the uncertainty visible.
            message.toolStates.append(QVariantMap{
                {"key", message.messageId + ":tool:" + QString::number(c)},
                {"batchId", message.messageId}, {"sessionId", session.id}, {"callId", id},
                {"name", call["function"].toObject()["name"].toString()},
                {"arguments", call["function"].toObject()["arguments"].toString()},
                {"state", cancelled ? "cancelled" : "error"},
                {"text", cancelled ? "历史调用已取消" : "历史调用（状态未记录）"}, {"result", result}});
            sanitized = true;
        }
    }
    if (droppedOrphans > 0)
        warn("会话 {} 丢弃了 {} 条找不到宿主的工具结果", session.id.toStdString(), droppedOrphans);
    if (!hasCompletedUserIds) {
        // Old stores lack protocol status. Seed visible historical final answers once,
        // retaining the legacy last ID even when its messages have already been truncated.
        sanitized = true;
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
        // Historical rounds must not trigger a delayed first-round title after reload.
        if (!sessionObj.contains("completedRounds"))
            session.titleAttemptRound = session.completedRounds;
    }
    // 空会话不写索引也不在列表显示，但它只是"这次没能重建出消息"，文件必须留在磁盘上：
    // 记进保留集，GC 才不会把它当孤儿删掉。删除只能由用户显式操作触发。
    if (session.id.isEmpty() || session.messages.isEmpty()) {
        warn("会话 {} 没有可用内容，已跳过加载，原文件保留", fileName.isEmpty() ? "<legacy>" : fileName.toStdString());
        if (!fileName.isEmpty()) m_retainedSessionFiles.insert(fileName);
        return sanitized;
    }
    if (m_sessions.contains(session.id)) {
        warn("会话 id 重复，保留先读到的一份: {}", session.id.toStdString());
        if (!fileName.isEmpty()) m_retainedSessionFiles.insert(fileName);
        return sanitized;
    }
    m_observedMessages[session.id] = session.messages;
    m_sessions.insert(session.id, session);
    // 回填索引里的文件名：之后保存据此复用未变更会话的文件名，不再整套重写/整套 GC。
    if (!fileName.isEmpty()) m_sessionFiles.insert(session.id, fileName);
    return sanitized;
}

void ChatBot::initSessions() {
    bool          historySanitized = false;
    auto          path             = sessionsFilePath();
    const QString directory        = path + ".d";
    const bool    splitStore       = QFile::exists(directory + "/index.json");
    // 没有索引却有会话文件：它们可能来自一次在提交索引前崩溃的保存，比旧版单体 sessions.json
    // 更新。本次进程不清理它们，等新索引提交后由下一次启动回收。
    if (!splitStore && !QDir(directory).entryList({"*.json"}, QDir::Files).isEmpty()) {
        m_sessionGcBlocked = true;
        warn("会话目录 {} 里有无法对应到索引的文件，本次不清理", directory.toStdString());
    }
    QFile file(splitStore ? directory + "/index.json" : path);
    if (file.exists() && file.open(QIODevice::ReadOnly)) {
        try {
            json root = json::parse(file.readAll().toStdString());
            file.close();

            if (root.contains("sessions") && root["sessions"].is_array()) {
                for (const auto& entry : root["sessions"]) {
                    // 索引条目本身损坏属存储级故障：抛给外层，暂停保存以保护原始记录。
                    const QString name =
                        splitStore ? QString::fromStdString(entry.at("file").get<std::string>()) : QString();
                    if (splitStore && !QRegularExpression("^[0-9a-f]{64}\\.json$").match(name).hasMatch())
                        throw std::runtime_error("invalid session file name");
                    const QString displayName = name.isEmpty() ? QStringLiteral("<legacy>") : name;
                    // 文件已经不在（被外部工具清理或在别处删掉）：索引条目没有内容可保护，
                    // 直接丢弃，不要留成永久保留项。
                    if (splitStore && !QFile::exists(directory + "/" + name)) {
                        warn("会话文件 {} 不存在，已丢弃索引条目", displayName.toStdString());
                        continue;
                    }
                    // 单条会话坏掉（坏 JSON、字段类型不符、超长）只跳过它自己：其它会话照常加载，
                    // 它的文件进保留集，后续 GC 不会删除。
                    try {
                        json sessionObj = entry;
                        if (splitStore) {
                            QFile sessionFile(directory + "/" + name);
                            if (!sessionFile.open(QIODevice::ReadOnly))
                                throw std::runtime_error("cannot read session file");
                            sessionObj = json::parse(sessionFile.readAll().toStdString());
                        }
                        historySanitized |= loadSession(sessionObj, name);
                    } catch (const std::exception& e) {
                        warn("会话文件 {} 加载失败，已跳过，原文件保留: {}", displayName.toStdString(), e.what());
                        if (splitStore) m_retainedSessionFiles.insert(name);
                    }
                }
            }

            if (root.contains("activeSessionId")) {
                QString activeId = QString::fromStdString(root["activeSessionId"]);
                if (m_sessions.contains(activeId)) m_currentSessionId = activeId;
            }

            info("已加载 {} 个会话", m_sessions.size());
            // 历史不设条数上限（见 Backend.h）。把长会话的真实条数和界面会显示的对话数
            // 打进日志：设备上遇到"记录消失"时可以直接核对，不用猜是不是又被砍到 100 条。
            int totalHistory = 0;
            for (auto it = m_sessions.constBegin(); it != m_sessions.constEnd(); ++it) {
                const auto& messages = it.value().messages;
                totalHistory += static_cast<int>(messages.size());
                if (messages.size() <= 100) continue;
                info(
                    "会话 {}: 历史 {} 条（界面显示 {} 条对话），未受旧版 100 条上限影响",
                    it.value().id.toStdString(),
                    messages.size(),
                    conversationMessageCount(messages)
                );
            }
            info("会话历史共 {} 条（保存/加载均不截断，压缩只改请求体）", totalHistory);
            if (!m_retainedSessionFiles.isEmpty())
                warn("有 {} 个会话文件没能完整加载，原文件已保留", m_retainedSessionFiles.size());
        } catch (const std::exception& e) {
            // Never replace a damaged split store with the subset loaded before the error.
            m_sessionStoreReadFailed = splitStore;
            warn("会话加载失败: {}{}", e.what(), splitStore ? "，已暂停保存以保护原始记录" : "，使用默认配置");
        }
    }

    ensureCurrentSession();
    if (!m_sessions.contains(m_currentSessionId)) {
        m_currentSessionId = createSession("新对话");
    }
    // Migrate the legacy file without modifying it; the first successful index commit activates the new store.
    m_sessionsDirty = true;
    connect(&Event::getInstance(), &Event::beforeUiInitialization, this, [this](QQuickView&, QQmlContext*) {
        if (m_sessionsDirty) m_saveTimer->start();
    });
    if (historySanitized) saveSessions();
    // #21-3：后台预热当前会话历史图片的 data URL 缓存，避免首次请求在 UI 线程读大图。
    if (m_sessions.contains(m_currentSessionId)) warmAttachmentCache(m_sessions[m_currentSessionId]);
}

bool ChatBot::isAvailable() { return !m_apiKey.isEmpty(); }

namespace {

constexpr qint64 MAX_FILE_CONTEXT_BYTES = 1024 * 1024;
constexpr qint64 kMaxPdfBytes = 9LL * 1024 * 1024;
constexpr int kMaxCachedPdfIds = 128;
constexpr int kMaxDeepSeekPdfCount = 20;
constexpr qint64 kMaxDeepSeekUploadBytes = 2 * kMaxPdfBytes;
constexpr int kMaxDeepSeekUploads = 8;
const auto kPdfUnsupported = QStringLiteral("当前模型不支持 PDF 附件，请切换到支持 PDF 的模型或移除附件");

bool isPdfName(const QString& name) {
    return QFileInfo(name).suffix().compare(QLatin1String("pdf"), Qt::CaseInsensitive) == 0;
}

bool isPdfPart(const MessagePart& part) { return part.type == "file" && part.mimeType == "application/pdf"; }

bool isOfficialHttps(const QUrl& endpoint, const QString& host) {
    return endpoint.isValid() && endpoint.scheme() == "https" && endpoint.host() == host && endpoint.port(443) == 443;
}

QString pdfFileError(const QFileInfo& info, QFile& file) {
    if (!info.isAbsolute() || !info.isFile() || !info.isReadable() || !file.open(QIODevice::ReadOnly))
        return QStringLiteral("PDF 附件不可读：%1").arg(info.fileName());
    if (file.size() > kMaxPdfBytes)
        return QStringLiteral("PDF 附件过大（上限 9 MiB）：%1").arg(info.fileName());
    if (!file.peek(1024).contains("%PDF-"))
        return QStringLiteral("无效的 PDF 附件：%1").arg(info.fileName());
    return {};
}

QByteArray readPdf(const QString& path, QString& error) {
    QFile file(path);
    const QFileInfo info(path);
    error = pdfFileError(info, file);
    if (!error.isEmpty()) return {};
    QByteArray bytes = file.read(kMaxPdfBytes + 1);
    if (file.error() == QFile::NoError && bytes.size() == file.size() && bytes.size() <= kMaxPdfBytes)
        return bytes;
    error = QStringLiteral("PDF 附件读取失败或超过 9 MiB：%1").arg(info.fileName());
    return {};
}

bool hasPdf(const QVector<MessagePart>& parts) {
    return std::any_of(parts.cbegin(), parts.cend(), isPdfPart);
}

// 文本附件扩展名白名单。QML 通过 C++ 接口取用；文件内容仍须在发送前验证。
const QStringList& textAttachmentExtensionsList() {
    static const QStringList kExtensions = {"txt", "md",  "markdown", "json", "py",   "js",   "ts",
                                            "qml", "cpp", "h",        "c",    "java", "html", "htm",
                                            "css", "xml", "yaml",     "yml",  "ini",  "log",  "csv"};
    return kExtensions;
}

bool isTextAttachmentName(const QString& name) {
    const QString suffix = QFileInfo(name).suffix().toLower();
    return !suffix.isEmpty() && textAttachmentExtensionsList().contains(suffix);
}

QString buildFileContext(
    const QVector<MessagePart>& parts,
    QStringList&                failedFiles,
    QStringList&                binaryFiles
) {
    QString context;
    qint64  totalBytes = 0;
    QTextCodec* utf8 = QTextCodec::codecForName("UTF-8");
    for (const auto& part : parts) {
        if (part.type != "file" || isPdfPart(part)) continue;

        const QFileInfo info(part.localPath);
        if (!info.isAbsolute() || !info.isFile() || !info.isReadable() || info.size() > MAX_FILE_CONTEXT_BYTES
            || totalBytes + info.size() > MAX_FILE_CONTEXT_BYTES) {
            failedFiles.append(part.name.isEmpty() ? info.fileName() : part.name);
            continue;
        }

        QFile file(info.absoluteFilePath());
        if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
            failedFiles.append(part.name.isEmpty() ? info.fileName() : part.name);
            continue;
        }
        const QByteArray data = file.read(MAX_FILE_CONTEXT_BYTES + 1);
        if (file.error() != QFile::NoError || data.size() > MAX_FILE_CONTEXT_BYTES
            || totalBytes + data.size() > MAX_FILE_CONTEXT_BYTES) {
            failedFiles.append(part.name.isEmpty() ? info.fileName() : part.name);
            continue;
        }
        QTextCodec::ConverterState state;
        const QString text = utf8->toUnicode(data.constData(), data.size(), &state);
        if (data.contains('\0') || data.left(1024).contains("%PDF-") || state.invalidChars || state.remainingChars) {
            binaryFiles.append(part.name.isEmpty() ? info.fileName() : part.name);
            continue;
        }
        totalBytes += data.size();
        context    += QString("---\n## 文件: %1\n```%2\n%3\n```\n\n")
                          .arg(info.absoluteFilePath(), part.language, text);
    }
    return context.isEmpty() ? QString() : "用户引用了以下文件作为上下文：\n\n" + context;
}

} // namespace

// -----------------------------------------------------------------------
// sendMessage（纯文本，兼容旧接口）
// -----------------------------------------------------------------------

void ChatBot::sendMessage(const QString& message, const QString& fileRefs) {
    // 旧文件引用格式也走同一套附件校验和发送流程。
    if (!fileRefs.isEmpty()) {
        QJsonDocument doc = QJsonDocument::fromJson(fileRefs.toUtf8());
        if (doc.isArray() && !doc.array().isEmpty()) {
            QJsonArray attachmentParts;
            for (const auto& fileVal : doc.array()) {
                auto file = fileVal.toObject();
                const auto path = file.take("path");
                file["type"] = "file";
                file["localPath"] = path;
                attachmentParts.append(file);
            }
            const auto media = QJsonDocument(attachmentParts).toJson(QJsonDocument::Compact);
            sendMessageWithMedia(message, QString::fromUtf8(media));
            return;
        }
    }

    const QJsonArray apiMessages = buildApiMessages(currentMessages(), message);

    // 记录用户消息
    MessageData userMsg;
    userMsg.role    = "user";
    userMsg.content = message;
    currentMessages().append(userMsg);

    m_sessions[m_currentSessionId].updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
    saveSessions();
    emit messagesChanged();

    makeApiRequest(apiMessages);
}

// -----------------------------------------------------------------------
// #21-3 多附件：解析 / 校验 / 去重 / 清理
// -----------------------------------------------------------------------

int ChatBot::maxImageBytes() const { return static_cast<int>(AttachmentManager::kMaxImageBytes); }
int ChatBot::maxMediaJsonBytes() const { return static_cast<int>(AttachmentManager::kMaxMediaJsonBytes); }

// 引用文件的扩展名策略：白名单唯一来源在 C++（见 textAttachmentExtensionsList）。
QStringList ChatBot::textAttachmentExtensions() const { return textAttachmentExtensionsList(); }

bool ChatBot::attachmentExtensionAllowed(const QString& fileName) const {
    if (isPdfName(fileName)) return getCapPdf();
    return getFileParsingActive() || isTextAttachmentName(fileName);
}

// 把 QML 传来的 mediaParts JSON 解析成有序 MessagePart 列表：
//   - image_url: 支持 data URL / http(s) URL / 仅 localPath（不要求在 QML 里读文件转 base64）；
//   - file: PDF 按模型能力和文件头检查，其它文件按扩展名预检并在构建文本上下文时检查内容；
//   - input_audio: base64 data + format；
// 校验单图 9 MiB、总媒体 12 MiB；按 canonical localPath 去重；保持原顺序。
QVector<MessagePart>
ChatBot::parseAttachmentParts(const QString& mediaParts, QString* error, bool* hasReplacementAttachments) const {
    QVector<MessagePart> parts;
    if (error) error->clear();
    if (hasReplacementAttachments) *hasReplacementAttachments = false;

    const QString trimmed = mediaParts.trimmed();
    if (trimmed.isEmpty() || trimmed == "[]") return parts;
    if (trimmed.size() > AttachmentManager::kMaxMediaJsonBytes) {
        if (error) *error = QStringLiteral("媒体附件总大小超出上限（12 MiB），请减少附件后再试");
        return {};
    }

    QJsonParseError     parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(trimmed.toUtf8(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isArray()) {
        if (error) *error = QStringLiteral("附件数据格式错误");
        return {};
    }

    qint64        mediaDataChars = 0;
    QSet<QString> seenPaths;
    QStringList   unsupportedNames;

    for (const auto& val : doc.array()) {
        const QJsonObject obj  = val.toObject();
        const QString     type = obj["type"].toString();

        if (type == "image_url") {
            MessagePart part;
            part.type      = "image_url";
            part.url       = obj["url"].toString();
            part.localPath = obj["localPath"].toString();
            part.name      = obj["name"].toString();
            part.mimeType  = obj["mimeType"].toString();

            if (part.url.startsWith("data:", Qt::CaseInsensitive)) {
                const int     separator = part.url.indexOf(',');
                const QString header    = separator > 5 ? part.url.mid(5, separator - 5) : QString();
                const QString mime      = header.section(';', 0, 0).toLower();
                if (mime != "image/jpeg" && mime != "image/png" && mime != "image/webp" && mime != "image/gif") {
                    if (error)
                        *error = QStringLiteral("不支持的图片格式：%1").arg(part.name.isEmpty() ? mime : part.name);
                    return {};
                }
                if (part.mimeType.isEmpty()) part.mimeType = mime;
                if (separator > 5) {
                    // base64 长度估算二进制大小（不在 UI 线程解码大图；落盘时还会精确检查）。
                    const qint64 base64Chars = part.url.size() - separator - 1;
                    const qint64 approxBytes = (base64Chars / 4) * 3;
                    if (approxBytes > AttachmentManager::kMaxImageBytes) {
                        if (error)
                            *error = QStringLiteral("图片过大（单张上限 9 MiB）：%1")
                                         .arg(part.name.isEmpty() ? QStringLiteral("图片") : part.name);
                        return {};
                    }
                    part.size = approxBytes;
                }
                mediaDataChars += part.url.size();
            } else if (part.url.isEmpty() && !part.localPath.isEmpty()) {
                const QFileInfo info(part.localPath);
                if (!info.isAbsolute() || !info.isFile() || !info.isReadable()) {
                    if (error) *error = QStringLiteral("图片附件不可读：%1").arg(info.fileName());
                    return {};
                }
                if (info.size() <= 0 || info.size() > AttachmentManager::kMaxImageBytes) {
                    if (error) *error = QStringLiteral("图片过大（单张上限 9 MiB）：%1").arg(info.fileName());
                    return {};
                }
                if (part.mimeType.isEmpty())
                    part.mimeType =
                        QMimeDatabase().mimeTypeForFile(part.localPath, QMimeDatabase::MatchExtension).name();
                if (!part.mimeType.startsWith("image/")) {
                    if (error) *error = QStringLiteral("不支持的图片格式：%1").arg(info.fileName());
                    return {};
                }
                if (part.name.isEmpty()) part.name = info.fileName();
                part.size = info.size();
                const QString canonical =
                    info.canonicalFilePath().isEmpty() ? info.absoluteFilePath() : info.canonicalFilePath();
                if (seenPaths.contains(canonical)) continue;
                seenPaths.insert(canonical);
            } else if (part.url.isEmpty()) {
                continue; // 没有数据也没有路径：忽略这个空图
            } else if (part.name.isEmpty()) {
                part.name = part.url.section('/', -1);
            }
            if (mediaDataChars > AttachmentManager::kMaxMediaJsonBytes) {
                if (error) *error = QStringLiteral("媒体附件总大小超出上限（12 MiB），请减少附件后再试");
                return {};
            }
            parts.append(part);
        } else if (type == "file") {
            MessagePart part;
            part.type      = "file";
            part.localPath = obj["localPath"].toString();
            part.name      = obj["name"].toString();
            part.mimeType  = obj["mimeType"].toString("text/plain");
            part.language  = obj["language"].toString();
            if (part.localPath.isEmpty()) continue;
            const QFileInfo info(part.localPath);
            if (!info.isAbsolute() || !info.isFile() || !info.isReadable()) {
                if (error)
                    *error = QStringLiteral("附件不可读：%1").arg(part.name.isEmpty() ? info.fileName() : part.name);
                return {};
            }
            if (part.name.isEmpty()) part.name = info.fileName();
            const bool pdf = isPdfName(info.fileName()) || isPdfName(part.name) || part.mimeType == "application/pdf";
            if (pdf) {
                if (!getCapPdf()) {
                    if (error) *error = kPdfUnsupported;
                    return {};
                }
                part.mimeType = QStringLiteral("application/pdf");
                part.language.clear();
                QFile file(part.localPath);
                const QString pdfError = pdfFileError(info, file);
                if (!pdfError.isEmpty()) {
                    if (error) *error = pdfError;
                    return {};
                }
            } else {
                if (!attachmentExtensionAllowed(info.fileName())) {
                    unsupportedNames.append(part.name);
                    continue;
                }
                part.mimeType = QStringLiteral("text/plain");
            }
            const QString canonical =
                info.canonicalFilePath().isEmpty() ? info.absoluteFilePath() : info.canonicalFilePath();
            if (seenPaths.contains(canonical)) continue;
            seenPaths.insert(canonical);
            part.size = info.size();
            if (hasReplacementAttachments) *hasReplacementAttachments = true;
            parts.append(part);
        } else if (type == "input_audio") {
            MessagePart part;
            part.type   = "input_audio";
            part.data   = obj["data"].toString();
            part.format = obj["format"].toString("mp3");
            part.name   = obj["name"].toString("音频");
            if (part.data.isEmpty()) continue;
            mediaDataChars += part.data.size();
            if (hasReplacementAttachments) *hasReplacementAttachments = true;
            parts.append(part);
        } else if (type == "text") {
            MessagePart part;
            part.type = "text";
            part.text = obj["text"].toString();
            if (part.text.isEmpty()) continue;
            parts.append(part);
        } else {
            unsupportedNames.append(type);
        }
    }

    if (!unsupportedNames.isEmpty()) {
        if (error) *error = QStringLiteral("不支持的附件类型：%1").arg(unsupportedNames.mid(0, 3).join("、"));
        return {};
    }
    return parts;
}

// 收集一个会话所有消息 parts 里引用的附件绝对路径（删除消息后的孤儿清理用）。
QSet<QString> ChatBot::referencedAttachmentPaths(const SessionData& session) const {
    QSet<QString> paths;
    for (const auto& msg : session.messages) {
        for (const auto& part : msg.parts) {
            if (part.localPath.isEmpty()) continue;
            const QFileInfo info(part.localPath);
            if (!info.isAbsolute()) continue;
            paths.insert(info.absoluteFilePath());
        }
    }
    return paths;
}

void ChatBot::pruneSessionAttachments(const QString& sessionId) {
    if (!m_sessions.contains(sessionId)) return;
    AttachmentManager::pruneSession(
        QFileInfo(sessionsFilePath()).absolutePath(),
        sessionId,
        referencedAttachmentPaths(m_sessions[sessionId])
    );
}

void ChatBot::warmAttachmentCache(const SessionData& session) {
    // 构造函数在 BeforeMain 里跑，此时还没有 QCoreApplication：QThreadPool::globalInstance()
    // 依赖 application 实例，提前 start() 会直接空指针崩溃（实测 0x00000010 段错误，
    // 且发生在启动期，会被启动器判为试用失败并回滚）。预热只是优化，跳过即可。
    if (QCoreApplication::instance() == nullptr) return;
    QVector<MessagePart> imageParts;
    for (const auto& msg : session.messages) {
        for (const auto& part : msg.parts) {
            if (part.type == "image_url" && !part.localPath.isEmpty() && part.url.isEmpty()) imageParts.append(part);
        }
    }
    if (!imageParts.isEmpty()) AttachmentManager::warmCache(imageParts);
}

// -----------------------------------------------------------------------
// sendMessageWithMedia（多模态：图片 / 音频）
// mediaParts: 图片 {type,url} / 音频 {type,data,format}
// -----------------------------------------------------------------------

void ChatBot::sendMessageWithMedia(const QString& message, const QString& mediaParts) {
    m_cancelled = false;

    QString              parseError;
    bool                 hasReplacementAttachments = false;
    QVector<MessagePart> parts = parseAttachmentParts(mediaParts, &parseError, &hasReplacementAttachments);
    Q_UNUSED(hasReplacementAttachments);
    if (!parseError.isEmpty()) {
        emit errorOccurred(parseError);
        return;
    }

    // 音频能力/协议兜底：不支持音频的模型、或 Responses API（该协议不支持 input_audio）丢弃音频并提示。
    int droppedAudio = 0;
    if (!getCapAudio() || usesResponsesApi()) {
        for (int i = parts.size() - 1; i >= 0; --i) {
            if (parts[i].type == "input_audio") {
                parts.remove(i);
                ++droppedAudio;
            }
        }
        if (droppedAudio > 0)
            showToast(QString("当前模型不支持音频，已忽略 %1 个音频附件").arg(droppedAudio).toStdString());
    }

    QStringList   failedFiles;
    QStringList   binaryFiles;
    const QString fileContext = buildFileContext(parts, failedFiles, binaryFiles);
    if (!binaryFiles.isEmpty())
        showToast(QString("%1 个附件不是有效的 UTF-8 文本，未发送").arg(binaryFiles.size()).toStdString());
    if (!fileContext.isEmpty()) {
        MessagePart contextPart;
        contextPart.type = "text";
        contextPart.text = fileContext;
        parts.prepend(contextPart);
    }
    if (!failedFiles.isEmpty()) {
        warn("附件未发送给模型: {}", failedFiles.join("、").toStdString());
        showToast(QString("%1 个附件未发送，请检查权限或大小").arg(failedFiles.size()).toStdString());
    }

    bool hasImageParts = false;
    for (const auto& p : parts) {
        if (p.type == "image_url") {
            hasImageParts = true;
            break;
        }
    }

    if (!m_capVision && hasImageParts) {
        if (!m_proxyVisionModelId.isEmpty()) {
            const int     requestSeq = ++m_requestSeq;
            const QString sessionId  = m_currentSessionId;

            abortActiveReplies();
            m_cancelled = false;
            emit proxyVisionStarted();
            callVisionProxy(message, parts, sessionId, requestSeq);
            return;
        } else {
            showToast("当前模型不支持视觉，已仅发送文字");
            parts.erase(
                std::remove_if(parts.begin(), parts.end(), [](const MessagePart& p) { return p.type == "image_url"; }),
                parts.end()
            );
        }
    }

    finishMediaMessage(message, parts, message, m_currentSessionId);
}

void ChatBot::finishMediaMessage(
    const QString&              message,
    const QVector<MessagePart>& parts,
    const QString&              effectiveMessage,
    const QString&              sessionId,
    const QVector<MessagePart>& localOnlyParts
) {
    if (m_cancelled || sessionId != m_currentSessionId || !m_sessions.contains(sessionId)) {
        warn("多模态消息已失效，会话已切换或请求已取消");
        return;
    }
    const bool hasSendablePart = std::any_of(parts.cbegin(), parts.cend(), [](const MessagePart& part) {
        // Non-PDF file parts are local references. Their sendable text is a separate part.
        return part.type != "file" || isPdfPart(part);
    });
    if (effectiveMessage.trimmed().isEmpty() && !hasSendablePart) {
        emit errorOccurred("没有可发送的文字或媒体内容");
        return;
    }
    const bool includesPdf = hasPdf(parts);
    if (includesPdf && !getCapPdf()) {
        emit errorOccurred(kPdfUnsupported);
        return;
    }
    const QString requestText = (includesPdf && effectiveMessage.trimmed().isEmpty())
        ? QStringLiteral("请阅读附件内容") : effectiveMessage;

    QJsonArray apiMessages = buildApiMessages(m_sessions[sessionId].messages, requestText, parts);

    // 内嵌图片先落盘为附件，不写入历史
    QVector<MessagePart> historyParts   = parts;
    const QString        attachmentRoot = QFileInfo(sessionsFilePath()).absolutePath();
    for (auto& part : historyParts) {
        if (part.type != "image_url" || !part.url.startsWith("data:", Qt::CaseInsensitive)) continue;
        QString attachmentError;
        if (!AttachmentManager::persistImage(attachmentRoot, sessionId, part, &attachmentError)) {
            warn("保存图片附件失败: {}", attachmentError.toStdString());
            part.localPath.clear();
        }
        part.url.clear();
    }
    historyParts.erase(
        std::remove_if(
            historyParts.begin(),
            historyParts.end(),
            [](const MessagePart& part) {
                return part.type == "image_url" && part.url.isEmpty() && part.localPath.isEmpty();
            }
        ),
        historyParts.end()
    );

    // 视觉代理路径：原图不进这一轮请求，但必须落盘进历史，否则气泡里的图在轮末按历史重建时
    // 会消失（发给模型时由 messageToJson 按"活动模型不支持视觉"跳过）。
    for (const auto& part : persistUserImages(localOnlyParts, sessionId)) historyParts.append(part);

    const bool finalHasImage = std::any_of(historyParts.cbegin(), historyParts.cend(), [](const MessagePart& part) {
        return part.type == "image_url";
    });

    MessageData userMsg;
    userMsg.role = "user";
    // 空正文的占位：有图 "[图片]"；只有文件/音频 "请阅读附件内容"（与 QML 侧占位一致，行签名靠它比对）。
    if (message.isEmpty()) {
        if (finalHasImage) userMsg.content = QStringLiteral("[图片]");
        else if (!historyParts.isEmpty()) userMsg.content = QStringLiteral("请阅读附件内容");
        else userMsg.content = message;
    } else {
        userMsg.content = message;
    }
    userMsg.parts   = historyParts;
    if (!requestText.isEmpty()) {
        if (historyParts.isEmpty()) {
            userMsg.content = requestText;
        } else {
            MessagePart textPart;
            textPart.type = "text";
            textPart.text = requestText;
            userMsg.parts.prepend(textPart);
        }
    }
    auto& messages = m_sessions[sessionId].messages;
    messages.append(userMsg);

    m_sessions[sessionId].updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
    saveSessions();
    emit messagesChanged();

    makeApiRequest(apiMessages);
}

// -----------------------------------------------------------------------
// callVisionProxy: 用视觉代理模型异步提取图片文字描述
// -----------------------------------------------------------------------

void ChatBot::callVisionProxy(
    const QString&              message,
    const QVector<MessagePart>& parts,
    const QString&              sessionId,
    int                         requestSeq
) {
    std::string proxyId = m_proxyVisionModelId.toStdString();

    json proxyModel;
    if (m_modelsData.contains("models") && m_modelsData["models"].is_array()) {
        for (const auto& model : m_modelsData["models"]) {
            if (model.is_object() && model.value("id", "") == proxyId) {
                proxyModel = model;
                break;
            }
        }
    }
    if (proxyModel.empty() || !proxyModel.contains("endpoint") || !proxyModel["endpoint"].is_string()
        || !proxyModel.contains("modelId") || !proxyModel["modelId"].is_string()
        || (proxyModel.contains("apiKey") && !proxyModel["apiKey"].is_string())) {
        warn("代理视觉模型未找到: {}", proxyId);
        QVector<MessagePart> fallbackParts = parts;
        fallbackParts.erase(
            std::remove_if(
                fallbackParts.begin(),
                fallbackParts.end(),
                [](const MessagePart& p) { return p.type == "image_url"; }
            ),
            fallbackParts.end()
        );
        showToast("视觉代理模型配置无效，已仅发送文字");
        emit proxyVisionCompleted(QString());
        // 末参数 = 仅本地查看的原图：代理失败也要让用户能点开自己发的图
        finishMediaMessage(message, fallbackParts, "[图片分析失败]\n" + message, sessionId, parts);
        return;
    }

    QString proxyEndpoint = QString::fromStdString(proxyModel.value("endpoint", ""));
    QString proxyApiKey   = QString::fromStdString(proxyModel.value("apiKey", ""));
    QString proxyModelId  = QString::fromStdString(proxyModel.value("modelId", ""));

    bool isAnthropic = proxyEndpoint.contains("/messages");

    // 构造请求体
    QJsonArray  messages;
    QJsonObject userMsg;
    userMsg["role"] = "user";

    if (isAnthropic) {
        QJsonArray contentArray;
        for (const auto& p : parts) {
            if (p.type == "image_url") {
                QString base64Data = AttachmentManager::requestUrl(p);
                QString mediaType  = "image/jpeg";
                if (base64Data.startsWith("data:image/jpeg;base64,")) base64Data = base64Data.mid(23);
                else if (base64Data.startsWith("data:image/png;base64,")) {
                    base64Data = base64Data.mid(22);
                    mediaType  = "image/png";
                } else {
                    warn("Anthropic 视觉代理仅支持 data URL 图片");
                    continue;
                }

                QJsonObject imgObj;
                imgObj["type"] = "image";
                QJsonObject source;
                source["type"]       = "base64";
                source["media_type"] = mediaType;
                source["data"]       = base64Data;
                imgObj["source"]     = source;
                contentArray.append(imgObj);
            }
        }
        QJsonObject textObj;
        textObj["type"] = "text";
        textObj["text"] = m_proxyVisionPrompt;
        contentArray.append(textObj);
        userMsg["content"] = contentArray;
    } else {
        QJsonArray contentArray;
        for (const auto& p : parts) {
            if (p.type == "image_url") {
                QJsonObject imgObj;
                imgObj["type"] = "image_url";
                QJsonObject imgUrl;
                const QString imageUrl = AttachmentManager::requestUrl(p);
                if (imageUrl.isEmpty()) continue;
                imgUrl["url"]       = imageUrl;
                imgObj["image_url"] = imgUrl;
                contentArray.append(imgObj);
            }
        }
        QJsonObject textObj;
        textObj["type"] = "text";
        textObj["text"] = m_proxyVisionPrompt;
        contentArray.append(textObj);
        userMsg["content"] = contentArray;
    }
    messages.append(userMsg);

    QJsonObject requestBody;
    requestBody["model"]    = proxyModelId;
    requestBody["messages"] = messages;
    requestBody["stream"]   = false;
    if (isAnthropic) requestBody["max_tokens"] = 4096;
    if (proxyModel.contains("temperature") && proxyModel["temperature"].is_number())
        requestBody["temperature"] = proxyModel["temperature"].get<double>();

    QJsonDocument jsonDoc(requestBody);
    QByteArray    data = jsonDoc.toJson();

    QUrl            proxyUrl(proxyEndpoint);
    QNetworkRequest request(proxyUrl);
    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    request.setTransferTimeout(30000);
    if (isAnthropic) {
        request.setRawHeader("x-api-key", proxyApiKey.toUtf8());
        request.setRawHeader("anthropic-version", "2023-06-01");
    } else if (!proxyApiKey.isEmpty()) {
        request.setRawHeader("Authorization", ("Bearer " + proxyApiKey).toUtf8());
    }

    info(
        "调用视觉代理模型 {} ({} {}): {}",
        proxyId,
        isAnthropic ? "Anthropic" : "OpenAI",
        proxyEndpoint.toStdString(),
        m_proxyVisionPrompt.left(30).toStdString()
    );

    QNetworkReply* reply = m_networkManager->post(request, data);
    m_activeReplies.append(reply);

    connect(reply, &QNetworkReply::finished, this, [this, reply, requestSeq, sessionId, message, parts, isAnthropic]() {
        m_activeReplies.removeAll(reply);

        if (requestSeq != m_requestSeq || m_cancelled) {
            reply->deleteLater();
            return;
        }

        QByteArray responseData = reply->readAll();
        QString    description;
        QString    failureReason;

        if (reply->error() != QNetworkReply::NoError) {
            failureReason = reply->errorString();
        } else {
            QJsonParseError parseError;
            QJsonDocument   responseDoc = QJsonDocument::fromJson(responseData, &parseError);
            if (parseError.error != QJsonParseError::NoError || !responseDoc.isObject()) {
                failureReason = "响应不是有效的 JSON";
            } else {
                QJsonObject responseJson = responseDoc.object();
                if (responseJson["error"].isObject()) {
                    failureReason = responseJson["error"].toObject()["message"].toString("服务返回错误");
                } else if (isAnthropic) {
                    QJsonArray content = responseJson["content"].toArray();
                    for (const auto& item : content) {
                        QJsonObject block = item.toObject();
                        if (block["type"].toString() == "text") description += block["text"].toString();
                    }
                    if (description.isEmpty()) failureReason = "响应中没有文本内容";
                } else {
                    QJsonArray choices = responseJson["choices"].toArray();
                    if (choices.isEmpty()) {
                        failureReason = "响应中没有 choices";
                    } else {
                        QJsonValue content = choices.first().toObject()["message"].toObject()["content"];
                        if (content.isString()) description = content.toString();
                        else if (content.isArray()) {
                            for (const auto& item : content.toArray()) {
                                QJsonObject block = item.toObject();
                                if (block["type"].toString() == "text") description += block["text"].toString();
                            }
                        }
                        if (description.isEmpty()) failureReason = "响应中没有文本内容";
                    }
                }
            }
        }

        QVector<MessagePart> nextParts = parts;
        nextParts.erase(
            std::remove_if(
                nextParts.begin(),
                nextParts.end(),
                [](const MessagePart& p) { return p.type == "image_url"; }
            ),
            nextParts.end()
        );

        QString effectiveMessage;
        if (failureReason.isEmpty()) {
            description      = description.trimmed();
            effectiveMessage = "[图片描述]\n" + description + "\n\n[用户消息]\n" + message;
            info("视觉代理模型返回 {} 个字符", description.length());
            emit proxyVisionCompleted(description);
        } else {
            warn("视觉代理模型调用失败: {}", failureReason.toStdString());
            showToast("视觉代理模型调用失败，已仅发送文字");
            effectiveMessage = "[图片分析失败]\n" + message;
            emit proxyVisionCompleted(QString());
        }

        reply->deleteLater();
        // 末参数 = 仍带 data URL 的原图，落盘后进历史（见 persistUserImages）。
        finishMediaMessage(message, nextParts, effectiveMessage, sessionId, parts);
    });
}

// -----------------------------------------------------------------------
// submitToolResult：将工具调用结果提交给模型
// -----------------------------------------------------------------------

// Display state is scoped to a response and session, independently of API call IDs.
static bool toolTerminal(const QString& state) {
    return state == "done" || state == "error" || state == "cancelled";
}

void ChatBot::attachResponseMetadata(MessageData& message) const {
    message.messageId = m_responseMessageId;
    message.toolStates = m_responseToolStates;
}

void ChatBot::persistPartialResponse() {
    if (m_responseMessageId.isEmpty() || m_responseSessionId != m_currentSessionId) return;
    for (const auto& message : currentMessages())
        if (message.messageId == m_responseMessageId) return;
    if (m_currentStreamBuffer.isEmpty() && m_currentReasoningBuffer.isEmpty() && m_responseToolStates.isEmpty()) return;
    MessageData message;
    message.role = "assistant";
    message.content = sanitizeAnswerText(m_currentStreamBuffer);
    message.reasoning = m_currentReasoningBuffer;
    attachResponseMetadata(message);
    currentMessages().append(message);
    saveSessions();
    emit messagesChanged();
}

QVariantList ChatBot::getToolStates() const {
    QVariantList states;
    for (const auto& message : currentMessages()) states += message.toolStates;
    if (m_responseSessionId == m_currentSessionId
        && (hasForegroundReplies() || !m_toolCallBatch.isEmpty())) {
        for (const auto& value : m_responseToolStates) {
            bool found = false;
            for (const auto& stored : states) found |= stored.toMap().value("key") == value.toMap().value("key");
            if (!found) states.append(value);
        }
    }
    return states;
}

void ChatBot::publishTool(QVariantMap state) {
    if (m_responseSessionId != m_currentSessionId) return;
    // One card represents this response's tool batch. Anchor it where the first
    // tool appeared; later status updates must not move it past the answer.
    auto anchor = m_responseToolStates.isEmpty() ? QVariantMap{} : m_responseToolStates.first().toMap();
    if (anchor.isEmpty()) {
        // Non-streaming local calls are published after their assistant message
        // is saved, without going through the streaming text buffers.
        for (const auto& message : currentMessages()) {
            if (message.messageId != m_responseMessageId) continue;
            anchor["answerOffset"] = message.content.size();
            anchor["reasoningOffset"] = message.reasoning.size();
            break;
        }
    }
    state["answerOffset"] = anchor.value("answerOffset", m_currentStreamBuffer.size());
    state["reasoningOffset"] = anchor.value("reasoningOffset", m_currentReasoningBuffer.size());
    bool found = false;
    for (auto& value : m_responseToolStates) {
        const auto old = value.toMap();
        if (old.value("key") != state.value("key")) continue;
        if (toolTerminal(old.value("state").toString())) return;
        value = state;
        found = true;
        break;
    }
    if (!found) m_responseToolStates.append(state);
    bool persisted = false;
    for (auto& message : currentMessages()) {
        if (message.messageId != m_responseMessageId) continue;
        message.toolStates = m_responseToolStates;
        persisted = true;
        break;
    }
    // Save terminal states before a continuation can fail or the page is reopened.
    if (persisted && toolTerminal(state.value("state").toString())) saveSessions();
    emit toolStateChanged(state);
    emit toolStatesChanged();
}

void ChatBot::prepareTool(int index, const json& call) {
    const auto fn = call.contains("function") && call["function"].is_object() ? call["function"] : json::object();
    const auto name = fn.contains("name") && fn["name"].is_string()
        ? QString::fromStdString(fn["name"].get<std::string>()) : QString();
    const auto arguments = fn.contains("arguments") && fn["arguments"].is_string()
        ? QString::fromStdString(fn["arguments"].get<std::string>()) : QString();
    const auto callId = QString::fromStdString(call.value("id", ""));
    auto key = m_responseMessageId + ":tool:" + QString::number(index);
    if (!callId.isEmpty()) {
        for (const auto& value : m_responseToolStates) {
            const auto previous = value.toMap();
            if (!previous.value("server").toBool() && previous.value("callId").toString() == callId) {
                key = previous.value("key").toString();
                break;
            }
        }
    }
    QVariantMap state{
        {"key", key},
        {"batchId", m_responseMessageId}, {"sessionId", m_currentSessionId},
        {"callId", callId},
        {"name", name}, {"arguments", arguments},
        {"state", "preparing"}, {"text", "准备调用：" + (name.isEmpty() ? QString("工具") : name)},
        {"result", ""}, {"server", false}
    };
    publishTool(state);
}

void ChatBot::updateTool(const QString& callId, const QString& status, const QString& text, const QString& result) {
    for (const auto& value : m_responseToolStates) {
        auto state = value.toMap();
        if (state.value("callId").toString() != callId || state.value("server").toBool()) continue;
        state["state"] = status;
        state["text"] = text;
        state["result"] = result;
        publishTool(state);
        return;
    }
}

void ChatBot::finishOutstandingTools(const QString& status, const QString& reason) {
    const auto states = m_responseToolStates;
    for (const auto& value : states) {
        auto state = value.toMap();
        if (toolTerminal(state.value("state").toString())) continue;
        state["state"] = status;
        state["text"] = reason;
        state["result"] = reason;
        publishTool(state);
    }
}

void ChatBot::updateServerTool(const QJsonObject& item, const QString& status) {
    const auto id = item["id"].toString();
    if (id.isEmpty()) return;
    const auto name = item["type"].toString();
    auto details = item;
    // Generated image data belongs in AttachmentManager, never in sessions.json
    // or the tool card's JSON display metadata.
    if (name == "image_generation_call") details.remove("result");
    publishTool({{"key", m_responseMessageId + ":server:" + id}, {"callId", id},
                 {"batchId", m_responseMessageId}, {"sessionId", m_currentSessionId},
                 {"name", name}, {"server", true}, {"state", status},
                 {"text", (status == "done" ? "已完成：" : status == "error" ? "执行失败：" : "正在执行：") + name},
                 {"result", QString::fromUtf8(QJsonDocument(details).toJson(QJsonDocument::Compact))}});
}

void ChatBot::submitToolResult(const QString& toolCallId, const QString& toolName, const QString& result) {
    MessageData toolMsg;
    toolMsg.role       = "tool";
    toolMsg.toolCallId = toolCallId;
    toolMsg.content    = result;
    currentMessages().append(toolMsg);

    // 以当前历史重新发起请求
    QJsonArray apiMessages = buildApiMessagesFromHistory();

    m_sessions[m_currentSessionId].updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
    saveSessions();
    emit messagesChanged();

    makeApiRequest(apiMessages);
}

void ChatBot::submitToolResultBatched(const QString& toolCallId, const QString& toolName, const QString& result) {
    bool accepted = false;
    for (auto& entry : m_toolCallBatch) {
        if (entry.id == toolCallId && !entry.resolved) {
            accepted = true;
            entry.resolved = true;
            entry.result   = result;
            break;
        }
    }
    if (!accepted) return;
    if (!m_toolFlushScheduled) {
        m_toolFlushScheduled = true;
        const auto batch = m_responseMessageId;
        const auto session = m_currentSessionId;
        const auto seq = m_requestSeq;
        QTimer::singleShot(0, this, [this, batch, session, seq]() {
            if (seq != m_requestSeq || batch != m_responseMessageId || session != m_currentSessionId) return;
            m_toolFlushScheduled = false;
            tryFlushToolBatch();
        });
    }
}

void ChatBot::tryFlushToolBatch() {
    if (m_cancelled) return;
    if (m_toolCallBatch.isEmpty()) return;

    for (const auto& entry : m_toolCallBatch) {
        if (!entry.resolved) return;
    }

    // 所有 tool call 都已完成，按顺序提交结果
    for (const auto& entry : m_toolCallBatch) {
        MessageData toolMsg;
        toolMsg.role       = "tool";
        toolMsg.toolCallId = entry.id;
        toolMsg.content    = entry.result;
        currentMessages().append(toolMsg);
    }
    m_toolCallBatch.clear();

    QJsonArray apiMessages = buildApiMessagesFromHistory();

    m_sessions[m_currentSessionId].updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
    saveSessions();
    emit messagesChanged();
    emit toolBatchFlushed();

    makeApiRequest(apiMessages);
}

// 把尚未落库的工具调用结果补进历史
void ChatBot::resolvePendingToolCalls(const QString& reason) {
    if (m_toolCallBatch.isEmpty()) return;

    bool appended = false;
    for (const auto& entry : m_toolCallBatch) {
        if (entry.id.isEmpty()) continue;
        MessageData toolMsg;
        toolMsg.role       = "tool";
        toolMsg.toolCallId = entry.id;
        toolMsg.content    = entry.resolved ? entry.result : reason;
        currentMessages().append(toolMsg);
        appended = true;
    }
    m_toolCallBatch.clear();
    if (!appended) return;

    m_sessions[m_currentSessionId].updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
    saveSessions();
    emit messagesChanged();
}

// -----------------------------------------------------------------------
// Responses API conversion
// -----------------------------------------------------------------------

bool ChatBot::usesResponsesApi() const { return m_apiProtocol == "responses"; }

QJsonArray ChatBot::messagesToResponsesInput(const QJsonArray& messages) const {
    QJsonArray input;
    for (const QJsonValue& value : messages) {
        const QJsonObject message = value.toObject();
        const QString     role    = message["role"].toString();

        if (role == "tool") {
            input.append(
                QJsonObject{
                    {"type",    "function_call_output"            },
                    {"call_id", message["tool_call_id"].toString()},
                    {"output",  message["content"].toString()     }
            }
            );
            continue;
        }

        QJsonValue       content;
        const QJsonValue contentValue = message["content"];
        if (contentValue.isString()) {
            content = contentValue;
        } else if (contentValue.isArray()) {
            QJsonArray responsesContent;
            bool       hasUnsupportedMedia = false;
            for (const QJsonValue& partValue : contentValue.toArray()) {
                const QJsonObject part     = partValue.toObject();
                const QString     partType = part["type"].toString();
                if (partType == "text") {
                    const QString text = part["text"].toString();
                    if (!text.isEmpty())
                        responsesContent.append(
                            QJsonObject{
                                {"type", "input_text"},
                                {"text", text        }
                        }
                        );
                } else if (partType == "image_url") {
                    const QString imageUrl = part["image_url"].toObject()["url"].toString();
                    if (!imageUrl.isEmpty())
                        responsesContent.append(
                            QJsonObject{
                                {"type",      "input_image"},
                                {"image_url", imageUrl     }
                        }
                        );
                } else if (partType == "file") {
                    QJsonObject file = part["file"].toObject();
                    file["type"] = "input_file";
                    responsesContent.append(file);
                } else {
                    hasUnsupportedMedia = true;
                }
            }
            if (responsesContent.isEmpty() && hasUnsupportedMedia)
                responsesContent.append(
                    QJsonObject{
                        {"type", "input_text"        },
                        {"text", "[不支持的媒体输入]"}
                }
                );
            content = responsesContent;
        }

        if ((content.isString() && !content.toString().isEmpty())
            || (content.isArray() && !content.toArray().isEmpty()))
            input.append(
                QJsonObject{
                    {"type",    "message"},
                    {"role",    role     },
                    {"content", content  }
            }
            );

        if (message["tool_calls"].isArray()) {
            for (const QJsonValue& toolValue : message["tool_calls"].toArray()) {
                const QJsonObject tool     = toolValue.toObject();
                const QJsonObject function = tool["function"].toObject();
                input.append(
                    QJsonObject{
                        {"type",      "function_call"                 },
                        {"call_id",   tool["id"].toString()           },
                        {"name",      function["name"].toString()     },
                        {"arguments", function["arguments"].toString()}
                }
                );
            }
        }
    }
    return input;
}

namespace {

QString responseOutputText(const QJsonArray& output) {
    QString text;
    for (const QJsonValue& itemValue : output) {
        const QJsonObject item = itemValue.toObject();
        if (item["type"].toString() != "message") continue;
        for (const QJsonValue& contentValue : item["content"].toArray()) {
            const QJsonObject content = contentValue.toObject();
            if (content["type"].toString() == "output_text") text += content["text"].toString();
        }
    }
    return text;
}

QString responseOutputReasoning(const QJsonArray& output) {
    QString reasoning;
    for (const QJsonValue& itemValue : output) {
        const QJsonObject item = itemValue.toObject();
        if (item["type"].toString() != "reasoning") continue;

        // summary[] 为摘要，content[] 为原始思维链
        QString summary;
        for (const QJsonValue& summaryValue : item["summary"].toArray()) {
            const QJsonObject summaryObject = summaryValue.toObject();
            if (summaryObject["type"].toString() == "summary_text") summary += summaryObject["text"].toString();
        }

        QString content;
        for (const QJsonValue& contentValue : item["content"].toArray()) {
            const QJsonObject contentObject = contentValue.toObject();
            const QString     contentType   = contentObject["type"].toString();
            if (contentType == "reasoning_text" || contentType == "text" || contentType == "summary_text")
                content += contentObject["text"].toString();
        }

        // 两者都有时优先原始思维链
        reasoning += content.isEmpty() ? summary : content;
    }
    return reasoning;
}

QString responseOutputToolCalls(const QJsonArray& output) {
    QJsonArray toolCalls;
    for (const QJsonValue& itemValue : output) {
        const QJsonObject item = itemValue.toObject();
        if (item["type"].toString() != "function_call") continue;
        toolCalls.append(
            QJsonObject{
                {"id",       item["call_id"].toString()                                                     },
                {"type",     "function"                                                                     },
                {"function",
                 QJsonObject{{"name", item["name"].toString()}, {"arguments", item["arguments"].toString()}}}
        }
        );
    }
    return QString::fromUtf8(QJsonDocument(toolCalls).toJson(QJsonDocument::Compact));
}

// -----------------------------------------------------------------------
// DeepSeek 官方 API 适配的纯函数
// -----------------------------------------------------------------------

struct TextSpan {
    int start = 0;
    int end   = 0;
};

// 收集不应改动的位置区间：围栏代码块（``` / ~~~）、行内代码（`…`）、LaTeX（$$…$$、$…$、\(…\)、\[…\]）。
QVector<TextSpan> protectedMarkupSpans(const QString& text) {
    QVector<TextSpan> spans;
    const int         size      = text.size();
    int               i         = 0;
    bool              lineStart = true; // 只允许空白出现在行首之前，围栏行才认

    while (i < size) {
        const QChar c = text.at(i);

        if (lineStart && (c == '`' || c == '~')) {
            int j = i;
            while (j < size && text.at(j) == c) ++j;
            if (j - i >= 3) {
                const QChar fence  = c;
                const int   length = j - i;
                int         cursor = j;
                int         close  = size;
                bool        closed = false;
                while (cursor < size) {
                    int lineEnd = text.indexOf('\n', cursor);
                    if (lineEnd < 0) lineEnd = size;
                    int k = cursor;
                    while (k < lineEnd && (text.at(k) == ' ' || text.at(k) == '\t')) ++k;
                    int e = k;
                    while (e < lineEnd && text.at(e) == fence) ++e;
                    if (e - k >= length) {
                        close  = lineEnd;
                        closed = true;
                        break;
                    }
                    cursor = lineEnd + 1;
                }
                // 未闭合的围栏按“保护到结尾”处理：宁可少剥，也不能删掉代码里的方括号
                spans.append(TextSpan{i, close});
                i         = close;
                lineStart = false;
                continue;
            }
        }

        if (c == '`') {
            const int pos = text.indexOf('`', i + 1);
            const int end = pos < 0 ? size : pos + 1;
            spans.append(TextSpan{i, end});
            i         = end;
            lineStart = false;
            continue;
        }

        if (c == '$') {
            if (i + 1 < size && text.at(i + 1) == '$') {
                const int pos = text.indexOf(QStringLiteral("$$"), i + 2);
                const int end = pos < 0 ? size : pos + 2;
                spans.append(TextSpan{i, end});
                i         = end;
                lineStart = false;
                continue;
            }
            const int pos = text.indexOf('$', i + 1);
            // 单个 $ 只在内容含反斜杠时才当公式，避免把“$5 到 $10”这种金额整段保护起来
            if (pos > i + 1 && text.mid(i + 1, pos - i - 1).contains('\\')) {
                spans.append(TextSpan{i, pos + 1});
                i         = pos + 1;
                lineStart = false;
                continue;
            }
        }

        if (c == '\\' && i + 1 < size) {
            const QChar next = text.at(i + 1);
            if (next == '[' || next == '(') {
                const QString terminator = next == '[' ? QStringLiteral("\\]") : QStringLiteral("\\)");
                const int     pos        = text.indexOf(terminator, i + 2);
                const int     end        = pos < 0 ? size : pos + 2;
                spans.append(TextSpan{i, end});
                i         = end;
                lineStart = false;
                continue;
            }
        }

        if (c == '\n')
            lineStart = true;
        else if (lineStart && c != ' ' && c != '\t')
            lineStart = false;
        ++i;
    }
    return spans;
}

// 内联引用角标：官方 API 的引用是结构化字段（ChatCompletions message.annotations[].url_citation、
// Responses output_text.annotations），正文里没有角标；[citation:N] 只是官方 demo 客户端的渲染约定。
// 但中转/第三方兼容端点会把 [citation:1]、[1]、【1】 直接写进正文，气泡里就成了无意义编号，
// 所以落库/渲染前统一剥掉（保留正文，不动结构化 annotations —— 那部分本来就被丢弃）。
//
// 保守规则（宁可漏剥，也不能误删内容）：只剥“紧跟标点/空白/行首”的纯数字编号，
// 因此 foo[1]（下标）、[1,2]（数组或公式）、[1]: url（引用式链接定义）都不会被删；
// 代码块/行内代码/公式内部完全不处理（见 protectedMarkupSpans）。
QString stripInlineCitationMarkers(const QString& text) {
    if (text.isEmpty()) return text;

    static const QRegularExpression marker(QStringLiteral(
        R"((^|[\s,.;:!?，。、；：！？)】"'])[ \t]*(?:\[\s*(?:citation\s*[:：]\s*)?\d{1,3}\s*\]|【\s*\d{1,3}\s*】)(?![ \t]*[:：]))"
    ));
    if (!marker.isValid()) return text;

    const QVector<TextSpan> spans = protectedMarkupSpans(text);
    const auto isProtected = [&spans](int position) {
        for (const auto& span : spans)
            if (position >= span.start && position < span.end) return true;
        return false;
    };

    QString out;
    out.reserve(text.size());
    int             copied = 0;
    QRegularExpressionMatchIterator it = marker.globalMatch(text);
    while (it.hasNext()) {
        const QRegularExpressionMatch match       = it.next();
        const int                     matchStart  = match.capturedStart(0);
        const int                     markerStart = match.capturedEnd(1); // 组 1 = 前置标点或行首
        if (matchStart < copied) continue;
        // 角标本体或它前面的标点落在受保护区里就不动
        if (isProtected(markerStart) || isProtected(match.capturedEnd(0) - 1)) continue;
        out += text.mid(copied, matchStart - copied);
        // 前置分隔符是同一行内的空白时跟角标一起删掉，否则会留下 “fact .” 或双空格；
        // 含换行的空白保留，避免把两行粘在一起。
        const QString lead = match.captured(1);
        const bool    dropLeadWhitespace =
            !lead.isEmpty() && lead.trimmed().isEmpty() && !lead.contains('\n') && !lead.contains('\r');
        if (!dropLeadWhitespace) out += lead;
        copied = match.capturedEnd(0);
    }
    if (copied == 0) return text;
    out += text.mid(copied);
    return out;
}

// HTTP 错误体里可展示的信息：DeepSeek 与 OpenAI 兼容格式都是 {"error":{"message":...}}，
// 也兼容 {"error":"..."}、{"message":"..."}、{"detail":"..."}；都取不到才退回原文。
// 单行化并截断到 200 字：绝不把整段响应体直接弹给用户。
QString extractHttpErrorMessage(const QByteArray& body) {
    if (body.isEmpty()) return QString();
    QString message;
    const QJsonDocument doc = QJsonDocument::fromJson(body);
    if (doc.isObject()) {
        const QJsonObject object = doc.object();
        const QJsonValue  error  = object.value("error");
        if (error.isObject()) message = error.toObject().value("message").toString();
        else if (error.isString()) message = error.toString();
        if (message.isEmpty()) message = object.value("message").toString();
        if (message.isEmpty()) message = object.value("detail").toString();
    }
    if (message.isEmpty()) message = QString::fromUtf8(body);
    message = message.simplified();
    if (message.isEmpty()) return QString();
    if (message.size() > 200) message = message.left(200) + QStringLiteral("…");
    return message;
}

// 会话标题在响应里的位置（官方指南的表格）：
//   ChatCompletions 非流式 choices[0].message.title；流式最后一个 chunk 的 choices[0].delta.title
//   Responses       非流式顶层 title；流式结束事件（response.completed）里的 response.title
//   Messages        非流式顶层 title；流式 message_delta 的 delta.title
QString extractSessionTitle(const QJsonObject& object) {
    const auto nonEmpty = [](const QJsonValue& value) {
        return value.isString() ? value.toString().trimmed() : QString();
    };
    const QJsonArray choices = object.value("choices").toArray();
    if (!choices.isEmpty()) {
        const QJsonObject choice     = choices.first().toObject();
        const QString     fromDelta  = nonEmpty(choice.value("delta").toObject().value("title"));
        if (!fromDelta.isEmpty()) return fromDelta;
        const QString fromMessage = nonEmpty(choice.value("message").toObject().value("title"));
        if (!fromMessage.isEmpty()) return fromMessage;
    }
    const QString direct = nonEmpty(object.value("title"));
    if (!direct.isEmpty()) return direct;
    const QString fromEventDelta = nonEmpty(object.value("delta").toObject().value("title"));
    if (!fromEventDelta.isEmpty()) return fromEventDelta;
    return nonEmpty(object.value("response").toObject().value("title"));
}

// 用户元信息标记（latest_reminder）：`<date>,<weekday>,<location>,<platform>,<language>`。
//
// 官方文档（https://api-docs.deepseek.com/guides/latest_reminder）逐字规定：
//   • `date`     = `YYYY-MM-DD`
//   • `weekday`  = 该日期对应的星期，**用 language 指定的语言书写**（`Monday` / `星期一`）
//   • `location` = 可选、可为空、可含逗号；设备没有定位能力，所以这里永远是空字段（仍然占位）
//   • `platform` = **只能是 `App` 或 `Web`**
//   • `language` = 官方枚举里的一项，且要写成该语言自己的写法（中文是 `中文`，不是 `zh`/`Chinese`）
// 格式里任何一处不符都返回 `400` 并点名出错字段，所以这里不发可变内容：固定中文 + App，
// 形如 `2026-11-22,星期六,,App,中文`。
//
// 日期取**本地日期**（设备时区）。设备通常没有把时区配成 Asia/Shanghai，甚至停在 UTC，
// 所以日志里额外带上 UTC 偏移，真机核对时一眼就能看出日期偏没偏。
QString buildLatestReminderContent() {
    static const char* const zhWeekdays[] = {"星期一", "星期二", "星期三", "星期四", "星期五", "星期六", "星期日"};

    const QDateTime now   = QDateTime::currentDateTime();
    int             index = now.date().dayOfWeek() - 1;
    if (index < 0 || index > 6) index = 0;

    return now.date().toString(QStringLiteral("yyyy-MM-dd")) + QStringLiteral(",")
         + QString::fromUtf8(zhWeekdays[index]) + QStringLiteral(",,App,中文");
}

// 新建会话的占位标题不算“已有标题”：原生标题/本地自动标题都可以覆盖它。
// 与旧版会话加载时 manualTitle 的判定（"新对话"/"未命名对话"）保持一致。
bool isPlaceholderSessionTitle(const QString& title) {
    return title.isEmpty() || title.startsWith(QStringLiteral("新对话")) || title == QStringLiteral("未命名对话");
}

} // namespace

QVector<MessagePart> ChatBot::persistGeneratedImages(const QJsonArray& output) {
    QVector<MessagePart> parts;
    const QString        rootPath = QFileInfo(sessionsFilePath()).absolutePath();
    for (const QJsonValue& itemValue : output) {
        const QJsonObject item = itemValue.toObject();
        if (item["type"].toString() != "image_generation_call") continue;

        const QString result = item["result"].toString();
        if (result.isEmpty()) continue;

        MessagePart part;
        part.type = "image_url";
        part.url  = "data:image/png;base64," + result;
        part.name = "生成图片.png";
        QString attachmentError;
        if (!AttachmentManager::persistImage(rootPath, m_currentSessionId, part, &attachmentError)) {
            warn("保存生成图片失败: {}", attachmentError.toStdString());
            continue;
        }
        part.url.clear();
        parts.append(part);
    }
    return parts;
}

// 视觉代理路径专用：原图落盘成会话附件供本地查看。落盘规则与 finishMediaMessage 一致
// （同目录、sha256 命名，幂等）。验证：sessions.json 该条 user 消息 parts 有 localPath、url 空、无 data:image。
QVector<MessagePart> ChatBot::persistUserImages(const QVector<MessagePart>& parts, const QString& sessionId) {
    QVector<MessagePart> persisted;
    if (parts.isEmpty()) return persisted;

    const QString attachmentRoot = QFileInfo(sessionsFilePath()).absolutePath();
    for (const auto& source : parts) {
        if (source.type != "image_url") continue;

        MessagePart part = source;
        if (part.url.startsWith("data:", Qt::CaseInsensitive)) {
            QString attachmentError;
            if (!AttachmentManager::persistImage(attachmentRoot, sessionId, part, &attachmentError)) {
                warn("保存图片附件失败: {}", attachmentError.toStdString());
                continue;
            }
            part.url.clear();
        }
        // HTTP 图片没有本地路径，查看器只认本地文件（ImageManager::openAbsolute），给了也必然失败。
        if (part.localPath.isEmpty()) continue;
        persisted.append(part);
    }
    return persisted;
}

QVariantList ChatBot::attachmentVariants(const QVector<MessagePart>& parts) const {
    QVariantList variants;
    for (const auto& part : parts) {
        QVariantMap attachment;
        attachment["type"]      = part.type;
        attachment["localPath"] = part.localPath;
        attachment["source"]    = QUrl::fromLocalFile(part.localPath).toString();
        attachment["name"]      = part.name;
        attachment["mimeType"]  = part.mimeType;
        attachment["size"]      = part.size;
        variants.append(attachment);
    }
    return variants;
}

// -----------------------------------------------------------------------
// makeApiRequest：构建请求体并发送
// -----------------------------------------------------------------------

void ChatBot::abortActiveReplies() {
    cancelTitleRequest();
    const QList<QNetworkReply*> replies = m_activeReplies;
    m_activeReplies.clear();
    const bool balanceCancelled = m_balanceReply && replies.contains(m_balanceReply);

    for (QNetworkReply* reply : replies) {
        if (!reply) continue;
        reply->disconnect(this);
        if (!reply->isFinished()) reply->abort();
        reply->deleteLater();
    }
    if (balanceCancelled) {
        m_balanceReply    = nullptr;
        m_balanceReplyKey.clear();
        m_balanceLoading = false;
        emit balanceChanged();
    }
}

bool ChatBot::hasForegroundReplies() const {
    // 余额查询与标题请求是后台辅助任务，不应让会话切换/工具状态误以为还有前台生成。
    int auxiliary = 0;
    if (m_balanceReply && m_activeReplies.contains(m_balanceReply)) ++auxiliary;
    if (m_titleReply && m_activeReplies.contains(m_titleReply)) ++auxiliary;
    return m_activeReplies.size() > auxiliary;
}

namespace {

struct EmbeddedContent {
    QString answer;
    QString reasoning;
};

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

// 尾部保留字符数，不小于最长标签长度
constexpr int kTagRetainChars = 32;
static_assert(
    kTagRetainChars >= 24,
    "kTagRetainChars must stay >= the longest think tag/alias, otherwise tag text leaks into the answer"
);

struct TagMatch {
    int pos    = -1;
    int length = 0;
};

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

// 从各兼容字段中提取思维链文本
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

// 发送前的非结构性清洗：角色白名单、空消息、多模态 parts 的类型/内容。
// 同样只改请求体副本，历史完整保留；issues 只记位置和原因，不落正文。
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

// 最后一道本地校验。清洗后仍不合法时阻止发送：既省掉一次注定失败的请求，也把
// "哪一条、什么原因"写进日志给用户看，而不是让接口回 400 让人摸不着头脑。
// 返回空串表示通过；错误描述只含下标/角色/id，不含消息正文。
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

// Responses API 的 input 是扁平 item 列表：这里只校验喂给它之前的结构是否自洽，
// 避免 function_call(function_call_output) 缺 call_id 之类的 400。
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

} // namespace

void ChatBot::finishStream(bool success) {
    if (m_streamEndEmitted) return;
    flushEmbeddedContent();
    // An unsuccessful terminal event/EOF still owns the text already shown to the user.
    if (!success) persistPartialResponse();
    if (success && !m_cancelled) completedRound();
    // Client tools continue after this response; only unfinished server tools end here.
    const auto states = m_responseToolStates;
    for (const auto& value : states) {
        auto state = value.toMap();
        if (state.value("server").toBool() && state.value("state").toString() == "running") {
            state["state"] = "error";
            state["text"] = "服务器工具执行未完成";
            publishTool(state);
        }
    }
    // A stream ending with incomplete client arguments must not leave a card
    // indefinitely preparing. Dispatched tools are pending/running by this point.
    const auto remaining = m_responseToolStates;
    for (const auto& value : remaining) {
        auto state = value.toMap();
        if (state.value("state").toString() != "preparing") continue;
        state["state"] = "error";
        state["text"] = "工具调用未完成，本次没有执行";
        publishTool(state);
    }
    m_streamEndEmitted = true;
    emit streamEnd();
}

void ChatBot::emitContentChunk(const QString& content) {
    if (content.isEmpty()) return;

    // Some providers embed reasoning inside content.
    m_embeddedContentBuffer += content;
    while (!m_embeddedContentBuffer.isEmpty()) {
        m_embeddedContentBuffer = normalizeThinkTags(m_embeddedContentBuffer);

        if (m_embeddedReasoningActive) {
            const TagMatch close = findEarliestThinkTag(m_embeddedContentBuffer, true);
            if (close.pos < 0) {
                // 尾部可能是半个标签，留给下一个分片
                const int keep     = retainForPossibleTag(m_embeddedContentBuffer);
                const int emitSize = m_embeddedContentBuffer.size() - keep;
                if (emitSize <= 0) return;
                const QString reasoning = m_embeddedContentBuffer.left(emitSize);
                m_embeddedContentBuffer.remove(0, emitSize);
                appendReasoningChunk(reasoning);
                return;
            }
            if (close.pos > 0) appendReasoningChunk(m_embeddedContentBuffer.left(close.pos));
            m_embeddedContentBuffer.remove(0, close.pos + close.length);
            m_embeddedReasoningActive = false;
            continue;
        }

        const TagMatch open = findEarliestThinkTag(m_embeddedContentBuffer, false);
        if (open.pos < 0) {
            // Retain a possible partial tag for the next chunk.
            const int keep     = retainForPossibleTag(m_embeddedContentBuffer);
            const int emitSize = m_embeddedContentBuffer.size() - keep;
            if (emitSize <= 0) return;
            const QString answer = m_embeddedContentBuffer.left(emitSize);
            m_embeddedContentBuffer.remove(0, emitSize);
            appendAnswerChunk(answer);
            return;
        }

        if (open.pos > 0) {
            appendAnswerChunk(m_embeddedContentBuffer.left(open.pos));
            m_embeddedContentBuffer.remove(0, open.pos);
        }

        // 可能是更长标签的前缀，先等下一个分片
        const QString candidate = m_embeddedContentBuffer.left(open.length);
        if (candidate.size() == m_embeddedContentBuffer.size() && couldExtendThinkTag(candidate)) return;

        m_embeddedContentBuffer.remove(0, open.length);
        m_embeddedReasoningActive = true;
    }
}

void ChatBot::appendReasoningChunk(const QString& text) {
    if (text.isEmpty()) return;
    noteFirstToken();
    m_currentReasoningBuffer += text;
    emit reasoningChunk(text);
}

void ChatBot::appendAnswerChunk(const QString& text) {
    if (text.isEmpty()) return;
    noteFirstToken();
    m_currentStreamBuffer += text;
    emit streamChunk(text);
}

// 用完整正文重新拆分思维链与正文
void ChatBot::reclassifyFinalAnswer() {
    if (m_currentStreamBuffer.isEmpty()) return;
    // 已有独立思维链字段时不再归并
    if (!m_currentReasoningBuffer.isEmpty()) return;

    const EmbeddedContent finalSplit = splitEmbeddedContent(m_currentStreamBuffer);
    if (finalSplit.reasoning.isEmpty()) return;

    info("收尾时从正文中拆出 {} 字的思维链", finalSplit.reasoning.size());
    m_currentReasoningBuffer = finalSplit.reasoning;
    m_currentStreamBuffer    = finalSplit.answer;
}

void ChatBot::flushEmbeddedContent() {
    if (m_embeddedContentBuffer.isEmpty()) return;
    QString remaining = normalizeThinkTags(m_embeddedContentBuffer);
    m_embeddedContentBuffer.clear();

    // 流停在完整开标签后时按思维链收尾
    if (!m_embeddedReasoningActive) {
        const TagMatch open = findEarliestThinkTag(remaining, false);
        if (open.pos >= 0 && remaining.size() == open.pos + open.length) {
            if (open.pos > 0) appendAnswerChunk(remaining.left(open.pos));
            remaining.clear();
            m_embeddedReasoningActive = true;
        }
    }

    if (m_embeddedReasoningActive) {
        appendReasoningChunk(remaining);
        return;
    }
    if (isTruncatedThinkTag(remaining)) return;
    appendAnswerChunk(remaining);
}

struct ChatBot::PdfRequest {
    QJsonArray messages;
    QVector<QPair<int, int>> positions;
    int latestUser = -1;
    int seq = 0;
    PdfTransport transport = PdfTransport::Unsupported;
    QString endpoint;
    QString model;
    QString protocol;
    QString apiKey;
    int next = 0;
    qint64 inlineBytes = 0;
    int deepseekCount = 0;
    qint64 uploadedBytes = 0;
    int uploads = 0;
    bool omittedOlder = false;
    QString uploadedId;
    QString uploadError;

    void replaceCurrent(const QJsonObject& part) {
        const auto [messageIndex, partIndex] = positions.at(next++);
        auto message = messages.at(messageIndex).toObject();
        auto parts = message["content"].toArray();
        if (part.isEmpty()) parts.removeAt(partIndex);
        else parts.replace(partIndex, part);
        message["content"] = parts.isEmpty() ? QJsonValue(QStringLiteral("[PDF 附件未发送]")) : QJsonValue(parts);
        messages.replace(messageIndex, message);
    }
};

ChatBot::PdfTransport ChatBot::pdfTransport() const {
    const QUrl endpoint(m_apiEndpoint);
    if (endpoint.host() == "api.deepseek.com") {
        const QString route = usesResponsesApi() ? QStringLiteral("/responses") : QStringLiteral("/chat/completions");
        const QString path = endpoint.path();
        const bool supportedPath = path == route || path == "/v1" + route;
        return getFileParsingActive() && supportedPath && m_model == "deepseek-flash"
            ? PdfTransport::DeepSeek : PdfTransport::Unsupported;
    }
    if (!endpoint.isValid() || endpoint.scheme() != "https" || endpoint.host().isEmpty())
        return PdfTransport::Unsupported;
    if (m_capPdf || (m_capVision && isOfficialHttps(endpoint, QStringLiteral("api.openai.com"))))
        return PdfTransport::Inline;
    return PdfTransport::Unsupported;
}

bool ChatBot::getCapPdf() const { return pdfTransport() != PdfTransport::Unsupported; }

void ChatBot::makeApiRequest(const QJsonArray& messages) {
    // 递增序列号使旧请求的回调自动失效
    int seq = ++m_requestSeq;

    abortActiveReplies();

    m_cancelled        = false;
    m_streamEndEmitted = false;
    m_streamProtocolCompleted = false;
    m_responseMessageId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    m_responseSessionId = m_currentSessionId;
    m_responseToolStates.clear();
    m_toolFlushScheduled = false;
    m_currentStreamBuffer.clear();
    m_currentReasoningBuffer.clear();
    m_embeddedContentBuffer.clear();
    m_embeddedReasoningActive = false;
    m_responseBuffer.clear();
    m_toolCallsBuffer.clear();
    m_responseToolItemIndexes.clear();
    m_serverToolCallActive = false;
    m_serverToolCallName.clear();
    m_lastSanitizeRepairs  = 0; // 本轮请求的本地清洗计数，postApiRequest 会重新写入

    // 用量统计：清空本轮暂存快照和计时；对外数值保持上一轮完成值
    // （生成过程中查看用量显示的是上一轮缓存/速率，不会跳 0），本轮成功完成后再提交。
    m_requestTimer.start();
    m_firstTokenMs    = -1;
    m_pendingUsage    = QJsonObject();
    m_usageCommitted  = false;

    if (m_apiKey.isEmpty()) {
        emit errorOccurred("API 密钥未设置\n请进入「设置」页面配置有效的 API 密钥后重试");
        return;
    }

    // Prefer recent PDF references if the request reaches a provider or device limit.
    // Reverse part order keeps the remaining positions stable when omitting an old reference.
    QVector<QPair<int, int>> pdfPositions;
    int latestUser = -1;
    for (int i = messages.size() - 1; i >= 0; --i) {
        const auto message = messages.at(i).toObject();
        if (message["role"].toString() != "user") continue;
        if (latestUser < 0) latestUser = i;
        const auto parts = message["content"].toArray();
        for (int j = parts.size() - 1; j >= 0; --j) {
            if (parts.at(j).toObject()["type"].toString() == "penmods_pdf") pdfPositions.append(qMakePair(i, j));
        }
    }
    if (pdfPositions.isEmpty()) {
        postApiRequest(messages, seq, false);
        return;
    }
    auto request = std::make_shared<PdfRequest>();
    request->messages = messages;
    request->positions = std::move(pdfPositions);
    request->latestUser = latestUser;
    request->seq = seq;
    request->transport = pdfTransport();
    request->endpoint = m_apiEndpoint;
    request->model = m_model;
    request->protocol = m_apiProtocol;
    request->apiKey = m_apiKey;
    resolvePdfAttachments(request);
}

void ChatBot::resolvePdfAttachments(const std::shared_ptr<PdfRequest>& request) {
    if (request->seq != m_requestSeq || m_cancelled) return;
    if (request->endpoint != m_apiEndpoint || request->model != m_model || request->protocol != m_apiProtocol
        || request->apiKey != m_apiKey || request->transport != pdfTransport()) {
        emit errorOccurred("处理 PDF 附件期间模型配置已更改，请重试");
        return;
    }

    while (request->next < request->positions.size()) {
        const auto [messageIndex, partIndex] = request->positions.at(request->next);
        const auto message = request->messages.at(messageIndex).toObject();
        const auto ref = message["content"].toArray().at(partIndex).toObject();
        const QString path = ref["path"].toString();
        QString error = std::exchange(request->uploadError, {});
        QString fileId = std::exchange(request->uploadedId, {});
        QJsonObject wirePart;

        if (request->transport == PdfTransport::Unsupported) {
            error = kPdfUnsupported;
        } else if (request->transport == PdfTransport::Inline) {
            const qint64 remaining = kMaxPdfBytes - request->inlineBytes;
            const QByteArray bytes = QFileInfo(path).size() <= remaining ? readPdf(path, error) : QByteArray();
            if (error.isEmpty() && (bytes.isEmpty() || bytes.size() > remaining))
                error = QStringLiteral("PDF 附件总大小超出单次请求上限（9 MiB）");
            if (error.isEmpty()) {
                QString name = QFileInfo(ref["filename"].toString()).fileName();
                if (!isPdfName(name)) name = QStringLiteral("document.pdf");
                const auto data = QStringLiteral("data:application/pdf;base64,") + QString::fromLatin1(bytes.toBase64());
                wirePart = {{"type", "file"}, {"file", QJsonObject{{"filename", name}, {"file_data", data}}}};
                request->inlineBytes += bytes.size();
            }
        } else if (request->deepseekCount >= kMaxDeepSeekPdfCount) {
            error = QStringLiteral("DeepSeek 单次请求最多引用 20 个 PDF");
        } else if (error.isEmpty()) {
            if (fileId.isEmpty()) {
                const QByteArray bytes = readPdf(path, error);
                if (error.isEmpty()) {
                    QCryptographicHash hash(QCryptographicHash::Sha256);
                    hash.addData(request->apiKey.toUtf8());
                    hash.addData("\0", 1);
                    hash.addData(bytes);
                    const QByteArray cacheKey = hash.result();
                    const auto cached = m_parsedPdfs.constFind(cacheKey);
                    const qint64 now = QDateTime::currentSecsSinceEpoch();
                    if (cached != m_parsedPdfs.cend() && !cached->id.isEmpty() && cached->expiresAt > now + 60) {
                        fileId = cached->id;
                    } else if (messageIndex != request->latestUser && cached != m_parsedPdfs.cend()
                               && cached->id.isEmpty() && cached->expiresAt > now) {
                        error = QStringLiteral("历史中的 DeepSeek PDF 解析失败");
                    } else if (request->uploads >= kMaxDeepSeekUploads
                               || request->uploadedBytes + bytes.size() > kMaxDeepSeekUploadBytes) {
                        error = QStringLiteral("DeepSeek PDF 超出本次上传上限（8 个文件，合计 18 MiB）");
                    } else {
                        ++request->uploads;
                        request->uploadedBytes += bytes.size();
                        uploadDeepSeekPdf(request, path, bytes, cacheKey);
                        return;
                    }
                }
            }
            if (!fileId.isEmpty()) {
                const QJsonObject file{{"file_id", fileId}};
                // DeepSeek Chat Completions uses a top-level file_id. Responses
                // unwraps the intermediate OpenAI file object to an input_file.
                wirePart = request->protocol == "responses"
                    ? QJsonObject{{"type", "file"}, {"file", file}}
                    : QJsonObject{{"type", "file"}, {"file_id", fileId}};
                ++request->deepseekCount;
            }
        }

        if (!error.isEmpty()) {
            if (messageIndex == request->latestUser) {
                emit errorOccurred(error);
                return;
            }
            request->omittedOlder = true;
        }
        request->replaceCurrent(wirePart);
    }

    if (request->omittedOlder)
        showToast("历史中的部分 PDF 附件未发送，请检查模型能力、附件路径或大小");
    postApiRequest(request->messages, request->seq, request->inlineBytes > 0 || request->deepseekCount > 0);
}

void ChatBot::uploadDeepSeekPdf(const std::shared_ptr<PdfRequest>& request, const QString& path,
                               const QByteArray& bytes, const QByteArray& cacheKey) {
    auto* multipart = new QHttpMultiPart(QHttpMultiPart::FormDataType);
    auto appendField = [multipart](const QByteArray& name, const QByteArray& value) {
        QHttpPart field;
        field.setRawHeader("Content-Disposition", "form-data; name=\"" + name + '"');
        field.setBody(value);
        multipart->append(field);
    };
    // DeepSeek requires the purpose field first. Limit remote retention to one day.
    appendField("purpose", "text_recognition");
    appendField("expires_after[anchor]", "created_at");
    appendField("expires_after[seconds]", "86400");
    QHttpPart document;
    document.setRawHeader("Content-Disposition", "form-data; name=\"file\"; filename=\"document.pdf\"");
    document.setRawHeader("Content-Type", "application/pdf");
    document.setBody(bytes);
    multipart->append(document);

    QNetworkRequest upload(QUrl(QStringLiteral("https://api.deepseek.com/files")));
    upload.setRawHeader("Authorization", "Bearer " + request->apiKey.toUtf8());
    upload.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    upload.setTransferTimeout(250000);
    auto* reply = m_networkManager->post(upload, multipart);
    multipart->setParent(reply);
    m_activeReplies.append(reply);
    const QString filename = QFileInfo(path).fileName();
    connect(reply, &QNetworkReply::finished, this, [this, reply, request, cacheKey, filename]() {
        m_activeReplies.removeAll(reply);
        reply->deleteLater();
        if (request->seq != m_requestSeq || m_cancelled) return;
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const auto body = QJsonDocument::fromJson(reply->readAll()).object();
        const QString id = body["id"].toString();
        if (!m_parsedPdfs.contains(cacheKey) && m_parsedPdfs.size() >= kMaxCachedPdfIds)
            m_parsedPdfs.erase(m_parsedPdfs.begin());
        if (reply->error() == QNetworkReply::NoError && status >= 200 && status < 300 && id.startsWith("file-api-")) {
            const qint64 expiresAt = body["expires_at"].toVariant().toLongLong();
            const qint64 fallbackExpiry = QDateTime::currentSecsSinceEpoch() + 3600;
            m_parsedPdfs.insert(cacheKey, {id, expiresAt > 0 ? expiresAt : fallbackExpiry});
            request->uploadedId = id;
        } else {
            // A failed historical document must not cause a paid upload attempt on every turn.
            m_parsedPdfs.insert(cacheKey, {QString(), QDateTime::currentSecsSinceEpoch() + 3600});
            QString reason = body["error"].toObject()["message"].toString().left(240);
            if (reason.isEmpty()) reason = reply->errorString();
            request->uploadError = QStringLiteral("DeepSeek 无法解析 PDF %1：%2").arg(filename, reason);
        }
        resolvePdfAttachments(request);
    });
}

struct ChatBot::ContextRequest {
    QJsonObject          body;
    ContextCompaction    plan;
    QVector<MessageData> conversation;
    QString              sessionId;
    QString              endpoint;
    QString              key;
    QString              model;
    int                  seq;
    int                  maxTokens;
    bool                 responses;
    bool                 streaming;
    bool                 restrictRedirect;
    bool                 nativeTitle;
    bool                 summaryStarted = false;
    bool                 replayFits     = false;
};

void ChatBot::postApiRequest(const QJsonArray& messages, int seq, bool hasPdf) {
    // 发送前统一规整 tool_calls 序列
    QJsonArray safeMessages = messages;
    normalizeToolMessageSequence(safeMessages);

    // 再清一遍非结构性问题（未知角色、空消息、失效附件），然后做本地校验：校验不过就
    // 把原因写进日志和界面提示，不发这个注定 400 的请求体。历史本身始终不动。
    QStringList sanitizeIssues;
    const int   sanitizeRepairs = sanitizeRequestMessages(safeMessages, &sanitizeIssues);
    m_lastSanitizeRepairs       = sanitizeRepairs;
    if (sanitizeRepairs > 0) {
        QString detail = sanitizeIssues.mid(0, 8).join(QStringLiteral("；"));
        if (sanitizeIssues.size() > 8) detail += QStringLiteral("；…");
        warn("请求体本地清洗: {} 处修复: {}", sanitizeRepairs, detail.toStdString());
    }
    const QString structureError = validateRequestMessages(safeMessages);
    if (!structureError.isEmpty()) {
        error("请求体本地校验失败，已阻止发送: {}（会话历史未改动）", structureError.toStdString());
        emit errorOccurred(
            "对话历史结构异常，已阻止发送（不向接口发注定 400 的请求）\n" + structureError
            + "\n详细原因已写入日志；对话历史未被改动。"
        );
        return;
    }

    // 适配判据只算一次：所有 DeepSeek 专有字段都受它保护（开关 + 官方域名双门槛）
    const bool deepseekAdapter = deepseekAdapterActive();

    // 元信息标记（设置页「元信息标记」开关，caps.metaMarker）。
    //
    // 官方只认 `{"role":"latest_reminder","content":"<date>,<weekday>,<loc>,<platform>,<lang>"}`，
    // 且**只在 Messages API / Chat Completions API 生效**；Responses API 明确不支持。做法：
    //   • 官方 Chat Completions：在**最后一条 user 消息之前**插入这条消息。官方要求它必须
    //     "directly followed by a user message"，也不能夹在 tool_use 与 tool_result 之间，
    //     所以插入点是"最后一条 user 消息的下标"，其后紧邻的就是那条 user 消息本身。
    //   • Responses（以及非官方端点）：**不注入**。既不发官方 role（会被 400），也不用一条
    //     system 消息假装有效 —— 设置页在该开关下方直接写明"当前接口类型不支持元信息标记"，
    //     宁可明确告知不支持，也不要静默无效。
    // 开关关着时这条分支整个不执行（每一轮请求都会经过这里，不关就不打日志，避免噪音）。
    const bool metaMarkerRouteOk = deepseekAdapter && !usesResponsesApi();
    if (m_capMetaMarker && !metaMarkerRouteOk) {
        info(
            "[MetaMarker] 未注入：protocol={} deepseekAdapter={}（官方 latest_reminder 仅支持 "
            "Messages / Chat Completions，且需要 DeepSeek 官方端点）",
            usesResponsesApi() ? "responses" : "chat_completions",
            deepseekAdapter
        );
    } else if (m_capMetaMarker) {
        int insertAt = -1;
        for (int i = safeMessages.size() - 1; i >= 0; --i) {
            if (safeMessages.at(i).toObject().value("role").toString() == QStringLiteral("user")) {
                insertAt = i;
                break;
            }
        }
        if (insertAt < 0) {
            warn("[MetaMarker] 未注入：本轮没有 user 消息，无处插入 latest_reminder");
        } else {
            const QString reminder    = buildLatestReminderContent();
            const int     totalBefore = safeMessages.size();
            safeMessages.insert(
                insertAt,
                QJsonObject{{"role", QStringLiteral("latest_reminder")}, {"content", reminder}}
            );
            // 用 info 而不是 debug：release 构建默认只打 info，这样设备日志里 grep "[MetaMarker]"
            // 就能直接核对 content、插入位置，以及"紧随其后的是不是 user"（官方硬要求）。
            info(
                "[MetaMarker] 已注入 content=\"{}\" 位置=index {}/{}，紧随其后 role={}（UTC 偏移 {} 秒）",
                reminder.toStdString(),
                insertAt,
                totalBefore,
                safeMessages.at(insertAt + 1).toObject().value("role").toString().toStdString(),
                QDateTime::currentDateTime().offsetFromUtc()
            );
        }
    }

    QJsonObject requestBody;
    requestBody["model"] = m_model;
    const QJsonArray wireMessages = usesResponsesApi() ? messagesToResponsesInput(safeMessages) : safeMessages;
    if (usesResponsesApi()) {
        // Responses 的 input 是扁平 item 列表，单独校验一次（call_id 配对等）。
        const QString inputError = validateResponsesInput(wireMessages);
        if (!inputError.isEmpty()) {
            error("Responses 输入本地校验失败，已阻止发送: {}（会话历史未改动）", inputError.toStdString());
            emit errorOccurred(
                "对话历史结构异常，已阻止发送（不向接口发注定 400 的请求）\n" + inputError
                + "\n详细原因已写入日志；对话历史未被改动。"
            );
            return;
        }
    }
    requestBody[usesResponsesApi() ? "input" : "messages"] = wireMessages;
    requestBody["temperature"] = m_temperature;
    requestBody["stream"]      = m_isStreaming;
    if (m_isStreaming && !usesResponsesApi())
        requestBody["stream_options"] = QJsonObject{
            {"include_usage", true}
        };

    if (m_capReasoning) {
        if (usesResponsesApi()) {
            QJsonObject reasoning{
                {"summary", "auto"}
            };
            if (!m_reasoningEffort.isEmpty()) reasoning["effort"] = m_reasoningEffort;
            requestBody["reasoning"] = reasoning;
        } else if (!m_reasoningEffort.isEmpty()) {
            requestBody["reasoning_effort"] = m_reasoningEffort;
        }
    }

    // 会话标题由 DeepSeek 随对话响应返回，模型的 sessionTitle 能力独立控制。
    const bool requestNativeTitle = nativeTitleRequestWanted();
    if (requestNativeTitle) requestBody["title"] = QJsonObject{{"enabled", true}};

    // 合并 extraParams（模型自定义参数，可覆盖默认字段）。messages/input 是本地规整并校验
    // 过的对话结构，不能让自定义参数在最后一步替换掉；model 在附件处理路径上也必须保持
    // 与 PDF/vision 决策一致。
    if (!m_extraParams.empty()) {
        QJsonDocument epDoc = QJsonDocument::fromJson(QByteArray::fromStdString(m_extraParams.dump()));
        if (epDoc.isObject()) {
            const auto epObj = epDoc.object();
            for (auto it = epObj.constBegin(); it != epObj.constEnd(); ++it) {
                if (it.key() == "messages" || it.key() == "input") continue;
                if (hasPdf && it.key() == "model") continue;
                if (requestNativeTitle && it.key() == "title") continue;
                requestBody[it.key()] = it.value();
            }
        }
    }

    // 工具总开关必须作用于最终请求体：extraParams 可能自带 tools/tool_choice，
    // 关掉开关时不能只在注入函数里提前返回。
    if (!m_toolsEnabled) {
        requestBody.remove(QStringLiteral("tools"));
        requestBody.remove(QStringLiteral("tool_choice"));
    }

    // 注入本地函数工具和服务端工具。
    // DeepSeek 适配下服务端联网由 deepseek_web_search/deepseek_read_url 承担，
    // 官方明确不允许它们与 web_search / image_generation 同时声明，所以这几种组合互斥。
    if (searchToolAvailable() || (m_capToolCall && m_shellToolEnabled)
        || (!deepseekAdapter && getNativeSearchActive() && m_nativeSearchEnabled)
        || (!deepseekAdapter && usesResponsesApi() && m_capImageGeneration)
        || (deepseekAdapter && (m_capNativeWebTools || m_capReadUrl))) {
        injectToolDefinitions(requestBody);
    }

    const auto session = m_sessions.constFind(m_currentSessionId);
    // 历史不设上限、也不会因为压缩而丢：压缩只重写上面这份 requestBody 副本，
    // session.messages 必须逐字节保持原样（列表/详情/重新生成都读它）。这里记下条数，
    // 下面任何分支都不允许改动它——将来若有人把压缩做成"删历史"，日志会立刻指出来。
    const int historyCountBeforeCompaction =
        session == m_sessions.constEnd() ? 0 : static_cast<int>(session->messages.size());
    auto plan = prepareContext(requestBody, usesResponsesApi(), m_maxContextSize,
                               session == m_sessions.constEnd() ? ContextSummary{} : session->contextSummary);
    if (session != m_sessions.constEnd()
        && static_cast<int>(session->messages.size()) != historyCountBeforeCompaction) {
        error(
            "上下文压缩过程中会话历史条数发生变化: {} -> {}，已取消本次请求（历史应完整保留）",
            historyCountBeforeCompaction,
            session->messages.size()
        );
        emit errorOccurred("上下文压缩异常，本次请求已取消；对话历史未被改动。");
        return;
    }
    if (plan.status == ContextCompaction::TooLarge
        || (plan.status == ContextCompaction::Compact && session == m_sessions.constEnd() && !plan.fallbackFits)) {
        emit errorOccurred("估算上下文超出模型设置的 Token 上限。请缩短当前输入或调高上限。");
        return;
    }
    if (plan.status == ContextCompaction::Compact && session != m_sessions.constEnd()) {
        // 压缩规模写进日志：回答变慢或命中率下降时，先确认是不是压缩变频繁了
        // （每压缩一次，压缩后的主请求从 system 之后都要重新计费一次）。
        info(
            "[Cache] 上下文压缩触发：把较早的 {} 条消息换成摘要，保留 {} 条（含 system）",
            plan.summary.coveredItems,
            plan.retainedInput.size()
        );
        auto request = std::make_shared<ContextRequest>(ContextRequest{
            std::move(requestBody), std::move(plan), session->messages, m_currentSessionId, m_apiEndpoint, m_apiKey,
            m_model, seq, m_maxContextSize, usesResponsesApi(), m_isStreaming, hasPdf || deepseekAdapter,
            requestNativeTitle
        });
        showToast("正在压缩较早的对话");
        requestContextSummary(request);
        return;
    }
    sendApiRequest(requestBody, seq, hasPdf || deepseekAdapter, requestNativeTitle);
}

namespace {

// 各家的 usage 字段不一致：OpenAI 的 prompt_tokens_details.cached_tokens、DeepSeek 的
// prompt_cache_hit_tokens/prompt_cache_miss_tokens、Anthropic 的 cache_read_input_tokens/
// cache_creation_input_tokens。压缩摘要请求只需要往日志里写一行"这次复用掉多少"，所以单独解析，
// 不改主对话的 usage 统计（API 缓存统计仍只统计主请求，语义不变）。
void usageInputCached(const QJsonObject& usage, quint64* input, quint64* cached) {
    quint64 in  = static_cast<quint64>(usage["prompt_tokens"].toVariant().toULongLong());
    if (in == 0) in = static_cast<quint64>(usage["input_tokens"].toVariant().toULongLong());

    quint64 hit =
        static_cast<quint64>(usage["prompt_tokens_details"].toObject()["cached_tokens"].toVariant().toULongLong());
    if (hit == 0)
        hit = static_cast<quint64>(usage["input_tokens_details"].toObject()["cached_tokens"].toVariant().toULongLong());

    const quint64 cacheHit  = static_cast<quint64>(usage["prompt_cache_hit_tokens"].toVariant().toULongLong());
    const quint64 cacheMiss = static_cast<quint64>(usage["prompt_cache_miss_tokens"].toVariant().toULongLong());
    if (cacheHit > 0 || cacheMiss > 0) {
        hit = cacheHit;
        in  = cacheHit + cacheMiss;
    }

    const quint64 cacheRead     = static_cast<quint64>(usage["cache_read_input_tokens"].toVariant().toULongLong());
    const quint64 cacheCreation = static_cast<quint64>(usage["cache_creation_input_tokens"].toVariant().toULongLong());
    if (cacheRead > 0 || cacheCreation > 0) {
        hit = cacheRead;
        in += cacheRead + cacheCreation;
    }
    if (in < hit) in = hit;
    *input  = in;
    *cached = hit;
}

} // namespace

// 前缀指纹日志：缓存只认"与上次请求字节一致的前缀"。命中率异常时要能一眼看出是从第几条
// 消息开始失效、原因是 system prompt / 工具定义变了，还是历史被改写（压缩、编辑、重发）。
// 只打条数、估算 token 和 8 位短哈希，不含任何消息正文，也不影响请求内容。
// 写成成员函数是因为 info/warn/debug 来自 ChatBot 继承的 Logger（spdlog::logger），
// 匿名命名空间的自由函数里没有这些名字。
void ChatBot::logCachePrefix(const QJsonObject& requestBody) {
    const QJsonArray wireMessages = requestBody.value(usesResponsesApi() ? "input" : "messages").toArray();
    const PrefixDiff diff         = m_prefixTracker.observe(
        m_currentSessionId,
        m_apiProtocol + QLatin1Char('|') + m_model,
        wireMessages,
        requestBody.value(QLatin1String("tools"))
    );
    const bool expectedRewrite = m_prefixRewriteExpected;
    m_prefixRewriteExpected    = false;

    if (!diff.hasPrevious) {
        debug("[CachePrefix] 首次请求，无可复用前缀（{} 条消息，≈{} tok）", diff.totalCount, diff.totalTokens);
        return;
    }
    const qint64 lostTokens = qMax<qint64>(0, diff.totalTokens - diff.reusableTokens);
    if (expectedRewrite) {
        info(
            "[CachePrefix] 压缩后前缀重建（预期）：其后约 {} tok 不在缓存内（共 {} 条消息）",
            lostTokens,
            diff.totalCount
        );
        return;
    }
    if (diff.systemChanged) {
        warn(
            "[CachePrefix] system prompt 变化（{} -> {}），本轮前缀缓存全部失效",
            diff.previousSystemHash.toStdString(),
            diff.systemHash.toStdString()
        );
        return;
    }
    if (diff.toolsChanged) {
        warn(
            "[CachePrefix] 工具定义变化（{} -> {}），本轮前缀缓存全部失效（开关切换或换模型）",
            diff.previousToolsHash.toStdString(),
            diff.toolsHash.toStdString()
        );
        return;
    }
    if (diff.identical) {
        info("[CachePrefix] 与上次请求完全一致（重发），前缀可全复用 ≈ {} tok", diff.totalTokens);
        return;
    }
    if (diff.appendOnly) {
        double rate = 0.0;
        if (diff.totalTokens > 0)
            rate = 100.0 * static_cast<double>(diff.reusableTokens) / static_cast<double>(diff.totalTokens);
        info(
            "[CachePrefix] msgs={} 尾部追加 {} 条，可复用前缀 {}/{} 条 ≈ {}/{} tok（{:.1f}%）",
            diff.totalCount,
            diff.totalCount - diff.previousCount,
            diff.reusableCount,
            diff.previousCount,
            diff.reusableTokens,
            diff.totalTokens,
            rate
        );
        return;
    }
    warn(
        "[CachePrefix] 前缀在第 {} 条消息处分叉（历史被改写），其后约 {} tok 无法命中",
        diff.firstBreak,
        lostTokens
    );
}

// 压缩前先让模型把"较早的对话"总结成摘要。这里的关键是**摘要请求本身要复用主请求的前缀**：
// replayInput 是上一次主请求的真实开头（system + 旧摘要 + 本次要压缩的区间），我们只在它末尾
// 追加一条 user 指令。服务端上下文缓存按前缀命中，于是这次调用几乎全部是缓存读，只有指令和
// 输出是新 token；旧实现另起 system prompt 重新发整段历史，压缩越频繁浪费越大（首轮压缩可能
// 要把整个窗口重新计费一次），而且分块合并会发多次请求。参考 dsh-compaction-basic 的
// "Summarization reuses the provider's warm prefix" 设计。
void ChatBot::requestContextSummary(const std::shared_ptr<ContextRequest>& context) {
    const auto  model = context->body.value("model").toString();
    QJsonObject body{{"model", model}, {"stream", false}};
    for (const auto field : {"provider", "service_tier"}) {
        if (context->body.contains(field)) body[field] = context->body.value(field);
    }

    if (!context->summaryStarted) {
        context->summaryStarted = true;
        const QJsonArray prefix = context->plan.replayInput;
        if (!prefix.isEmpty()) {
            QJsonObject replay = body;
            // 工具定义排在前缀最前面，摘要调用必须原样带上才能命中缓存；但只有客户端 function
            // 工具能靠 tool_choice=none 保证不被调用。服务端工具（DeepSeek 联网/读链接、
            // OpenAI web_search、image_generation 等）可能真的去联网/生图，宁可不带（前缀缺
            // 一段，消息部分仍然是热的）。
            const QJsonValue toolsValue = context->body.value("tools");
            bool             clientToolsOnly = toolsValue.isArray() && !toolsValue.toArray().isEmpty();
            for (const auto& toolValue : toolsValue.toArray()) {
                if (toolValue.toObject().value("type").toString() != QLatin1String("function")) {
                    clientToolsOnly = false;
                    break;
                }
            }
            if (clientToolsOnly) {
                replay["tools"]       = toolsValue;
                replay["tool_choice"] = QStringLiteral("none");
            } else if (toolsValue.isArray() && !toolsValue.toArray().isEmpty()) {
                info(
                    "[Cache] 摘要请求未复用工具定义：含服务端工具 {} 个，避免压缩期间触发联网/生图",
                    toolsValue.toArray().size()
                );
            }

            const QString instruction = contextSummaryInstruction();
            if (context->responses) {
                QJsonArray input = prefix;
                input.append(
                    QJsonObject{
                        {"type",    "message"                                            },
                        {"role",    "user"                                               },
                        {"content", QJsonArray{QJsonObject{{"type", "input_text"}, {"text", instruction}}}}
                    }
                );
                replay["input"]             = input;
                replay["store"]             = false;
                replay["max_output_tokens"] = context->plan.outputTokens;
            } else {
                QJsonArray messages = prefix;
                messages.append(QJsonObject{{"role", "user"}, {"content", instruction}});
                replay["messages"] = messages;
                const bool completionLimit = model.startsWith("o1") || model.startsWith("o3")
                                          || model.startsWith("o4") || model.startsWith("gpt-5");
                replay[completionLimit ? "max_completion_tokens" : "max_tokens"] = context->plan.outputTokens;
            }

            // 只有整个前缀（含输出上限与工具定义）都在上下文预算内时才复用；超长历史继续
            // 整段重放会直接超出摘要模型窗口，必须回退到分块摘要（旧行为）。
            if (contextRequestFits(replay, context->responses, context->maxTokens)) {
                context->replayFits = true;
                body                = replay;
                info(
                    "[Cache] 上下文压缩：摘要请求复用主请求前缀 {} 条（估算 {} tok），输出上限 {} tok",
                    prefix.size(),
                    estimateContextTokens(QJsonValue(prefix)),
                    context->plan.outputTokens
                );
            } else {
                info(
                    "[Cache] 上下文压缩：复用前缀超出上下文预算（{} 条，估算 {} tok），改用分块摘要",
                    prefix.size(),
                    estimateContextTokens(QJsonValue(prefix))
                );
            }
        }
    }

    // replayFits 时 body 已在上面的首次调用里组装为"主请求前缀 + 摘要指令"。
    if (!context->replayFits) {
        if (context->plan.chunks.isEmpty()) {
            // 没有可复用的前缀，也没有可分块的记录：退回现有上下文。
            handleContextSummaryFailure(*context);
            return;
        }
        const QString previous = context->plan.summary.text;
        const QString chunk    = context->plan.chunks.takeFirst();
        const QString input = previous.isEmpty() ? chunk : "已有摘要：\n" + previous + "\n\n新增记录：\n" + chunk;
        if (context->responses) {
            body["input"] = QJsonArray{
                QJsonObject{
                    {"type",    "message"                },
                    {"role",    "system"                 },
                    {"content", contextSummaryPrompt()   }
                },
                QJsonObject{
                    {"type",    "message"      },
                    {"role",    "user"         },
                    {"content", input          }
                }
            };
            body["store"]             = false;
            body["max_output_tokens"] = context->plan.outputTokens;
        } else {
            body["messages"] = QJsonArray{
                QJsonObject{{"role", "system"}, {"content", contextSummaryPrompt()}},
                QJsonObject{{"role", "user"},   {"content", input}               }
            };
            const bool completionLimit = model.startsWith("o1") || model.startsWith("o3") || model.startsWith("o4")
                                      || model.startsWith("gpt-5");
            body[completionLimit ? "max_completion_tokens" : "max_tokens"] = context->plan.outputTokens;
        }
        info(
            "[Cache] 上下文压缩：分块摘要，剩余 {} 块（本块估算 {} tok）",
            context->plan.chunks.size(),
            estimateContextTokens(QJsonValue(input))
        );
    }

    // 摘要请求本身也不能超过模型窗口：分块后仍超限时退回现有上下文，而不是发一个注定 400 的请求。
    if (!contextRequestFits(body, context->responses, context->maxTokens)) {
        info("[Cache] 上下文压缩：摘要请求仍超出上下文预算，放弃本次压缩");
        handleContextSummaryFailure(*context);
        return;
    }

    QNetworkRequest request{QUrl(context->endpoint)};
    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    request.setRawHeader("Authorization", ("Bearer " + context->key).toUtf8());
    request.setRawHeader("User-Agent", "PenMods ChatBot/1.0");
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::SameOriginRedirectPolicy);
    auto* reply = m_networkManager->post(request, QJsonDocument(body).toJson(QJsonDocument::Compact));
    m_activeReplies.append(reply);
    constexpr qint64 maxReplyBytes = 128 * 1024;
    reply->setReadBufferSize(maxReplyBytes + 1);
    connect(reply, &QNetworkReply::readyRead, this, [reply] {
        if (reply->bytesAvailable() > maxReplyBytes) reply->abort();
    });
    QTimer::singleShot(45000, reply, [reply] {
        if (!reply->isFinished()) reply->abort();
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply, context] {
        if (!m_activeReplies.removeOne(reply)) return;
        const bool ok = reply->error() == QNetworkReply::NoError && reply->bytesAvailable() <= maxReplyBytes;
        const auto response = ok ? QJsonDocument::fromJson(reply->readAll()).object() : QJsonObject{};
        reply->deleteLater();
        if (m_cancelled || context->seq != m_requestSeq || context->sessionId != m_currentSessionId) return;
        const auto session = m_sessions.constFind(context->sessionId);
        if (session == m_sessions.constEnd() || !sameConversation(session->messages, context->conversation)
            || context->endpoint != m_apiEndpoint || context->key != m_apiKey || context->model != m_model
            || context->maxTokens != m_maxContextSize || context->responses != usesResponsesApi()
            || context->streaming != m_isStreaming) {
            emit errorOccurred("压缩期间对话或模型设置已更改，请重试。");
            return;
        }

        if (response.value("usage").isObject()) {
            quint64 input = 0;
            quint64 cached = 0;
            usageInputCached(response.value("usage").toObject(), &input, &cached);
            const double rate = input > 0 ? 100.0 * static_cast<double>(cached) / static_cast<double>(input) : 0.0;
            info("[Cache] 压缩摘要请求: 缓存 {}/{} tokens ({:.1f}%)", cached, input, rate);
        }

        QString summary;
        if (context->responses) {
            if (response.value("status").toString() == "completed")
                summary = responseOutputText(response.value("output").toArray());
        } else {
            const auto choices = response.value("choices").toArray();
            if (!choices.isEmpty()) {
                const auto choice = choices.first().toObject();
                const auto reason = choice.value("finish_reason").toString();
                const auto message = choice.value("message").toObject();
                if ((reason.isEmpty() || reason == "stop") && message.value("tool_calls").toArray().isEmpty())
                    summary = message.value("content").toString();
            }
        }
        context->plan.summary.text = splitEmbeddedContent(summary).answer.trimmed();
        if (!context->plan.summary.text.isEmpty() && context->plan.summary.text.toUtf8().size() <= 64 * 1024) {
            // 分块摘要逐块推进，全部完成后才把合并摘要写回主请求。
            if (!context->replayFits && !context->plan.chunks.isEmpty()) {
                requestContextSummary(context);
                return;
            }
            if (applyContextSummary(context->body, context->responses, context->maxTokens, context->plan)) {
                m_sessions[context->sessionId].contextSummary = context->plan.summary;
                saveSessions();
                // 压缩后主请求的前缀必然重建（摘要换了），前缀日志里标成"预期"，不当成异常。
                m_prefixRewriteExpected = true;
                sendApiRequest(context->body, context->seq, context->restrictRedirect, context->nativeTitle);
                return;
            }
        }
        handleContextSummaryFailure(*context);
    });
}

void ChatBot::handleContextSummaryFailure(const ContextRequest& context) {
    if (!context.plan.fallbackFits) {
        emit errorOccurred("上下文压缩失败。请重试，或缩短当前输入。");
        return;
    }
    showToast("上下文压缩未完成，本次使用现有上下文");
    sendApiRequest(context.body, context.seq, context.restrictRedirect, context.nativeTitle);
}

void ChatBot::sendApiRequest(const QJsonObject& requestBody, int seq, bool restrictRedirect, bool requestNativeTitle) {
    QJsonDocument requestDoc(requestBody);
    QByteArray    requestData = requestDoc.toJson(QJsonDocument::Compact);
    debug(
        "发送 API 请求: model={}, messages={}, payload={} bytes",
        m_model.toStdString(),
        requestBody.value(usesResponsesApi() ? "input" : "messages").toArray().size(),
        requestData.size()
    );

    // 历史结构摘要，只含计数/协议/模型 id（不含密钥与正文）：接口回 400 时和错误详情
    // 一起写日志，用来区分"本地历史损坏"还是"参数/能力不被该模型接受"。
    {
        const QJsonArray wireMessages = requestBody.value(usesResponsesApi() ? "input" : "messages").toArray();
        int              toolCalls    = 0;
        int              toolResults  = 0;
        QSet<QString>    roleKinds;
        for (const QJsonValue& value : wireMessages) {
            const QJsonObject item = value.toObject();
            if (usesResponsesApi()) {
                const QString type = item.value(QLatin1String("type")).toString();
                roleKinds.insert(type);
                if (type == QLatin1String("function_call")) ++toolCalls;
                else if (type == QLatin1String("function_call_output")) ++toolResults;
            } else {
                const QString role = item.value(QLatin1String("role")).toString();
                roleKinds.insert(role);
                if (role == QLatin1String("tool")) ++toolResults;
                toolCalls += item.value(QLatin1String("tool_calls")).toArray().size();
            }
        }
        QStringList kinds = roleKinds.values();
        std::sort(kinds.begin(), kinds.end());
        m_lastRequestFacts = QStringLiteral(
                                 "model=%1 protocol=%2 payload=%3B wire=%4 条 roles=[%5] tool_calls=%6 "
                                 "tool_results=%7 本地清洗=%8 处"
                             )
                                 .arg(m_model)
                                 .arg(
                                     usesResponsesApi() ? QStringLiteral("responses")
                                                        : QStringLiteral("chat_completions")
                                 )
                                 .arg(requestData.size())
                                 .arg(wireMessages.size())
                                 .arg(kinds.join(QLatin1Char(',')))
                                 .arg(toolCalls)
                                 .arg(toolResults)
                                 .arg(m_lastSanitizeRepairs);
    }

    // 前缀指纹（只读诊断）：逐条比较与上次请求的短哈希，日志说明本轮前缀能复用多少、
    // 从第几条开始失效。开销是每条消息一次短哈希（超长 base64 会折叠），不影响请求内容。
    logCachePrefix(requestBody);

    QNetworkRequest request;
    request.setUrl(QUrl(m_apiEndpoint));
    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    request.setRawHeader("Authorization", QString("Bearer %1").arg(m_apiKey).toUtf8());
    request.setRawHeader("Content-Type", "application/json");
    request.setRawHeader("User-Agent", "PenMods ChatBot/1.0");
    if (restrictRedirect)
        request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::SameOriginRedirectPolicy);

    QNetworkReply* reply = m_networkManager->post(request, requestData);
    if (requestNativeTitle) m_nativeTitleRequested.insert(m_currentSessionId);
    reply->setProperty("penmodsNativeTitleRequested", requestNativeTitle);
    m_activeReplies.append(reply);

    // 流式与非流式都要发 streamStart：QML 用它复位 streamThrottle（endProcessed 等），
    // 否则一次流式回复之后再发非流式请求时 messageReceived 会被 endProcessed 挡住，
    // 回复不显示。注意非流式路径不发 streamEnd，只有 finishStream() 会发。
    emit streamStart();

    connect(reply, &QNetworkReply::finished, this, [this, reply, seq]() {
        if (seq != m_requestSeq) {
            reply->deleteLater();
            return;
        }
        m_activeReplies.removeAll(reply);
        handleNetworkReply(reply, m_isStreaming);
    });

    if (m_isStreaming) {
        connect(reply, &QNetworkReply::readyRead, this, [this, reply, seq]() {
            if (seq != m_requestSeq) return;
            QByteArray data = reply->readAll();
            if (data.isEmpty()) return;

            m_responseBuffer                     += QString::fromUtf8(data);
            const bool        hasTrailingNewline  = m_responseBuffer.endsWith('\n');
            const QStringList lines               = m_responseBuffer.split("\n", Qt::KeepEmptyParts);
            m_responseBuffer.clear();

            for (int lineIndex = 0; lineIndex < lines.size(); ++lineIndex) {
                const QString& line          = lines.at(lineIndex);
                QString        trimmedLine   = line.trimmed();
                const bool     isPartialLine = !hasTrailingNewline && lineIndex == lines.size() - 1;
                if (isPartialLine) {
                    if (!trimmedLine.startsWith("data: ")) {
                        m_responseBuffer = line;
                        break;
                    }
                    const QString candidate = trimmedLine.mid(6);
                    if (candidate.trimmed() != "[DONE]") {
                        QJsonParseError partialError;
                        QJsonDocument::fromJson(candidate.toUtf8(), &partialError);
                        if (partialError.error != QJsonParseError::NoError) {
                            m_responseBuffer = line;
                            break;
                        }
                    }
                }
                if (!trimmedLine.startsWith("data: ")) continue;

                QString jsonData = trimmedLine.mid(6);
                if (m_streamEndEmitted) continue;
                if (jsonData.trimmed() == "[DONE]") {
                    flushEmbeddedContent();
                    if (!m_cancelled) reclassifyFinalAnswer();
                    if (m_serverToolCallActive) {
                        emit toolCallProgress(
                            QString("已完成：%1")
                                .arg(m_serverToolCallName.isEmpty() ? "服务器工具" : m_serverToolCallName),
                            true
                        );
                        m_serverToolCallActive = false;
                        m_serverToolCallName.clear();
                    }
                    if (!m_cancelled) {
                        if (!m_toolCallsBuffer.isEmpty()) {
                            json tcArr = json::array();
                            for (auto it = m_toolCallsBuffer.constBegin(); it != m_toolCallsBuffer.constEnd(); ++it)
                                tcArr.push_back(it.value());
                            QString     toolCallsJson = QString::fromStdString(tcArr.dump());
                            MessageData assistantMsg;
                            assistantMsg.role          = "assistant";
                            assistantMsg.content       = sanitizeAnswerText(m_currentStreamBuffer);
                            assistantMsg.reasoning     = m_currentReasoningBuffer;
                            assistantMsg.toolCallsJson = toolCallsJson;
                            attachResponseMetadata(assistantMsg);
                            currentMessages().append(assistantMsg);
                            m_sessions[m_currentSessionId].updatedAt =
                                QDateTime::currentDateTime().toString(Qt::ISODate);
                            saveSessions();
                            emit messagesChanged();
                            dispatchToolCalls(toolCallsJson);
                        } else if (!m_currentStreamBuffer.isEmpty() || !m_currentReasoningBuffer.isEmpty() || !m_responseToolStates.isEmpty()) {
                            MessageData assistantMsg;
                            assistantMsg.role      = "assistant";
                            assistantMsg.content   = sanitizeAnswerText(m_currentStreamBuffer);
                            assistantMsg.reasoning = m_currentReasoningBuffer;
                            attachResponseMetadata(assistantMsg);
                            currentMessages().append(assistantMsg);
                            m_sessions[m_currentSessionId].updatedAt =
                                QDateTime::currentDateTime().toString(Qt::ISODate);
                            saveSessions();
                            emit messagesChanged();
                        }
                    }
                    m_currentStreamBuffer.clear();
                    m_currentReasoningBuffer.clear();
                    m_toolCallsBuffer.clear();
                    if (!m_cancelled) commitApiUsage();
                    finishStream(m_streamProtocolCompleted);
                    continue;
                }

                QJsonDocument doc = QJsonDocument::fromJson(jsonData.toUtf8());
                if (!doc.isObject()) continue;

                QJsonObject obj = doc.object();
                if (obj["usage"].isObject()) stageApiUsage(obj["usage"].toObject());
                // 原生会话标题只在请求了 title 的响应中解析（Chat Completions 的最后一个
                // chunk 中的 choices[0].delta.title，或 Responses 的 response.completed 中的 response.title）。
                if (reply->property("penmodsNativeTitleRequested").toBool()) {
                    const QString nativeTitle = extractSessionTitle(obj);
                    if (!nativeTitle.isEmpty()) applyNativeSessionTitle(nativeTitle);
                }
                if (usesResponsesApi()) {
                    const QString eventType = obj["type"].toString();
                    if (eventType == "response.output_text.delta") {
                        emitContentChunk(obj["delta"].toString());
                    } else if (
                        eventType == "response.reasoning_summary_text.delta"
                        || eventType == "response.reasoning_text.delta"
                    ) {
                        const QString content = obj["delta"].toString();
                        if (!content.isEmpty()) appendReasoningChunk(content);
                    } else if (
                        eventType == "response.reasoning_summary_text.done"
                        || eventType == "response.reasoning_text.done"
                    ) {
                        // 服务端只推 done 时用最终文本兜底
                        const QString content = obj["text"].toString();
                        if (m_currentReasoningBuffer.isEmpty() && !content.isEmpty()) appendReasoningChunk(content);
                    } else if (eventType == "response.function_call_arguments.delta") {
                        // value() must be read-only: inserting a missing call_id
                        // with operator[] can invalidate the item_id QJsonValueRef.
                        const QString callId = obj.value("item_id").toString(obj.value("call_id").toString());
                        const QString content = obj["delta"].toString();
                        if (!callId.isEmpty()) {
                            int index = m_responseToolItemIndexes.value(callId, m_toolCallsBuffer.size());
                            for (auto it = m_toolCallsBuffer.constBegin(); it != m_toolCallsBuffer.constEnd(); ++it)
                                if (it.value().value("id", "") == callId.toStdString()) index = it.key();
                            if (!m_toolCallsBuffer.contains(index)) {
                                m_toolCallsBuffer[index] = json{
                                    {"id",       callId.toStdString()             },
                                    {"type",     "function"                       },
                                    {"function", {{"name", ""}, {"arguments", ""}}}
                                };
                            }
                            m_toolCallsBuffer[index]["function"]["arguments"] =
                                m_toolCallsBuffer[index]["function"]["arguments"].get<std::string>()
                                + content.toStdString();
                            prepareTool(index, m_toolCallsBuffer[index]);
                        }
                    } else if (eventType == "response.output_item.added") {
                        const QJsonObject item     = obj["item"].toObject();
                        const QString     itemType = item["type"].toString();
                        if (itemType == "function_call") {
                            const int index = m_responseToolItemIndexes.value(item["id"].toString(), m_toolCallsBuffer.size());
                            m_responseToolItemIndexes[item["id"].toString()] = index;
                            m_toolCallsBuffer[index]                         = json{
                                {"id",       item["call_id"].toString().toStdString()       },
                                {"type",     "function"                                     },
                                {"function",
                                 {{"name", item["name"].toString().toStdString()},
                                  {"arguments", item["arguments"].toString().toStdString()}}}
                            };
                            prepareTool(index, m_toolCallsBuffer[index]);
                        } else if (itemType.endsWith("_call")) {
                            updateServerTool(item, "running");
                            m_serverToolCallActive = true;
                            m_serverToolCallName   = itemType;
                            emit toolCallProgress(QString("正在执行：%1").arg(itemType), false);
                        }
                    } else if (eventType == "response.output_item.done") {
                        const auto item = obj["item"].toObject();
                        const QString itemType = item["type"].toString();
                        if (itemType == "function_call") {
                            const int index = m_responseToolItemIndexes.value(item["id"].toString(), -1);
                            if (index >= 0) {
                                auto& call = m_toolCallsBuffer[index];
                                call["id"] = item["call_id"].toString().toStdString();
                                call["function"]["name"] = item["name"].toString().toStdString();
                                call["function"]["arguments"] = item["arguments"].toString().toStdString();
                                prepareTool(index, call);
                            }
                        }
                        if (itemType.endsWith("_call") && itemType != "function_call") {
                            updateServerTool(item, item["status"].toString() == "failed" ? "error" : "done");
                            m_serverToolCallActive = false;
                            m_serverToolCallName.clear();
                            emit toolCallProgress(QString("已完成：%1").arg(itemType), true);
                        }
                    } else if (eventType.startsWith("response.") && eventType.contains("_call.")) {
                        const QString toolName = eventType.section('.', 1, 1);
                        QJsonObject item{{"id", obj["item_id"]}, {"type", toolName}};
                        if (eventType.endsWith(".in_progress")) updateServerTool(item, "running");
                        else if (eventType.endsWith(".completed") || eventType.endsWith(".done")) updateServerTool(item, "done");
                        else if (eventType.endsWith(".failed")) updateServerTool(item, "error");
                        if (eventType.endsWith(".in_progress")) {
                            m_serverToolCallActive = true;
                            m_serverToolCallName   = toolName;
                            emit toolCallProgress(QString("工具处理中：%1").arg(toolName), false);
                        } else if (eventType.endsWith(".completed") || eventType.endsWith(".done")) {
                            m_serverToolCallActive = false;
                            m_serverToolCallName.clear();
                            emit toolCallProgress(QString("已完成：%1").arg(toolName), true);
                        }
                    } else if (eventType == "response.failed" || eventType == "response.incomplete" || eventType == "error") {
                        const auto response = obj.value("response").toObject();
                        const auto error = response.value("error").toObject();
                        const auto reason = error.value("message").toString(obj.value("message").toString("响应未完成"));
                        flushEmbeddedContent();
                        emit       errorOccurred("API 请求失败\n" + reason);
                        m_toolCallsBuffer.clear();
                        finishStream(false);
                    } else if (eventType == "response.completed") {
                        const QJsonObject response = obj["response"].toObject();
                        if (!obj["usage"].isObject() && response["usage"].isObject())
                            stageApiUsage(response["usage"].toObject());
                        if (response["status"].toString() != "completed") {
                            if (m_serverToolCallActive) {
                                emit toolCallProgress("服务器工具执行未完成", true);
                                m_serverToolCallActive = false;
                                m_serverToolCallName.clear();
                            }
                            const QString detail = response["error"].toObject()["message"].toString(
                                response["incomplete_details"].toObject()["reason"].toString("响应未完成")
                            );
                            flushEmbeddedContent();
                            emit errorOccurred("API 请求失败\n" + detail);
                            m_toolCallsBuffer.clear();
                            finishStream(false);
                            continue;
                        }
                        m_streamProtocolCompleted = true;
                        if (!m_cancelled) commitApiUsage();
                        if (m_serverToolCallActive) {
                            emit toolCallProgress(
                                QString("已完成：%1")
                                    .arg(m_serverToolCallName.isEmpty() ? "服务器工具" : m_serverToolCallName),
                                true
                            );
                            m_serverToolCallActive = false;
                            m_serverToolCallName.clear();
                        }
                        const QJsonArray           output          = response["output"].toArray();
                        for (const auto& value : output) {
                            const auto item = value.toObject();
                            if (item["type"].toString().endsWith("_call") && item["type"].toString() != "function_call")
                                updateServerTool(item, item["status"].toString() == "failed" ? "error" : "done");
                        }
                        const QVector<MessagePart> generatedImages = persistGeneratedImages(output);
                        if (m_currentReasoningBuffer.isEmpty()) {
                            const QString reasoning = responseOutputReasoning(output);
                            if (!reasoning.isEmpty()) appendReasoningChunk(reasoning);
                        }
                        flushEmbeddedContent();
                        if (m_currentStreamBuffer.isEmpty()) {
                            const QString content = responseOutputText(output);
                            if (!content.isEmpty()) emitContentChunk(content);
                            flushEmbeddedContent();
                        }

                        if (m_currentStreamBuffer.isEmpty() && !generatedImages.isEmpty()) {
                            emitContentChunk("已生成图片");
                            flushEmbeddedContent();
                        }

                        QString toolCallsJson = responseOutputToolCalls(output);
                        if ((toolCallsJson.isEmpty() || toolCallsJson == "[]") && !m_toolCallsBuffer.isEmpty()) {
                            json calls = json::array();
                            for (auto it = m_toolCallsBuffer.constBegin(); it != m_toolCallsBuffer.constEnd(); ++it)
                                calls.push_back(it.value());
                            toolCallsJson = QString::fromStdString(calls.dump());
                        }
                        if (!m_cancelled && !toolCallsJson.isEmpty() && toolCallsJson != "[]") {
                            MessageData assistantMsg;
                            assistantMsg.role          = "assistant";
                            assistantMsg.content       = sanitizeAnswerText(m_currentStreamBuffer);
                            assistantMsg.reasoning     = m_currentReasoningBuffer;
                            assistantMsg.toolCallsJson = toolCallsJson;
                            assistantMsg.parts         = generatedImages;
                            attachResponseMetadata(assistantMsg);
                            currentMessages().append(assistantMsg);
                            m_sessions[m_currentSessionId].updatedAt =
                                QDateTime::currentDateTime().toString(Qt::ISODate);
                            saveSessions();
                            emit messagesChanged();
                            dispatchToolCalls(toolCallsJson);
                        } else if (
                            !m_cancelled && (!m_currentStreamBuffer.isEmpty() || !m_currentReasoningBuffer.isEmpty() || !m_responseToolStates.isEmpty())
                        ) {
                            MessageData assistantMsg;
                            assistantMsg.role      = "assistant";
                            assistantMsg.content   = sanitizeAnswerText(m_currentStreamBuffer);
                            assistantMsg.reasoning = m_currentReasoningBuffer;
                            assistantMsg.parts     = generatedImages;
                            attachResponseMetadata(assistantMsg);
                            currentMessages().append(assistantMsg);
                            m_sessions[m_currentSessionId].updatedAt =
                                QDateTime::currentDateTime().toString(Qt::ISODate);
                            saveSessions();
                            emit messagesChanged();
                        }
                        if (!generatedImages.isEmpty())
                            emit imageAttachmentsReceived(attachmentVariants(generatedImages));
                        m_currentStreamBuffer.clear();
                        m_currentReasoningBuffer.clear();
                        m_toolCallsBuffer.clear();
                        m_responseToolItemIndexes.clear();
                        finishStream(m_streamProtocolCompleted);
                    }
                    continue;
                }
                // DeepSeek/OpenAI 兼容端点在中途失败时会推一个 HTTP 200 + {"error":{...}} 的 chunk，
                // 之后没有 [DONE]、choices 为空；不在这里处理就会静默变成“响应格式错误”。
                if (obj.contains("error") && !obj["error"].isNull()) {
                    QString reason = extractHttpErrorMessage(
                        QJsonDocument(obj).toJson(QJsonDocument::Compact)
                    );
                    if (reason.isEmpty()) reason = QStringLiteral("响应未完成");
                    if (m_serverToolCallActive) {
                        emit toolCallProgress(QString("已完成：%1").arg(m_serverToolCallName), true);
                        m_serverToolCallActive = false;
                        m_serverToolCallName.clear();
                    }
                    flushEmbeddedContent();
                    m_toolCallsBuffer.clear();
                    emit errorOccurred("API 请求失败\n" + reason);
                    finishStream(false);
                    continue;
                }

                if (!obj.contains("choices") || !obj["choices"].isArray()) continue;

                QJsonArray choices = obj["choices"].toArray();
                if (choices.isEmpty()) continue;
                QJsonObject choice = choices[0].toObject();
                if (choice["finish_reason"].isString())
                    m_streamProtocolCompleted = choice["finish_reason"].toString() == "stop";
                if (!choice.contains("delta")) continue;

                QJsonObject delta = choice["delta"].toObject();

                const QString reasoning = extractReasoningField(delta);
                if (!reasoning.isEmpty()) {
                    appendReasoningChunk(reasoning);
                }

                if (delta.contains("content") && delta["content"].isString()) {
                    emitContentChunk(delta["content"].toString());
                }

                if (delta.contains("tool_calls") && delta["tool_calls"].isArray()) {
                    for (const auto& tcVal : delta["tool_calls"].toArray()) {
                        QJsonObject tc    = tcVal.toObject();
                        int         index = tc["index"].toInt(0);
                        if (!m_toolCallsBuffer.contains(index)) {
                            json buf;
                            buf["id"]       = "";
                            buf["type"]     = "function";
                            buf["function"] = {
                                {"name",      ""},
                                {"arguments", ""}
                            };
                            m_toolCallsBuffer[index] = buf;
                        }
                        auto& buf = m_toolCallsBuffer[index];
                        if (tc.contains("id") && !tc["id"].toString().isEmpty())
                            buf["id"] = tc["id"].toString().toStdString();
                        if (tc.contains("function") && tc["function"].isObject()) {
                            QJsonObject fn = tc["function"].toObject();
                            if (fn.contains("name") && !fn["name"].toString().isEmpty())
                                buf["function"]["name"] = buf["function"]["name"].get<std::string>() + fn["name"].toString().toStdString();
                            if (fn.contains("arguments"))
                                buf["function"]["arguments"] = buf["function"]["arguments"].get<std::string>()
                                                             + fn["arguments"].toString().toStdString();
                        }
                        prepareTool(index, buf);
                    }
                }
            }
        });
    }
}

// -----------------------------------------------------------------------
// handleNetworkReply
// -----------------------------------------------------------------------

void ChatBot::handleNetworkReply(QNetworkReply* reply, bool isStream) {
    if (isStream && m_streamEndEmitted) {
        reply->deleteLater();
        return;
    }
    if (reply->error() == QNetworkReply::NoError) {
        if (isStream) {
            flushEmbeddedContent();
            if (!m_cancelled) reclassifyFinalAnswer();
            if (!m_toolCallsBuffer.isEmpty()) {
                json tcArr = json::array();
                for (auto it = m_toolCallsBuffer.constBegin(); it != m_toolCallsBuffer.constEnd(); ++it)
                    tcArr.push_back(it.value());
                QString     toolCallsJson = QString::fromStdString(tcArr.dump());
                MessageData assistantMsg;
                assistantMsg.role = "assistant";
                if (!m_cancelled) {
                    assistantMsg.content   = m_currentStreamBuffer;
                    assistantMsg.reasoning = m_currentReasoningBuffer;
                }
                assistantMsg.toolCallsJson = toolCallsJson;
                if (!m_cancelled) {
                    attachResponseMetadata(assistantMsg);
                    currentMessages().append(assistantMsg);
                    m_sessions[m_currentSessionId].updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
                    saveSessions();
                    emit messagesChanged();
                }
                dispatchToolCalls(toolCallsJson);
            } else if (!m_currentStreamBuffer.isEmpty() || !m_currentReasoningBuffer.isEmpty() || !m_responseToolStates.isEmpty()) {
                if (!m_cancelled) {
                    MessageData assistantMsg;
                    assistantMsg.role      = "assistant";
                    assistantMsg.content   = m_currentStreamBuffer;
                    assistantMsg.reasoning = m_currentReasoningBuffer;
                    attachResponseMetadata(assistantMsg);
                    currentMessages().append(assistantMsg);
                    m_sessions[m_currentSessionId].updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
                    saveSessions();
                    emit messagesChanged();
                }
            }
            if (m_serverToolCallActive) {
                emit toolCallProgress("服务器工具执行未完成", true);
                m_serverToolCallActive = false;
                m_serverToolCallName.clear();
            }
            if (m_streamProtocolCompleted && !m_cancelled) commitApiUsage();
            finishStream(m_streamProtocolCompleted);
        } else {
            QByteArray    response = reply->readAll();
            QJsonDocument doc      = QJsonDocument::fromJson(response);
            if (!doc.isObject()) {
                emit errorOccurred("API 响应格式错误：不是有效的 JSON 对象");
                reply->deleteLater();
                return;
            }

            QJsonObject obj = doc.object();
            if (obj["usage"].isObject()) stageApiUsage(obj["usage"].toObject());
            // 原生会话标题：非流式在顶层 title / choices[0].message.title / response.title
            if (reply->property("penmodsNativeTitleRequested").toBool()) {
                const QString nativeTitle = extractSessionTitle(obj);
                if (!nativeTitle.isEmpty()) applyNativeSessionTitle(nativeTitle);
            }
            if (usesResponsesApi()) {
                if (obj["status"].toString() != "completed") {
                    const QString detail = obj["error"].toObject()["message"].toString(
                        obj["incomplete_details"].toObject()["reason"].toString("响应未完成")
                    );
                    emit errorOccurred("API 请求失败\n" + detail);
                    m_activeReplies.removeAll(reply);
                    reply->deleteLater();
                    return;
                }
                if (!m_cancelled) commitApiUsage();
                const QJsonArray           output          = obj["output"].toArray();
                for (const auto& value : output) {
                    const auto item = value.toObject();
                    if (item["type"].toString().endsWith("_call") && item["type"].toString() != "function_call")
                        updateServerTool(item, item["status"].toString() == "failed" ? "error" : "done");
                }
                const QVector<MessagePart> generatedImages = persistGeneratedImages(output);
                const QString              toolCallsJson   = responseOutputToolCalls(output);
                QString                    content         = responseOutputText(output);
                QString                    reasoning       = responseOutputReasoning(output);
                const EmbeddedContent      embedded        = splitEmbeddedContent(content);
                content                                    = sanitizeAnswerText(embedded.answer);
                if (!embedded.reasoning.isEmpty()) {
                    if (!reasoning.isEmpty()) reasoning += "\n";
                    reasoning += embedded.reasoning;
                }
                if (content.isEmpty() && !generatedImages.isEmpty()) content = "已生成图片";
                if (!m_cancelled && !reasoning.isEmpty()) emit reasoningChunk(reasoning);
                if (!m_cancelled && !toolCallsJson.isEmpty() && toolCallsJson != "[]") {
                    MessageData assistantMsg;
                    assistantMsg.role          = "assistant";
                    assistantMsg.content       = content;
                    assistantMsg.reasoning     = reasoning;
                    assistantMsg.toolCallsJson = toolCallsJson;
                    assistantMsg.parts         = generatedImages;
                    attachResponseMetadata(assistantMsg);
                    currentMessages().append(assistantMsg);
                    m_sessions[m_currentSessionId].updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
                    saveSessions();
                    emit messagesChanged();
                    dispatchToolCalls(toolCallsJson);
                } else if (!m_cancelled && (!content.isEmpty() || !reasoning.isEmpty() || !m_responseToolStates.isEmpty())) {
                    MessageData assistantMsg;
                    assistantMsg.role      = "assistant";
                    assistantMsg.content   = content;
                    assistantMsg.reasoning = reasoning;
                    assistantMsg.parts     = generatedImages;
                    attachResponseMetadata(assistantMsg);
                    currentMessages().append(assistantMsg);
                    m_sessions[m_currentSessionId].updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
                    saveSessions();
                    completedRound();
                    emit messageReceived(content, true);
                    if (!generatedImages.isEmpty()) emit imageAttachmentsReceived(attachmentVariants(generatedImages));
                    emit messagesChanged();
                } else if (!m_cancelled) {
                    emit errorOccurred("API 响应格式错误：Responses API 未返回文本、图片或工具调用");
                }
                m_activeReplies.removeAll(reply);
                reply->deleteLater();
                return;
            }
            if (!obj.contains("choices") || !obj["choices"].isArray()) {
                // 官方文档：生成中途失败时状态码仍是 200，响应体是 {"error":{...}}，没有 choices。
                // 只有确实是错误体时才展示 API 的 message；否则仍给格式错误提示（不弹原始响应体）。
                const bool hasErrorBody = obj.contains("error") || obj.contains("message") || obj.contains("detail");
                const QString reason    = hasErrorBody ? extractHttpErrorMessage(response) : QString();
                emit errorOccurred(
                    reason.isEmpty() ? QStringLiteral("API 响应格式错误：缺少 choices")
                                     : QStringLiteral("API 请求失败\n") + reason
                );
                reply->deleteLater();
                return;
            }

            QJsonArray choices = obj["choices"].toArray();
            if (choices.isEmpty()) {
                emit errorOccurred("API 响应格式错误：choices 为空");
                reply->deleteLater();
                return;
            }

            if (!m_cancelled) commitApiUsage();
            QJsonObject           choice    = choices.first().toObject();
            QJsonObject           message   = choice["message"].toObject();
            QString               reasoning = extractReasoningField(message);
            const EmbeddedContent embedded  = splitEmbeddedContent(message["content"].toString());
            if (!embedded.reasoning.isEmpty()) {
                if (!reasoning.isEmpty()) reasoning += "\n";
                reasoning += embedded.reasoning;
            }
            if (!m_cancelled && !reasoning.isEmpty()) emit reasoningChunk(reasoning);

            if (message.contains("tool_calls") && message["tool_calls"].isArray()) {
                QJsonDocument tcDoc(message["tool_calls"].toArray());
                QString       toolCallsJson = QString(tcDoc.toJson(QJsonDocument::Compact));
                MessageData   assistantMsg;
                assistantMsg.role = "assistant";
                if (!m_cancelled) {
                    assistantMsg.content   = sanitizeAnswerText(embedded.answer);
                    assistantMsg.reasoning = reasoning;
                }
                assistantMsg.toolCallsJson = toolCallsJson;
                if (!m_cancelled) {
                    attachResponseMetadata(assistantMsg);
                    currentMessages().append(assistantMsg);
                    m_sessions[m_currentSessionId].updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
                    saveSessions();
                    emit messagesChanged();
                }
                dispatchToolCalls(toolCallsJson);
            } else if (message.contains("content") && message["content"].isString()) {
                const QString content = sanitizeAnswerText(embedded.answer);
                if (!m_cancelled) {
                    MessageData assistantMsg;
                    assistantMsg.role      = "assistant";
                    assistantMsg.content   = content;
                    assistantMsg.reasoning = reasoning;
                    attachResponseMetadata(assistantMsg);
                    currentMessages().append(assistantMsg);
                    m_sessions[m_currentSessionId].updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
                    saveSessions();
                    if (choice["finish_reason"].toString() == "stop") completedRound();
                    emit messageReceived(content, true);
                    emit messagesChanged();
                }
            }
        }
    } else {
        if (reply->error() == QNetworkReply::OperationCanceledError && m_cancelled) {
            m_activeReplies.removeAll(reply);
            reply->deleteLater();
            return;
        }

        if (isStream) finishStream(false);

        int        httpStatus   = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        QByteArray responseBody = reply->readAll();
        // 错误体统一解析（error.message / error / message / detail），单行化并截断到 200 字；
        // 解析不出来才退回截断后的原文，绝不把整段响应体弹给用户。
        const QString detailMsg = extractHttpErrorMessage(responseBody);

        QString suggestion;
        if (httpStatus == 401 || httpStatus == 403) suggestion = "API 密钥无效或已过期";
        else if (httpStatus == 400 || httpStatus == 422) suggestion = "请求被服务端拒绝：历史结构或请求参数不被该模型接受";
        else if (httpStatus == 429) suggestion = "请求频率过高，请稍后再试";
        else if (httpStatus >= 500) suggestion = "AI 服务端异常，请稍后重试";
        else if (
            reply->error() == QNetworkReply::ConnectionRefusedError
            || reply->error() == QNetworkReply::HostNotFoundError || reply->error() == QNetworkReply::TimeoutError
        )
            suggestion = "无法连接到 AI 服务，请检查网络连接";
        else suggestion = reply->errorString();

        QStringList parts;
        if (httpStatus > 0) parts << QString("状态码: %1").arg(httpStatus);
        if (!detailMsg.isEmpty()) parts << detailMsg;
        parts << suggestion;
        if (httpStatus == 400 || httpStatus == 422) {
            // 本地校验已经保证结构自洽，仍被拒绝时把结构摘要写进日志（不含密钥/正文）：
            // 用户反馈 400 时可以直接判断是历史损坏还是模型/参数不兼容。
            warn(
                "API {} 拒绝请求: {} | 历史结构: {}",
                httpStatus,
                detailMsg.toStdString(),
                m_lastRequestFacts.toStdString()
            );
            if (m_lastSanitizeRepairs > 0)
                parts << QString("本次已自动清洗 %1 处历史结构，可重试一次").arg(m_lastSanitizeRepairs);
        }
        emit errorOccurred("API 请求失败\n" + parts.join("\n"));
    }

    m_activeReplies.removeAll(reply);
    reply->deleteLater();
}

// -----------------------------------------------------------------------
// editMessage / truncateHistory / deleteMessage / regenerateMessage
// -----------------------------------------------------------------------

void ChatBot::editMessage(int index, const QString& newContent) {
    // 转调带媒体的版本；传空数组时图片仍会被移除，与本接口原有语义一致。
    editMessageWithMedia(index, newContent, QStringLiteral("[]"));
}

// 带媒体的编辑（兼容旧资源库）：mediaParts 只含 image_url 时保持旧语义——只重建图片、保留
// 原文件/音频 part；若 JSON 里带 file/input_audio 条目则按全量替换处理。
void ChatBot::editMessageWithMedia(int index, const QString& newContent, const QString& mediaParts) {
    QString              parseError;
    bool                 fullReplace = false;
    QVector<MessagePart> edited      = parseAttachmentParts(mediaParts, &parseError, &fullReplace);
    if (!parseError.isEmpty()) {
        emit errorOccurred(parseError);
        return;
    }
    applyEditedMessage(index, newContent, edited, fullReplace);
}

// #21-3：编辑时按“完整附件列表”全量替换（可增删图片/文件/音频）；空数组 = 清空全部附件。
void ChatBot::editMessageWithParts(int index, const QString& newContent, const QString& partsJson) {
    QString              parseError;
    bool                 hasNonImageAttachments = false;
    QVector<MessagePart> edited                 = parseAttachmentParts(partsJson, &parseError, &hasNonImageAttachments);
    Q_UNUSED(hasNonImageAttachments);
    if (!parseError.isEmpty()) {
        emit errorOccurred(parseError);
        return;
    }
    applyEditedMessage(index, newContent, edited, true);
}

void ChatBot::applyEditedMessage(
    int                         index,
    const QString&              newContent,
    const QVector<MessagePart>& editedParts,
    bool                        fullReplace
) {
    auto& msgs = currentMessages();
    if (index < 0 || index >= msgs.size()) return;

    if (msgs[index].role != "user") {
        warn("拒绝编辑非用户消息，索引 {} 的 role={}", index, msgs[index].role.toStdString());
        return;
    }

    QVector<MessagePart> parts;
    if (fullReplace) {
        // 全量替换：解析结果里的 image/file/audio 都在；text 条目（附件内容上下文）在下面按文件重算。
        for (const auto& part : editedParts) {
            if (part.type != "text") parts.append(part);
        }
        QStringList   failedFiles;
        QStringList   binaryFiles;
        const QString fileContext = buildFileContext(parts, failedFiles, binaryFiles);
        if (!binaryFiles.isEmpty())
            showToast(QString("%1 个附件不是有效的 UTF-8 文本，未发送").arg(binaryFiles.size()).toStdString());
        if (!failedFiles.isEmpty()) {
            warn("编辑附件未发送给模型: {}", failedFiles.join("、").toStdString());
            showToast(QString("%1 个附件未发送，请检查权限或大小").arg(failedFiles.size()).toStdString());
        }
        if (!fileContext.isEmpty()) {
            MessagePart contextPart;
            contextPart.type = "text";
            contextPart.text = fileContext;
            parts.prepend(contextPart);
        }
    } else {
        // 旧语义：保留原行里的非图片部分（附件内容上下文 + 文件/音频），只替换用户正文与图片。
        bool droppedUserText = false;
        for (const auto& part : msgs[index].parts) {
            if (part.type == "image_url") continue; // 图片由编辑界面传来的集合决定
            if (part.type == "text" && !droppedUserText && part.text == msgs[index].content) {
                droppedUserText = true;
                continue;
            }
            parts.append(part);
        }
        for (const auto& part : editedParts) {
            if (part.type == "image_url") parts.append(part);
        }
    }

    if (hasPdf(parts) && !getCapPdf()) {
        emit errorOccurred(kPdfUnsupported);
        return;
    }

    // 图片落盘：data URL → 本会话附件目录；只带 localPath 的原样保留。
    const QString attachmentRoot = QFileInfo(sessionsFilePath()).absolutePath();
    for (auto& part : parts) {
        if (part.type != "image_url" || !part.url.startsWith("data:", Qt::CaseInsensitive)) continue;
        QString attachmentError;
        if (!AttachmentManager::persistImage(attachmentRoot, m_currentSessionId, part, &attachmentError)) {
            warn("保存图片附件失败: {}", attachmentError.toStdString());
            part.localPath.clear();
        }
        part.url.clear();
    }
    parts.erase(
        std::remove_if(
            parts.begin(),
            parts.end(),
            [](const MessagePart& part) {
                return part.type == "image_url" && part.url.isEmpty() && part.localPath.isEmpty();
            }
        ),
        parts.end()
    );

    const bool hadImage =
        std::any_of(parts.cbegin(), parts.cend(), [](const MessagePart& part) { return part.type == "image_url"; });
    const bool hasAnyAttachment = std::any_of(parts.cbegin(), parts.cend(), [this](const MessagePart& part) {
        return (part.type == "text" && !part.text.isEmpty()) || part.type == "image_url" || isPdfPart(part)
            || (part.type == "input_audio" && getCapAudio() && !usesResponsesApi());
    });
    // 文字与附件都空：拒绝（编辑里“全删”等于删除消息，不走该接口）。
    if (newContent.trimmed().isEmpty() && !hasAnyAttachment) {
        emit errorOccurred("没有可发送的文字或媒体内容");
        return;
    }

    auto& target = msgs[index];
    if (newContent.isEmpty()) {
        // 空正文占位与 finishMediaMessage / QML 保持一致，行签名靠它比对。
        target.content = hadImage ? QStringLiteral("[图片]") : QStringLiteral("请阅读附件内容");
    } else {
        target.content = newContent;
    }
    target.parts = parts;
    if (!newContent.isEmpty() && !target.parts.isEmpty()) {
        MessagePart textPart;
        textPart.type = "text";
        textPart.text = newContent;
        target.parts.prepend(textPart);
    }
    msgs.resize(index + 1);

    m_sessions[m_currentSessionId].contextSummary = {};
    m_sessions[m_currentSessionId].updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
    saveSessions();
    emit messagesChanged();
    // 图片被删/替换后，旧附件文件（sha256 命名）不再被任何消息引用 → 清理孤儿文件。
    pruneSessionAttachments(m_currentSessionId);

    // 编辑用户消息后重新请求。
    if (msgs[index].role != "user") return;

    QJsonArray  apiMessages;
    QJsonObject sysMsg;
    sysMsg["role"]    = "system";
    sysMsg["content"] = m_defaultPrompt;
    apiMessages.append(sysMsg);
    for (const auto& msg : msgs) apiMessages.append(messageToJson(msg));
    makeApiRequest(apiMessages);
}

void ChatBot::truncateHistory(int index) {
    auto& msgs = currentMessages();
    if (index < 0 || index >= msgs.size()) return;
    msgs.resize(index);
    m_sessions[m_currentSessionId].contextSummary = {};
    m_sessions[m_currentSessionId].updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
    saveSessions();
    emit messagesChanged();
    // 被截断消息的附件不再被引用 → 清理本会话孤儿附件（#21-3）。
    pruneSessionAttachments(m_currentSessionId);
}

void ChatBot::deleteMessage(int index) {
    auto& msgs = currentMessages();
    if (index < 0 || index >= msgs.size()) return;
    msgs.remove(index);
    m_sessions[m_currentSessionId].contextSummary = {};
    m_sessions[m_currentSessionId].updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
    saveSessions();
    emit messagesChanged();
    // 删除消息后清理不再被引用的附件文件（#21-3）。
    pruneSessionAttachments(m_currentSessionId);
}

void ChatBot::regenerateMessage(int index) {
    auto& msgs = currentMessages();
    if (index < 0 || index >= msgs.size()) return;
    if (msgs[index].role != "assistant") {
        error("只能重新生成 AI 消息，索引 {} 处的消息不是 AI 消息", index);
        return;
    }

    int userMessageIndex = -1;
    for (int i = index - 1; i >= 0; i--) {
        if (msgs[i].role == "user") {
            userMessageIndex = i;
            break;
        }
    }
    if (userMessageIndex == -1) {
        error("找不到对应于 AI 消息的用户消息，索引: {}", index);
        return;
    }

    if (hasPdf(msgs[userMessageIndex].parts) && !getCapPdf()) {
        emit errorOccurred(kPdfUnsupported);
        return;
    }

    msgs.resize(userMessageIndex + 1);
    m_sessions[m_currentSessionId].contextSummary = {};
    m_sessions[m_currentSessionId].updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
    saveSessions();
    emit messagesChanged();
    // 重新生成会截断后续回答（含生成的图片）→ 清理不再被引用的附件（#21-3）。
    pruneSessionAttachments(m_currentSessionId);

    QJsonArray  apiMessages;
    QJsonObject sysMsg;
    sysMsg["role"]    = "system";
    sysMsg["content"] = m_defaultPrompt;
    apiMessages.append(sysMsg);
    for (const auto& msg : msgs) apiMessages.append(messageToJson(msg));
    makeApiRequest(apiMessages);
}

// -----------------------------------------------------------------------
// clearHistory / saveMessages
// -----------------------------------------------------------------------

void ChatBot::clearHistory() {
    cancelRequest();

    currentMessages().clear();
    m_sessions[m_currentSessionId].contextSummary = {};
    m_responseToolStates.clear();
    m_responseMessageId.clear();
    m_sessions[m_currentSessionId].updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
    saveSessions();
    emit messagesChanged();
    // 清空历史后本会话附件目录里已无引用 → 全部清理（#21-3）。
    pruneSessionAttachments(m_currentSessionId);
}

// 中止 shell 调用，只发信号不写历史
void ChatBot::abortPendingShellExecs(const QString& reason) {
    QStringList shellKeys;
    for (auto it = m_activeShellExecs.constBegin(); it != m_activeShellExecs.constEnd(); ++it)
        shellKeys.append(it.key());
    for (const auto& key : shellKeys) cleanupShellExec(key);

    while (!m_pendingShellExecs.isEmpty()) {
        auto pending = m_pendingShellExecs.takeFirst();
        emit shellCommandFinished(pending.toolCallId, false, reason, pending.command);
    }
}

void ChatBot::cancelRequest() {
    m_cancelled = true;
    ++m_requestSeq;
    abortActiveReplies();
    finishOutstandingTools("cancelled", "已取消");
    abortPendingShellExecs("用户取消了请求");
    m_toolFlushScheduled = false;

    persistPartialResponse();
    m_currentStreamBuffer.clear();
    m_currentReasoningBuffer.clear();
    m_embeddedContentBuffer.clear();
    m_embeddedReasoningActive = false;
    m_responseBuffer.clear();
    m_toolCallsBuffer.clear();
    m_responseToolItemIndexes.clear();
    m_serverToolCallActive = false;
    m_serverToolCallName.clear();
    saveSessions();

    // 补齐本轮未完成的工具调用结果
    resolvePendingToolCalls("本次请求已中断，该工具调用已取消。");

    emit requestCancelled();
}

bool ChatBot::resetService() {
    if (m_resetting) {
        warn("resetService: 正在重置中，忽略重复调用");
        return false;
    }
    m_resetting = true;
    info("开始重置 AI 服务");

    // 1) 先让所有在途网络/工具/Shell 回调失效：递增 requestSeq，并打开 cancelled 标志。
    m_cancelled = true;
    ++m_requestSeq;

    // 2) 取消活动网络请求（abortActiveReplies 内部先取副本/清表，再 disconnect→abort→deleteLater，
    //    不会在迭代中 re-enter finished 回调）。
    abortActiveReplies();

    // 3) pending tool call 落终态（只更新 toolStates/UI；不把 tool 结果写进历史）。
    //    publishTool 内部会在需要时保存一次会话，这里不再额外 saveSessions。
    finishOutstandingTools("cancelled", "AI 服务已重置");

    // 4) 终止 Shell（活动/排队/待确认全部取消）；其结果提交因 requestSeq/批次已变会被丢弃。
    abortAllShellExecs("AI 服务已重置，Shell 执行已取消");

    // 5) 只 persist 一次已流出的部分回答；必须在清空流式缓冲之前（否则部分内容丢失）。
    persistPartialResponse();

    // 6) 清空流式/工具调用的临时状态；不 touch m_sessions/currentMessages（保留历史与已保存消息）。
    m_toolCallBatch.clear();
    m_toolFlushScheduled = false;
    m_currentStreamBuffer.clear();
    m_currentReasoningBuffer.clear();
    m_embeddedContentBuffer.clear();
    m_embeddedReasoningActive = false;
    m_responseBuffer.clear();
    m_toolCallsBuffer.clear();
    m_responseToolItemIndexes.clear();
    m_serverToolCallActive = false;
    m_serverToolCallName.clear();
    m_responseToolStates.clear();
    m_responseMessageId.clear();
    m_responseSessionId.clear();
    m_streamEndEmitted = false;
    m_cancelled        = false;
    m_lastModelError.clear();

    // 7) 重读 AI 配置：复用 reloadConfig 的路径（applyAiConfigReload），不新增信号连接、不新建单例。
    bool ok = true;
    try {
        applyAiConfigReload();
    } catch (const std::exception& error) {
        ok = false;
        warn("resetService: 重新读取 AI 配置失败: {}", error.what());
    } catch (...) {
        ok = false;
        warn("resetService: 重新读取 AI 配置失败（未知异常）");
    }

    m_resetting = false;
    emit messagesChanged();
    if (ok) {
        info("AI 服务已重置（会话历史保留）");
        showToast("AI 服务已重置");
        emit requestCancelled(); // 让页面退出“生成中/等待中”状态
    } else {
        showToast("重置失败：配置读取异常，请检查后重试");
    }
    return ok;
}

void ChatBot::saveMessages() {
    QString saveDir = "/userdisk/Music/AI/Saved";
    QDir    dir(saveDir);
    if (!dir.exists()) dir.mkpath(saveDir);

    QString fileName = "chat_" + QDateTime::currentDateTime().toString("yyyyMMdd_hhmmss") + ".md";
    QString savePath = saveDir + "/" + fileName;

    QFile file(savePath);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        error("无法打开文件进行写入: {}", savePath.toStdString());
        emit errorOccurred("保存聊天记录失败\n路径: " + savePath + "\n请检查磁盘空间或目录权限");
        return;
    }

    QTextStream out(&file);
    out.setCodec("UTF-8");
    out << tr("# AI 聊天记录\n");
    out << QDateTime::currentDateTime().toString("保存时间: yyyy-MM-dd hh:mm:ss") << tr("\n\n");

    for (const auto& msg : currentMessages()) {
        if (msg.role == "user")
            out << tr("我：\n") << (msg.isMultimodal() ? "[多模态消息]" : msg.content) << tr("\n\n");
        else if (msg.role == "assistant") out << tr("AI：\n") << msg.content << tr("\n\n");
    }

    file.close();
    showToast("保存成功");
}

// -----------------------------------------------------------------------
// getMessages（QML property getter）
// -----------------------------------------------------------------------

QVariantList ChatBot::getMessages() const {
    QVariantList messageList;
    if (!m_sessions.contains(m_currentSessionId)) return messageList;

    for (const auto& msg : m_sessions[m_currentSessionId].messages) {
        QVariantMap m;
        m["messageId"]     = msg.messageId;
        m["toolStates"]    = msg.toolStates;
        m["role"]          = msg.role;
        m["content"]       = msg.content;
        m["toolCallsJson"] = msg.toolCallsJson;
        m["toolCallId"]    = msg.toolCallId;
        m["reasoning"]     = msg.reasoning;
        if (msg.isMultimodal()) {
            QVariantList partsList;
            for (const auto& part : msg.parts) {
                QVariantMap pm;
                pm["type"]      = part.type;
                pm["text"]      = part.text;
                pm["url"]       = part.url;
                pm["format"]    = part.format;
                pm["localPath"] = part.localPath;
                pm["source"]    = part.localPath.isEmpty() ? part.url : QUrl::fromLocalFile(part.localPath).toString();
                pm["name"]      = part.name;
                pm["mimeType"]  = part.mimeType;
                pm["language"]  = part.language;
                pm["size"]      = part.size;
                partsList.append(pm);
            }
            m["parts"] = partsList;
        }
        messageList.append(m);
    }
    return messageList;
}

// -----------------------------------------------------------------------
// Getters / Setters
// -----------------------------------------------------------------------

QString ChatBot::getApiKey() const { return m_apiKey; }

void ChatBot::setApiKey(const QString& key) {
    if (m_apiKey == key) return;
    m_apiKey = key;
    invalidateBalance();
    emit apiKeyChanged();
}

QString ChatBot::getApiEndpoint() const { return m_apiEndpoint; }

void ChatBot::setApiEndpoint(const QString& endpoint) {
    if (m_apiEndpoint == endpoint) return;
    m_apiEndpoint = endpoint;
    invalidateBalance();
    emit apiEndpointChanged();
    emit activeModelCapabilitiesChanged();
}

QString ChatBot::getModel() const { return m_model; }

QString ChatBot::getApiProtocol() const { return m_apiProtocol; }

void ChatBot::setModel(const QString& model) {
    if (m_model == model) return;
    m_model = model;
    emit modelChanged();
    emit activeModelCapabilitiesChanged();
}

qreal ChatBot::getTemperature() const { return m_temperature; }

void ChatBot::setTemperature(qreal temp) {
    if (m_temperature == temp) return;
    m_temperature = temp;
    emit temperatureChanged();
}

QString ChatBot::getDefaultPrompt() const { return m_defaultPrompt; }

void ChatBot::setDefaultPrompt(const QString& prompt) {
    if (m_defaultPrompt == prompt) return;
    m_defaultPrompt = prompt;
    emit defaultPromptChanged();
}

bool ChatBot::getIsStreaming() const { return m_isStreaming; }

void ChatBot::setIsStreaming(bool streaming) {
    if (m_isStreaming == streaming) return;
    m_isStreaming = streaming;
    auto& config  = mod::Config::getInstance();
    json  aiCfg   = config.read("ai");
    if (aiCfg.is_null()) aiCfg = json::object();
    // 顶层与 chatbot 下都写一份
    aiCfg["streaming"] = streaming;
    if (!aiCfg.contains("chatbot") || !aiCfg["chatbot"].is_object()) aiCfg["chatbot"] = json::object();
    aiCfg["chatbot"]["streaming"] = streaming;
    config.write("ai", aiCfg, true);
    emit isStreamingChanged();
}

void ChatBot::setProxyVisionModelId(const QString& v) {
    if (m_proxyVisionModelId == v) return;
    m_proxyVisionModelId = v;
    emit proxyVisionSettingsChanged();
}

void ChatBot::setProxyVisionPrompt(const QString& v) {
    if (m_proxyVisionPrompt == v) return;
    m_proxyVisionPrompt = v;
    emit proxyVisionSettingsChanged();
}

// -----------------------------------------------------------------------
// 多模型管理
// -----------------------------------------------------------------------

namespace {

const char* kDefaultProxyVisionPrompt = "请详细描述这张图片的内容。如果图片中有文字，请完整转录。";

bool containsKey(const json& obj, const char* key) { return obj.is_object() && obj.find(key) != obj.end(); }

std::string readString(const json& obj, const char* key, const std::string& fallback = std::string()) {
    if (!obj.is_object()) return fallback;
    const auto it = obj.find(key);
    if (it == obj.end() || !it->is_string()) return fallback;
    return it->get<std::string>();
}

int readInt(const json& obj, const char* key, int fallback) {
    if (!obj.is_object()) return fallback;
    const auto it = obj.find(key);
    if (it == obj.end()) return fallback;
    if (it->is_number_integer()) return it->get<int>();
    if (it->is_number_unsigned()) return static_cast<int>(it->get<unsigned>());
    if (it->is_number_float()) return static_cast<int>(it->get<double>());
    if (it->is_string()) {
        try {
            return std::stoi(it->get<std::string>());
        } catch (...) {}
    }
    return fallback;
}

double readDouble(const json& obj, const char* key, double fallback) {
    if (!obj.is_object()) return fallback;
    const auto it = obj.find(key);
    if (it == obj.end()) return fallback;
    if (it->is_number()) return it->get<double>();
    if (it->is_string()) {
        try {
            return std::stod(it->get<std::string>());
        } catch (...) {}
    }
    return fallback;
}

bool readBool(const json& obj, const char* key, bool fallback) {
    if (!obj.is_object()) return fallback;
    const auto it = obj.find(key);
    if (it == obj.end()) return fallback;
    if (it->is_boolean()) return it->get<bool>();
    if (it->is_number()) return it->get<double>() != 0.0;
    if (it->is_string()) {
        const std::string value = it->get<std::string>();
        if (value == "true" || value == "1") return true;
        if (value == "false" || value == "0" || value.empty()) return false;
    }
    return fallback;
}

std::string trimCopy(std::string value) {
    const auto notSpace = [](unsigned char c) { return !std::isspace(c); };
    value.erase(value.begin(), std::find_if(value.begin(), value.end(), notSpace));
    value.erase(std::find_if(value.rbegin(), value.rend(), notSpace).base(), value.end());
    return value;
}

std::string slugifyModelId(const std::string& source) {
    std::string out;
    bool        lastDash = false;
    for (unsigned char c : source) {
        if (std::isalnum(c)) {
            out.push_back(static_cast<char>(std::tolower(c)));
            lastDash = false;
        } else if (!out.empty() && !lastDash) {
            out.push_back('-');
            lastDash = true;
        }
    }
    while (!out.empty() && out.back() == '-') out.pop_back();
    if (out.empty()) out = "model";
    return out;
}

// 新建模型的默认模板（id/name 由用户填写；其余字段给编辑页可直接使用的默认值）
json emptyModelTemplate() {
    json model;
    model["id"]                      = "";
    model["name"]                    = "";
    model["provider"]                = "";
    model["endpoint"]                = "";
    model["apiKey"]                  = "";
    model["modelId"]                 = "";
    model["apiProtocol"]             = "chat_completions";
    model["temperature"]             = 0.7;
    model["maxContextSize"]          = 0;
    model["reasoningEffort"]         = "";
    model["nativeWebSearchEnabled"]  = false;
    model["nativeWebSearchProvider"] = "auto";
    model["deepseekAdapter"]         = false;
    model["capabilities"]            = json{
        {"text",            true },
        {"vision",          false},
        {"audio",           false},
        {"toolCall",        false},
        {"reasoning",       false},
        {"imageGeneration", false},
        {"pdf",             false},
        {"nativeWebTools",  false},
        {"fileParsing",     false},
        {"readUrl",         false},
        {"sessionTitle",    false},
        {"metaMarker",      false}
    };
    model["extraParams"]        = json::object();
    model["proxyVisionModelId"] = "";
    model["proxyVisionPrompt"]  = "";
    return model;
}

} // namespace

bool ChatBot::parseExtraParams(const json& raw, json& out, std::string& error) {
    out = json::object();
    error.clear();
    if (raw.is_null()) return true;
    if (raw.is_object()) {
        if (static_cast<int>(raw.dump().size()) > kModelExtraParamsMaxBytes) {
            error = "自定义请求体参数过大（上限 4096 字节）";
            return false;
        }
        out = raw;
        return true;
    }
    if (!raw.is_string()) {
        error = "自定义请求体参数必须是 JSON object";
        return false;
    }

    std::string text = raw.get<std::string>();
    if (trimCopy(text).empty()) return true;
    if (static_cast<int>(text.size()) > kModelExtraParamsMaxBytes * 8) {
        error = "自定义请求体参数过大（上限 4096 字节）";
        return false;
    }

    json parsed = json::parse(text, nullptr, false);
    // 旧版本 QML 会 JSON.stringify 一个字符串字段、后端再 parse，于是配置里留下 string 套 string。
    // 这里最多再拆一层；仍拆不出 object 就按非法处理（不静默改写用户数据）。
    for (int depth = 0; depth < 1 && parsed.is_string(); ++depth)
        parsed = json::parse(parsed.get<std::string>(), nullptr, false);

    if (parsed.is_discarded() || !parsed.is_object()) {
        error = "自定义请求体参数不是合法的 JSON object";
        return false;
    }
    if (static_cast<int>(parsed.dump().size()) > kModelExtraParamsMaxBytes) {
        error = "自定义请求体参数过大（上限 4096 字节）";
        return false;
    }
    out = parsed;
    return true;
}

void ChatBot::initModels() {
    json aiCfg = mod::Config::getInstance().read("ai");
    if (!aiCfg.is_object()) aiCfg = json::object();

    m_modelWarnings.clear();

    const bool hasModels = aiCfg.contains("models") && aiCfg["models"].is_array() && !aiCfg["models"].empty();
    m_modelsData         = json::object();
    if (hasModels) {
        m_modelsData["models"]        = aiCfg["models"];
        m_modelsData["activeModelId"] = readString(aiCfg, "activeModelId", "");
    } else {
        info("创建默认模型配置");
        json defaultModel;
        defaultModel["id"]                      = m_model.toStdString();
        defaultModel["name"]                    = "DeepSeek V4.1 Flash";
        defaultModel["provider"]                = "DeepSeek";
        defaultModel["endpoint"]                = m_apiEndpoint.toStdString();
        defaultModel["apiKey"]                  = m_apiKey.toStdString();
        defaultModel["modelId"]                 = m_model.toStdString();
        defaultModel["apiProtocol"]             = "chat_completions";
        defaultModel["temperature"]             = m_temperature;
        defaultModel["maxContextSize"]          = 0;
        defaultModel["reasoningEffort"]         = "";
        defaultModel["nativeWebSearchEnabled"]  = false;
        defaultModel["nativeWebSearchProvider"] = "auto";
        defaultModel["deepseekAdapter"]         = false;
        defaultModel["capabilities"]            = json{
            {"text",            true },
            {"vision",          false},
            {"audio",           false},
            {"toolCall",        false},
            {"reasoning",       false},
            {"imageGeneration", false},
            {"pdf",             false},
            {"nativeWebTools",  false},
            {"fileParsing",     false},
            {"readUrl",         false},
            {"sessionTitle",    false},
            {"metaMarker",      false}
        };
        defaultModel["extraParams"]        = json::object();
        defaultModel["proxyVisionModelId"] = "";
        defaultModel["proxyVisionPrompt"]  = kDefaultProxyVisionPrompt;
        m_modelsData["models"]             = json::array({defaultModel});
        m_modelsData["activeModelId"]      = m_model.toStdString();
    }

    normalizeModelsData();
    if (!hasModels) saveModels();

    const std::string activeId = readString(m_modelsData, "activeModelId", "");
    for (const auto& model : m_modelsData["models"]) {
        if (!activeId.empty() && readString(model, "id", "") == activeId) {
            applyModelConfig(model);
            break;
        }
    }
}

void ChatBot::saveModels() {
    json aiCfg = mod::Config::getInstance().read("ai");
    if (!aiCfg.is_object()) aiCfg = json::object();
    // 只写入归一化后的模型数据；编辑页临时字段在 normalizeModel 里已经剥离。
    aiCfg["models"]        = m_modelsData.value("models", json::array());
    aiCfg["activeModelId"] = readString(m_modelsData, "activeModelId", "");
    mod::Config::getInstance().write("ai", aiCfg);
}

void ChatBot::setReasoningEffort(const QString& effort) {
    // 值域与模型设置页 ModelDetailPage.qml 的 reasoningEffortLabel 完全一致：
    // ""（默认）/ none（关闭）/ minimal（极低）/ low（低）/ medium（中）/ high（高）/ xhigh（极高）。
    static const QStringList allowed = {
        QString(),       QStringLiteral("none"), QStringLiteral("minimal"), QStringLiteral("low"),
        QStringLiteral("medium"), QStringLiteral("high"), QStringLiteral("xhigh")
    };
    if (!allowed.contains(effort)) {
        warn("忽略非法的 reasoningEffort: {}", effort.toStdString());
        return;
    }
    if (m_reasoningEffort == effort) return;
    m_reasoningEffort = effort;
    // 只写当前活动模型：多个模型各留各的 effort，切换模型后按各自配置生效。
    const std::string activeId = readString(m_modelsData, "activeModelId", "");
    bool              updated  = false;
    for (auto& model : m_modelsData["models"]) {
        if (!model.is_object() || readString(model, "id", "") != activeId) continue;
        model["reasoningEffort"] = effort.toStdString();
        updated                  = true;
        break;
    }
    if (updated) saveModels();
    emit reasoningEffortChanged();
    info("活动模型的 reasoningEffort 已设为: {}", effort.toStdString());
}

// 单个模型归一化：缺字段补默认、错类型转默认，并兼容旧格式（extraParams 字符串、
// capabilities 缺失/字符串数组、旧 nativeWebSearch 键名等）。必须幂等。
json ChatBot::normalizeModel(const json& raw, const std::string& fallbackId, std::string& warning) const {
    warning.clear();
    json out = raw.is_object() ? raw : json::object();

    // 编辑页/摘要接口用的临时字段，绝不能写回配置
    for (const char* transient : {"isNew", "isActive", "apiKeySet", "normalizeWarning", "extraParamsError", "missing"})
        out.erase(transient);

    std::string id = readString(raw, "id", "");
    if (id.empty()) id = fallbackId;
    if (id.empty()) id = "model";
    out["id"]       = id;
    out["name"]     = readString(raw, "name", id);
    out["provider"] = readString(raw, "provider", "");
    out["endpoint"] = readString(raw, "endpoint", "");
    out["modelId"]  = readString(raw, "modelId", "");
    out["apiKey"]   = readString(raw, "apiKey", "");
    out["apiProtocol"] =
        readString(raw, "apiProtocol", "chat_completions") == "responses" ? "responses" : "chat_completions";

    double temperature = readDouble(raw, "temperature", 0.7);
    if (!std::isfinite(temperature)) temperature = 0.7;
    out["temperature"] = std::max(0.0, std::min(2.0, temperature));

    out["maxContextSize"] = std::max(0, readInt(raw, "maxContextSize", 0));

    static const std::set<std::string> reasoningEfforts = {"none", "minimal", "low", "medium", "high", "xhigh"};
    std::string                        effort           = readString(raw, "reasoningEffort", "");
    if (reasoningEfforts.find(effort) == reasoningEfforts.end()) effort.clear();
    out["reasoningEffort"] = effort;

    // nativeWebSearch：新键优先，旧键名兼容
    bool webSearchEnabled = readBool(raw, "nativeWebSearchEnabled", false);
    if (!containsKey(raw, "nativeWebSearchEnabled") && containsKey(raw, "webSearchEnabled"))
        webSearchEnabled = readBool(raw, "webSearchEnabled", false);
    out["nativeWebSearchEnabled"] = webSearchEnabled;

    static const std::set<std::string> webSearchProviders = {"auto", "openai", "xai", "compatible"};
    std::string                        webSearchProvider  = readString(raw, "nativeWebSearchProvider", "auto");
    if (webSearchProviders.find(webSearchProvider) == webSearchProviders.end()) {
        const std::string legacy = readString(raw, "webSearchProvider", "");
        webSearchProvider        = webSearchProviders.count(legacy) ? legacy : "auto";
    }
    out["nativeWebSearchProvider"] = webSearchProvider;
    // DeepSeek 官方 API 适配开关。只做布尔归一化（缺字段/false），
    // “是否真的生效”统一由 deepseekAdapterActive()（开关 + 官方域名）判定。
    out["deepseekAdapter"] = readBool(raw, "deepseekAdapter", false);

    // capabilities：object（当前格式）/ 字符串数组（旧格式“支持的能力名列表”）/ 缺失
    json caps = json::object();
    if (containsKey(raw, "capabilities") && raw["capabilities"].is_object()) {
        caps = raw["capabilities"];
    } else if (containsKey(raw, "capabilities") && raw["capabilities"].is_array()) {
        for (const auto& item : raw["capabilities"])
            if (item.is_string()) caps[item.get<std::string>()] = true;
    }
    json capOut;
    capOut["text"]            = readBool(caps, "text", true);
    capOut["vision"]          = readBool(caps, "vision", false);
    capOut["audio"]           = readBool(caps, "audio", false);
    capOut["toolCall"]        = readBool(caps, "toolCall", false);
    capOut["reasoning"]       = readBool(caps, "reasoning", false);
    capOut["imageGeneration"] = readBool(caps, "imageGeneration", false);
    capOut["pdf"]             = readBool(caps, "pdf", false);
    // DeepSeek 适配专用能力：旧配置缺字段时一律 false（不会因此判成非法模型）
    capOut["nativeWebTools"] = readBool(caps, "nativeWebTools", false);
    capOut["fileParsing"]    = readBool(caps, "fileParsing", false);
    capOut["readUrl"]        = readBool(caps, "readUrl", false);
    capOut["sessionTitle"]   = readBool(caps, "sessionTitle", false);
    capOut["metaMarker"]     = readBool(caps, "metaMarker", false);
    // 未知能力字段原样保留（前向兼容）
    for (auto it = caps.begin(); it != caps.end(); ++it)
        if (!capOut.contains(it.key())) capOut[it.key()] = it.value();
    out["capabilities"] = capOut;

    json        extraParams;
    std::string extraParamsError;
    const json  rawExtra = containsKey(raw, "extraParams") ? raw["extraParams"] : json();
    if (parseExtraParams(rawExtra, extraParams, extraParamsError)) {
        out["extraParams"] = extraParams;
    } else {
        out["extraParams"] = json::object();
        warning            = extraParamsError;
    }

    out["proxyVisionModelId"] = readString(raw, "proxyVisionModelId", "");
    out["proxyVisionPrompt"]  = containsKey(raw, "proxyVisionPrompt") ? readString(raw, "proxyVisionPrompt", "")
                                                                      : std::string(kDefaultProxyVisionPrompt);
    return out;
}

void ChatBot::normalizeModelsData() {
    m_modelWarnings.clear();
    if (!m_modelsData.is_object()) m_modelsData = json::object();
    if (!m_modelsData.contains("models") || !m_modelsData["models"].is_array()) m_modelsData["models"] = json::array();

    json                  normalized = json::array();
    std::set<std::string> usedIds;
    int                   index = 0;
    for (const auto& raw : m_modelsData["models"]) {
        ++index;
        if (!raw.is_object()) {
            warn("忽略第 {} 个非对象的模型配置", index);
            continue;
        }
        std::string       warning;
        json              model  = normalizeModel(raw, "model-" + std::to_string(index), warning);
        std::string       id     = readString(model, "id", "model-" + std::to_string(index));
        const std::string base   = id;
        int               suffix = 2;
        while (usedIds.find(id) != usedIds.end()) id = base + "-" + std::to_string(suffix++);
        model["id"] = id;
        usedIds.insert(id);
        if (!warning.empty()) {
            m_modelWarnings.insert(QString::fromStdString(id), QString::fromStdString(warning));
            warn("模型 {} 的自定义请求体参数已忽略：{}", id, warning);
        }
        normalized.push_back(model);
    }
    m_modelsData["models"] = normalized;

    std::string activeId = readString(m_modelsData, "activeModelId", "");
    bool        found    = false;
    if (!activeId.empty()) {
        for (const auto& model : normalized)
            if (readString(model, "id", "") == activeId) found = true;
    }
    if (!found) activeId = normalized.empty() ? "" : readString(normalized[0], "id", "");
    m_modelsData["activeModelId"] = activeId;
}

void ChatBot::applyModelConfig(const json& modelObj) {
    const QString previousEndpoint = m_apiEndpoint;
    const QString previousKey      = m_apiKey;
    m_apiEndpoint = QString::fromStdString(readString(modelObj, "endpoint", ""));
    m_apiKey      = QString::fromStdString(readString(modelObj, "apiKey", ""));
    if (m_apiEndpoint != previousEndpoint || m_apiKey != previousKey) invalidateBalance();
    m_model       = QString::fromStdString(readString(modelObj, "modelId", ""));
    m_apiProtocol = QString::fromStdString(readString(modelObj, "apiProtocol", "chat_completions"));
    if (m_apiProtocol != "responses") m_apiProtocol = "chat_completions";
    m_temperature = readDouble(modelObj, "temperature", 0.7);
    if (!std::isfinite(m_temperature)) m_temperature = 0.7;
    m_temperature = std::max(0.0, std::min(2.0, m_temperature));

    json        extraParams;
    std::string extraParamsError;
    if (!parseExtraParams(
            containsKey(modelObj, "extraParams") ? modelObj["extraParams"] : json(),
            extraParams,
            extraParamsError
        ))
        extraParams = json::object();
    m_extraParams = extraParams;

    m_maxContextSize = std::max(0, readInt(modelObj, "maxContextSize", 0));

    static const QStringList reasoningEfforts = {"none", "minimal", "low", "medium", "high", "xhigh"};
    m_reasoningEffort                         = QString::fromStdString(readString(modelObj, "reasoningEffort", ""));
    if (!reasoningEfforts.contains(m_reasoningEffort)) m_reasoningEffort.clear();

    m_nativeWebSearchEnabled                    = readBool(modelObj, "nativeWebSearchEnabled", false);
    static const QStringList webSearchProviders = {"auto", "openai", "xai", "compatible"};
    m_nativeWebSearchProvider = QString::fromStdString(readString(modelObj, "nativeWebSearchProvider", "auto"));
    if (!webSearchProviders.contains(m_nativeWebSearchProvider)) m_nativeWebSearchProvider = "auto";

    // DeepSeek 官方 API 适配：旧配置没有这些键时必须落到 false，不能把旧模型判成非法或被当成已适配
    m_deepseekAdapter = readBool(modelObj, "deepseekAdapter", false);

    const QString oldProxyVisionModelId = m_proxyVisionModelId;
    const QString oldProxyVisionPrompt  = m_proxyVisionPrompt;
    m_proxyVisionModelId                = QString::fromStdString(readString(modelObj, "proxyVisionModelId", ""));
    m_proxyVisionPrompt = QString::fromStdString(readString(modelObj, "proxyVisionPrompt", kDefaultProxyVisionPrompt));

    m_capText            = true;
    m_capVision          = false;
    m_capAudio           = false;
    m_capToolCall        = false;
    m_capReasoning       = false;
    m_capImageGeneration = false;
    m_capPdf             = false;
    m_capNativeWebTools  = false;
    m_capFileParsing     = false;
    m_capReadUrl         = false;
    m_capSessionTitle    = false;
    m_capMetaMarker      = false;
    if (containsKey(modelObj, "capabilities") && modelObj["capabilities"].is_object()) {
        const auto& cap      = modelObj["capabilities"];
        m_capText            = readBool(cap, "text", true);
        m_capVision          = readBool(cap, "vision", false);
        m_capAudio           = readBool(cap, "audio", false);
        m_capToolCall        = readBool(cap, "toolCall", false);
        m_capReasoning       = readBool(cap, "reasoning", false);
        m_capImageGeneration = readBool(cap, "imageGeneration", false);
        m_capPdf             = readBool(cap, "pdf", false);
        // DeepSeek 适配的五个能力：缺字段一律 false
        m_capNativeWebTools = readBool(cap, "nativeWebTools", false);
        m_capFileParsing    = readBool(cap, "fileParsing", false);
        m_capReadUrl        = readBool(cap, "readUrl", false);
        m_capSessionTitle   = readBool(cap, "sessionTitle", false);
        m_capMetaMarker     = readBool(cap, "metaMarker", false);
    }
    emit activeModelCapabilitiesChanged();
    // reasoningEffort 是活动模型的字段，切模型后 QML 的绑定要跟着刷新。
    emit reasoningEffortChanged();
    if (oldProxyVisionModelId != m_proxyVisionModelId || oldProxyVisionPrompt != m_proxyVisionPrompt)
        emit proxyVisionSettingsChanged();
}

QString ChatBot::getModels() {
    const std::string activeId = readString(m_modelsData, "activeModelId", "");
    json              out      = json::object();
    json              list     = json::array();
    for (const auto& model : m_modelsData.value("models", json::array())) {
        json copy = model;
        copy.erase("apiKey"); // 旧资源库同样拿不到完整密钥；保存时未提交 apiKey 不会清空已存值
        copy["apiKeySet"] = !readString(model, "apiKey", "").empty();
        copy["isActive"]  = readString(model, "id", "") == activeId;
        list.push_back(std::move(copy));
    }
    out["models"]        = list;
    out["activeModelId"] = activeId;
    return QString::fromStdString(out.dump(2));
}

QString ChatBot::getModelSummaries() {
    // 列表页只需要的字段：不含 apiKey / extraParams / prompts，避免每次刷新序列化整份配置
    const std::string activeId = readString(m_modelsData, "activeModelId", "");
    const json        models   = m_modelsData.value("models", json::array());
    json              out      = json::object();
    json              list     = json::array();
    for (const auto& model : models) {
        const std::string id            = readString(model, "id", "");
        json              capabilities  = json::object();
        const json&       cap           = model["capabilities"];
        capabilities["text"]            = readBool(cap, "text", true);
        capabilities["vision"]          = readBool(cap, "vision", false);
        capabilities["audio"]           = readBool(cap, "audio", false);
        capabilities["toolCall"]        = readBool(cap, "toolCall", false);
        capabilities["reasoning"]       = readBool(cap, "reasoning", false);
        capabilities["imageGeneration"] = readBool(cap, "imageGeneration", false);
        capabilities["pdf"]             = readBool(cap, "pdf", false);
        capabilities["fileParsing"]     = readBool(cap, "fileParsing", false);
        capabilities["nativeWebTools"]  = readBool(cap, "nativeWebTools", false);
        capabilities["readUrl"]         = readBool(cap, "readUrl", false);
        capabilities["sessionTitle"]    = readBool(cap, "sessionTitle", false);
        capabilities["metaMarker"]      = readBool(cap, "metaMarker", false);
        list.push_back(
            json{
                {"id", id},
                {"name", readString(model, "name", id)},
                {"provider", readString(model, "provider", "")},
                {"modelId", readString(model, "modelId", "")},
                {"endpoint", readString(model, "endpoint", "")},
                {"apiProtocol", readString(model, "apiProtocol", "chat_completions")},
                {"deepseekAdapter", readBool(model, "deepseekAdapter", false)},
                {"apiKeySet", !readString(model, "apiKey", "").empty()},
                {"isActive", id == activeId},
                {"hasWarning", m_modelWarnings.contains(QString::fromStdString(id))},
                {"capabilities", capabilities},
        }
        );
    }
    out["models"]        = list;
    out["activeModelId"] = activeId;
    return QString::fromStdString(out.dump());
}

QString ChatBot::getModelDetail(const QString& modelId) {
    json detail;
    if (modelId.isEmpty()) {
        detail = emptyModelTemplate();
    } else {
        const std::string id    = modelId.toStdString();
        bool              found = false;
        for (const auto& model : m_modelsData.value("models", json::array())) {
            if (readString(model, "id", "") != id) continue;
            detail = model;
            found  = true;
            break;
        }
        if (!found) {
            // 页面打开期间模型被删掉：返回 missing 让 QML 关闭页面并刷新列表，而不是永远空白
            detail            = emptyModelTemplate();
            detail["id"]      = id;
            detail["name"]    = id;
            detail["missing"] = true;
        }
    }

    const std::string id = readString(detail, "id", "");
    detail["isNew"]      = modelId.isEmpty();
    detail["isActive"] =
        !modelId.isEmpty() && !detail.value("missing", false) && id == readString(m_modelsData, "activeModelId", "");
    // 完整 apiKey 不交给 QML：编辑表单只需要知道“是否已配置”，保存时未提交 apiKey 就不会改动已存密钥
    detail["apiKeySet"] = !readString(detail, "apiKey", "").empty();
    detail.erase("apiKey");
    if (!modelId.isEmpty() && m_modelWarnings.contains(modelId))
        detail["normalizeWarning"] = m_modelWarnings.value(modelId).toStdString();
    return QString::fromStdString(detail.dump(2));
}

bool ChatBot::addModel(const QString& modelJson) {
    m_lastModelError.clear();

    const QByteArray payload = modelJson.toUtf8();
    if (payload.size() > kModelJsonMaxBytes) {
        m_lastModelError = QStringLiteral("模型配置过大（上限 32 KiB）");
        warn("添加模型失败：入参 {} 字节，超过上限 {}", payload.size(), kModelJsonMaxBytes);
        return false;
    }
    QJsonDocument doc = QJsonDocument::fromJson(payload);
    if (!doc.isObject()) {
        m_lastModelError = QStringLiteral("模型配置格式错误");
        warn("添加模型失败：JSON 不是 object");
        return false;
    }
    const json raw = json::parse(doc.toJson(QJsonDocument::Compact).toStdString(), nullptr, false);
    if (!raw.is_object()) {
        m_lastModelError = QStringLiteral("模型配置格式错误");
        warn("添加模型失败：JSON 解析失败");
        return false;
    }

    auto& models = m_modelsData["models"];
    if (!models.is_array()) models = json::array();

    const std::string requestedId = readString(raw, "id", "");
    json*             existing    = nullptr;
    if (!requestedId.empty()) {
        for (auto& model : models) {
            if (readString(model, "id", "") == requestedId) {
                existing = &model;
                break;
            }
        }
    }
    const bool updating = existing != nullptr;

    json merged = updating ? *existing : emptyModelTemplate();
    if (!updating) {
        const std::string baseId =
            requestedId.empty() ? slugifyModelId(readString(raw, "name", "")) : slugifyModelId(requestedId);
        const auto idTaken = [&models](const std::string& candidate) {
            for (const auto& model : models)
                if (readString(model, "id", "") == candidate) return true;
            return false;
        };
        std::string unique = baseId;
        int         suffix = 2;
        while (idTaken(unique)) unique = baseId + "-" + std::to_string(suffix++);
        merged["id"] = unique;
    }

    // 逐字段合并：只覆盖提交了的字段，未编辑字段保持原值（旧配置里的未知字段也原样保留）
    if (containsKey(raw, "name")) merged["name"] = readString(raw, "name", "");
    if (containsKey(raw, "provider")) merged["provider"] = readString(raw, "provider", "");
    if (containsKey(raw, "endpoint")) merged["endpoint"] = readString(raw, "endpoint", "");
    if (containsKey(raw, "modelId")) merged["modelId"] = readString(raw, "modelId", "");
    if (containsKey(raw, "apiProtocol")) merged["apiProtocol"] = readString(raw, "apiProtocol", "chat_completions");
    if (containsKey(raw, "temperature")) merged["temperature"] = readDouble(raw, "temperature", 0.7);
    if (containsKey(raw, "maxContextSize")) merged["maxContextSize"] = readInt(raw, "maxContextSize", 0);
    if (containsKey(raw, "reasoningEffort")) merged["reasoningEffort"] = readString(raw, "reasoningEffort", "");
    if (containsKey(raw, "nativeWebSearchEnabled"))
        merged["nativeWebSearchEnabled"] = readBool(raw, "nativeWebSearchEnabled", false);
    if (containsKey(raw, "nativeWebSearchProvider"))
        merged["nativeWebSearchProvider"] = readString(raw, "nativeWebSearchProvider", "auto");
    if (containsKey(raw, "proxyVisionModelId"))
        merged["proxyVisionModelId"] = readString(raw, "proxyVisionModelId", "");
    if (containsKey(raw, "proxyVisionPrompt")) merged["proxyVisionPrompt"] = readString(raw, "proxyVisionPrompt", "");
    if (containsKey(raw, "deepseekAdapter"))
        merged["deepseekAdapter"] = readBool(raw, "deepseekAdapter", false);
    if (containsKey(raw, "capabilities")) {
        json caps = raw["capabilities"];
        if (updating && caps.is_object()) {
            // Unsubmitted capabilities retain their prior values for older model editors.
            for (const char* key : {"pdf", "fileParsing", "nativeWebTools", "readUrl", "sessionTitle", "metaMarker"}) {
                if (!caps.contains(key)) caps[key] = readBool((*existing)["capabilities"], key, false);
            }
        }
        merged["capabilities"] = std::move(caps);
    }
    if (containsKey(raw, "apiKey")) {
        const std::string key = readString(raw, "apiKey", "");
        // 空字符串视为“不修改已存密钥”：旧资源库只能拿到脱敏数据；需要显式清空时传 clearApiKey=true
        if (!key.empty() || !updating) merged["apiKey"] = key;
    }
    if (readBool(raw, "clearApiKey", false)) merged["apiKey"] = "";

    if (containsKey(raw, "extraParams")) {
        json        extraParams;
        std::string extraParamsError;
        if (!parseExtraParams(raw["extraParams"], extraParams, extraParamsError)) {
            m_lastModelError = QString::fromStdString(extraParamsError);
            warn("添加模型失败：{}", extraParamsError);
            return false;
        }
        merged["extraParams"] = extraParams;
    }

    std::string       warning;
    json              normalized = normalizeModel(merged, readString(merged, "id", "model"), warning);
    const std::string modelId    = readString(normalized, "id", "");
    if (readString(normalized, "name", "").empty()) {
        m_lastModelError = QStringLiteral("模型名称不能为空");
        return false;
    }
    if (readString(normalized, "endpoint", "").empty()) {
        m_lastModelError = QStringLiteral("接口地址不能为空");
        return false;
    }
    if (readString(normalized, "modelId", "").empty()) {
        m_lastModelError = QStringLiteral("模型 ID 不能为空");
        return false;
    }
    if (warning.empty()) m_modelWarnings.remove(QString::fromStdString(modelId));
    else m_modelWarnings.insert(QString::fromStdString(modelId), QString::fromStdString(warning));

    if (updating) *existing = normalized;
    else models.push_back(normalized);

    // 若更新的是当前活动模型，立即重新应用配置
    if (updating && readString(m_modelsData, "activeModelId", "") == modelId) {
        applyModelConfig(normalized);
        emit apiEndpointChanged();
        emit apiKeyChanged();
        emit modelChanged();
        emit apiProtocolChanged();
        emit temperatureChanged();
    }

    saveModels();
    emit modelsChanged();
    info("模型已{}: {}", updating ? "更新" : "添加", modelId);
    return true;
}

bool ChatBot::removeModel(const QString& modelId) {
    m_lastModelError.clear();
    const std::string id = modelId.toStdString();

    auto& models = m_modelsData["models"];
    if (!models.is_array()) {
        m_lastModelError = QStringLiteral("模型列表不可用");
        return false;
    }
    for (auto it = models.begin(); it != models.end(); ++it) {
        if (!it->is_object() || readString(*it, "id", "") != id) continue;

        models.erase(it);
        m_modelWarnings.remove(modelId);
        if (readString(m_modelsData, "activeModelId", "") == id) {
            const std::string nextId      = models.empty() ? "" : readString(models[0], "id", "");
            m_modelsData["activeModelId"] = nextId;
            if (!models.empty()) {
                applyModelConfig(models[0]);
                emit apiEndpointChanged();
                emit apiKeyChanged();
                emit modelChanged();
                emit apiProtocolChanged();
                emit temperatureChanged();
            }
        }
        // 清理其他模型对已删除模型的视觉代理引用
        for (auto& model : models)
            if (model.is_object() && readString(model, "proxyVisionModelId", "") == id)
                model["proxyVisionModelId"] = "";
        // 若当前活动模型的代理引用恰好是被删除的模型，通知 QML
        if (m_proxyVisionModelId == modelId) {
            m_proxyVisionModelId.clear();
            emit proxyVisionSettingsChanged();
        }
        saveModels();
        emit modelsChanged();
        info("模型已删除: {}", id);
        return true;
    }
    m_lastModelError = QStringLiteral("未找到要删除的模型");
    warn("删除模型失败：未找到 id={}", id);
    return false;
}

bool ChatBot::setActiveModel(const QString& modelId) {
    m_lastModelError.clear();
    const std::string id = modelId.toStdString();
    for (const auto& model : m_modelsData["models"]) {
        if (!model.is_object() || readString(model, "id", "") != id) continue;

        m_modelsData["activeModelId"] = id;
        applyModelConfig(model);
        saveModels();
        emit modelsChanged();
        emit apiEndpointChanged();
        emit apiKeyChanged();
        emit modelChanged();
        emit apiProtocolChanged();
        emit temperatureChanged();
        info("活动模型已切换为: {}", id);
        return true;
    }
    m_lastModelError = QStringLiteral("未找到要切换的模型");
    warn("切换模型失败：未找到 id={}", id);
    return false;
}

QString ChatBot::getActiveModel() {
    const std::string activeId = readString(m_modelsData, "activeModelId", "");
    for (const auto& model : m_modelsData.value("models", json::array())) {
        if (readString(model, "id", "") != activeId) continue;
        json result = model;
        result.erase("apiKey"); // 旧资源库只需要 id / 能力标志，不返回完整密钥
        result["apiKeySet"] = !readString(model, "apiKey", "").empty();
        result["isActive"]  = true;
        return QString::fromStdString(result.dump(2));
    }
    return "{}";
}

QString ChatBot::getActiveModelId() { return QString::fromStdString(readString(m_modelsData, "activeModelId", "")); }

QString ChatBot::getLastModelError() { return m_lastModelError; }

int ChatBot::extraParamsMaxBytes() { return kModelExtraParamsMaxBytes; }

bool ChatBot::loadModelsFile() {
    initModels();
    emit modelsChanged();
    return true;
}

// -----------------------------------------------------------------------
// 多提示词管理
// -----------------------------------------------------------------------

void ChatBot::initPrompts() {
    json aiCfg = mod::Config::getInstance().read("ai");

    if (aiCfg.contains("prompts") && aiCfg["prompts"].is_array() && !aiCfg["prompts"].empty()) {
        m_promptsData["prompts"]        = aiCfg["prompts"];
        m_promptsData["activePromptId"] = aiCfg.value("activePromptId", "");
    } else {
        info("创建默认提示词配置");
        json defaultPrompt;
        defaultPrompt["id"]             = "default";
        defaultPrompt["name"]           = "通用助手";
        defaultPrompt["content"]        = m_defaultPrompt.toStdString();
        m_promptsData["prompts"]        = json::array({defaultPrompt});
        m_promptsData["activePromptId"] = "default";
        savePrompts();
    }

    if (m_promptsData.contains("activePromptId")) {
        std::string activeId = m_promptsData["activePromptId"];
        for (const auto& prompt : m_promptsData["prompts"]) {
            if (prompt.contains("id") && prompt["id"] == activeId) {
                QString old     = m_defaultPrompt;
                m_defaultPrompt = QString::fromStdString(prompt.value("content", ""));
                if (old != m_defaultPrompt) emit defaultPromptChanged();
                break;
            }
        }
    }
}

void ChatBot::savePrompts() {
    json aiCfg = mod::Config::getInstance().read("ai");
    if (aiCfg.is_null()) aiCfg = json::object();
    aiCfg["prompts"]        = m_promptsData["prompts"];
    aiCfg["activePromptId"] = m_promptsData.value("activePromptId", "");
    mod::Config::getInstance().write("ai", aiCfg);
}

QString ChatBot::getPrompts() { return QString::fromStdString(m_promptsData.dump(2)); }

bool ChatBot::addPrompt(const QString& promptJson) {
    QJsonDocument doc = QJsonDocument::fromJson(promptJson.toUtf8());
    if (!doc.isObject()) return false;

    QJsonObject input   = doc.object();
    std::string id      = input["id"].toString().toStdString();
    std::string name    = input["name"].toString().toStdString();
    std::string content = input["content"].toString().toStdString();

    if (id.empty() || name.empty()) {
        warn("添加提示词失败：缺少必填字段 (id, name)");
        return false;
    }

    json newPrompt;
    newPrompt["id"]      = id;
    newPrompt["name"]    = name;
    newPrompt["content"] = content;

    bool updated = false;
    for (auto& p : m_promptsData["prompts"]) {
        if (p["id"] == id) {
            p       = newPrompt;
            updated = true;
            break;
        }
    }
    if (!updated) m_promptsData["prompts"].push_back(newPrompt);

    savePrompts();
    emit promptsChanged();
    info("提示词已{}: {}", updated ? "更新" : "添加", id);
    return true;
}

bool ChatBot::removePrompt(const QString& promptId) {
    std::string id      = promptId.toStdString();
    auto&       prompts = m_promptsData["prompts"];
    for (auto it = prompts.begin(); it != prompts.end(); ++it) {
        if ((*it)["id"] == id) {
            prompts.erase(it);
            if (m_promptsData["activePromptId"] == id && !prompts.empty()) {
                m_promptsData["activePromptId"] = prompts[0]["id"];
                QString old                     = m_defaultPrompt;
                m_defaultPrompt                 = QString::fromStdString(prompts[0].value("content", ""));
                if (old != m_defaultPrompt) emit defaultPromptChanged();
            }
            savePrompts();
            emit promptsChanged();
            info("提示词已删除: {}", id);
            return true;
        }
    }
    warn("删除提示词失败：未找到 id={}", id);
    return false;
}

bool ChatBot::setActivePrompt(const QString& promptId) {
    std::string id = promptId.toStdString();
    for (const auto& p : m_promptsData["prompts"]) {
        if (p["id"] == id) {
            m_promptsData["activePromptId"] = id;
            QString old                     = m_defaultPrompt;
            m_defaultPrompt                 = QString::fromStdString(p.value("content", ""));
            if (old != m_defaultPrompt) emit defaultPromptChanged();
            savePrompts();
            emit promptsChanged();
            info("活动提示词已切换为: {}", id);
            return true;
        }
    }
    warn("切换提示词失败：未找到 id={}", id);
    return false;
}

QString ChatBot::getActivePrompt() {
    std::string activeId = m_promptsData.value("activePromptId", "");
    for (const auto& p : m_promptsData["prompts"]) {
        if (p["id"] == activeId) {
            json result        = p;
            result["isActive"] = true;
            return QString::fromStdString(result.dump(2));
        }
    }
    return "{}";
}

// -----------------------------------------------------------------------
// 多会话管理
// -----------------------------------------------------------------------

json ChatBot::autoTitleConfig() const {
    const auto ai = mod::Config::getInstance().read("ai");
    if (!ai.is_object() || !ai.contains("auto_title") || !ai["auto_title"].is_object()) return json::object();
    return ai["auto_title"];
}

bool ChatBot::getAutoTitleEnabled() const {
    const auto cfg = autoTitleConfig();
    return cfg.contains("enabled") && cfg["enabled"].is_boolean() && cfg["enabled"].get<bool>();
}

QString ChatBot::getAutoTitleModelId() const {
    const auto cfg = autoTitleConfig();
    return cfg.contains("modelId") && cfg["modelId"].is_string()
             ? QString::fromStdString(cfg["modelId"].get<std::string>())
             : QString();
}

int ChatBot::getAutoTitleFrequency() const {
    const auto cfg = autoTitleConfig();
    return cfg.contains("frequency") && cfg["frequency"].is_number_integer() && cfg["frequency"] == 3 ? 3 : 0;
}

void ChatBot::setAutoTitleConfig(const char* key, const json& value) {
    auto ai = mod::Config::getInstance().read("ai");
    if (!ai.is_object()) return;
    auto cfg         = autoTitleConfig();
    cfg[key]         = value;
    ai["auto_title"] = cfg;
    if (mod::Config::getInstance().write("ai", ai, true)) {
        cancelTitleRequest();
        emit autoTitleSettingsChanged();
    }
}

void ChatBot::setAutoTitleEnabled(bool enabled) { setAutoTitleConfig("enabled", enabled); }
void ChatBot::setAutoTitleModelId(const QString& id) {
    // 原生标题生效期间“标题模型”被冻结为 DeepSeek 原生：这里直接忽略写入，
    // 保证解冻后 ai.auto_title.modelId 仍是用户原来的选择（不是被冻结期覆盖的值）。
    if (getDeepseekSessionTitleActive()) {
        info("忽略标题模型修改：当前由 DeepSeek 原生标题接管（保留原选择）");
        return;
    }
    setAutoTitleConfig("modelId", id.toStdString());
}
void ChatBot::setAutoTitleFrequency(int frequency) { setAutoTitleConfig("frequency", frequency == 3 ? 3 : 0); }

void ChatBot::cancelTitleRequest() {
    auto* reply  = m_titleReply;
    m_titleReply = nullptr;
    if (!reply) return;
    m_activeReplies.removeAll(reply);
    disconnect(reply, nullptr, this, nullptr);
    if (!reply->isFinished()) reply->abort();
    reply->deleteLater();
}

void ChatBot::completedRound() {
    if (m_cancelled || m_responseSessionId != m_currentSessionId || !m_sessions.contains(m_currentSessionId)) return;
    auto& session = m_sessions[m_currentSessionId];
    if (session.messages.isEmpty()) return;
    const auto& answer = session.messages.last();
    // “完成一轮”的严格口径：用户发了一条消息，且这一轮以最终 assistant 回答结束。
    // 工具续轮（assistant 只带 tool_calls）不算；同一轮里完成回调可能来多次，靠下面按
    // user messageId 的 completedUserIds 去重——模型多调几次工具、多说几句话都不会多计一轮。
    if (answer.role != "assistant" || answer.messageId != m_responseMessageId
        || (!answer.toolCallsJson.isEmpty() && answer.toolCallsJson != "[]")
        || (answer.content.isEmpty() && answer.parts.isEmpty()))
        return;
    // 工具结果还没提交（批处理未 flush）说明这一轮没结束，不能计轮。
    if (!m_toolCallBatch.isEmpty()) return;
    for (const auto& value : m_responseToolStates) {
        const auto state = value.toMap();
        // 服务端工具由模型侧执行，最终回答到达时状态可能仍是 running，不参与判定。
        if (!state.value("server").toBool() && !toolTerminal(state.value("state").toString())) return;
    }
    QString userId;
    for (auto it = session.messages.crbegin(); it != session.messages.crend(); ++it) {
        if (it->role == "user") {
            userId = it->messageId;
            break;
        }
    }
    if (userId.isEmpty()) {
        debug("Round not counted: session={} 找不到用户消息", m_currentSessionId.toStdString());
        return;
    }
    if (session.completedUserIds.contains(userId)) {
        debug(
            "Round not counted: session={} 该用户消息已计过轮次 (user={})",
            m_currentSessionId.toStdString(),
            userId.toStdString()
        );
        return;
    }
    session.completedUserIds.insert(userId);
    session.lastCompletedUserId = userId;
    ++session.completedRounds;

    // 原生标题兜底：官方指南建议“响应不带标题时自行兜底，例如取用户消息的前若干字符”。
    // 只在确实请求过原生标题、且服务端没给标题的会话上做一次（有标题 / 手动改名都不覆盖）。
    const auto sessionId = m_currentSessionId;
    if (getDeepseekSessionTitleActive() && m_nativeTitleRequested.contains(sessionId)
        && (isPlaceholderSessionTitle(session.title) || session.previewTitle) && !session.manualTitle) {
        // 只用用户正文：附件上下文（parts 里的 text 段）是“用户引用了以下文件…”这类机器文本，
        // 拿来当标题没有意义。
        for (const auto& message : session.messages) {
            if (message.role != "user") continue;
            const QString text = message.content.simplified();
            if (text.isEmpty()) continue;
            session.title        = text.left(16);
            // 兜底标题也是预览性质（官方指南："响应不一定带标题，请自行兜底"）。
            session.previewTitle = true;
            session.updatedAt    = QDateTime::currentDateTime().toString(Qt::ISODate);
            emit sessionsChanged();
            break;
        }
    }

    saveSessions();
    const auto id  = m_currentSessionId;
    const int  seq = m_requestSeq;
    info(
        "Round completed: session={}, round={}, frequency={}, user={}",
        id.toStdString(),
        session.completedRounds,
        getAutoTitleFrequency(),
        userId.toStdString()
    );
    QTimer::singleShot(0, this, [this, id, seq] { requestAutoTitle(id, seq); });
}

void ChatBot::requestAutoTitle(const QString& sessionId, int requestSeq) {
    if (requestSeq != m_requestSeq || sessionId != m_currentSessionId || !m_sessions.contains(sessionId)
        || !getAutoTitleEnabled() || m_cancelled)
        return;
    // 标题模型“冻结为 DeepSeek 原生标题”：没有独立标题接口，原生标题由对话请求里的
    // title 开关顺带生成（见 makeApiRequest / applyNativeSessionTitle），所以这里不再单独发请求。
    if (getDeepseekSessionTitleActive()) {
        info("Auto-title skipped: DeepSeek native title handles this session (session={})", sessionId.toStdString());
        return;
    }
    auto&     session   = m_sessions[sessionId];
    const int round     = session.completedRounds;
    const int frequency = getAutoTitleFrequency();
    const int attempt   = session.titleAttemptRound;
    // 刷新条件只看“用户与 AI 完成了几轮互动”：frequency == 0 表示只在首轮生成，
    // 否则第 frequency、2*frequency… 轮刷新；且同一轮只尝试一次（attempt 兜住失败重试）。
    const bool due = frequency == 0 ? round == 1 : (round > 0 && round % frequency == 0);
    if (session.manualTitle || round <= attempt || !due) {
        debug(
            "Auto-title skipped: session={}, round={}, frequency={}, attempt={}, manualTitle={}",
            sessionId.toStdString(),
            round,
            frequency,
            attempt,
            session.manualTitle
        );
        return;
    }
    info(
        "Auto-title due: session={}, round={}, frequency={}, attempt={}",
        sessionId.toStdString(),
        round,
        frequency,
        attempt
    );
    const auto modelId = getAutoTitleModelId().toStdString();
    json       model;
    for (const auto& candidate : m_modelsData["models"])
        if (candidate.value("id", "") == modelId) {
            model = candidate;
            break;
        }
    if (!model.is_object()) {
        warn("Auto-title skipped: selected model is missing (session={}, round={})", sessionId.toStdString(), round);
        return;
    }
    const QString endpoint = QString::fromStdString(model.value("endpoint", ""));
    const QString key      = QString::fromStdString(model.value("apiKey", ""));
    if (endpoint.isEmpty() || key.isEmpty()) {
        warn("Auto-title skipped: model endpoint/key is not configured (session={}, round={})",
             sessionId.toStdString(), round);
        return;
    }

    // 标题只需要“用户问什么 + 助手答什么”：整段历史（尤其工具结果）既费 token，又容易
    // 把话题带偏。这里只取首条用户输入、最近一条用户输入、本轮最终回答，各自截断，
    // 总长控制在 ~1200 字符以内（纯文本、不含附件内容）。
    const auto extractText = [](const MessageData& message) {
        QString text = message.content;
        for (const auto& part : message.parts)
            if (part.type == "text") text += QLatin1Char('\n') + part.text;
        // data:/base64 是机器载荷（历史里的内联图可能仍在），不能进标题 prompt。
        if (text.contains("data:", Qt::CaseInsensitive) || text.contains("base64", Qt::CaseInsensitive))
            return QString();
        return text.simplified();
    };
    QString firstUserText;
    QString lastUserText;
    QString finalAnswerText;
    for (const auto& message : session.messages) {
        if (message.role != "user") continue;
        const QString text = extractText(message);
        if (text.isEmpty()) continue;
        if (firstUserText.isEmpty()) firstUserText = text.left(240);
        lastUserText = text.left(400);
    }
    for (auto it = session.messages.crbegin(); it != session.messages.crend(); ++it) {
        if (it->role != "assistant") continue;
        if (!it->toolCallsJson.isEmpty() && it->toolCallsJson != "[]") continue;
        finalAnswerText = extractText(*it).left(400);
        if (!finalAnswerText.isEmpty()) break;
    }
    if (firstUserText.isEmpty() && lastUserText.isEmpty() && finalAnswerText.isEmpty()) return;

    QString prompt = QStringLiteral(
        "请综合用户的问题和助手的回答，概括这段对话的主题，生成一个不超过16个汉字的标题。"
        "只输出标题，不要解释、引号、标点列表或工具调用。\n\n"
    );
    if (!firstUserText.isEmpty()) prompt += QStringLiteral("用户：") + firstUserText + QLatin1Char('\n');
    if (!lastUserText.isEmpty() && lastUserText != firstUserText)
        prompt += QStringLiteral("用户（最近）：") + lastUserText + QLatin1Char('\n');
    if (!finalAnswerText.isEmpty()) prompt += QStringLiteral("助手（最近回复）：") + finalAnswerText;
    const bool  responses = model.value("apiProtocol", "chat_completions") == "responses";
    const bool  anthropic = !responses && endpoint.contains("/messages");
    QJsonObject body;
    // Preserve provider-specific model parameters, then enforce a bounded text-only request.
    if (model.contains("extraParams")) {
        const auto       extra = model["extraParams"];
        const QByteArray bytes = QByteArray::fromStdString(extra.is_string() ? extra.get<std::string>() : extra.dump());
        body                   = QJsonDocument::fromJson(bytes).object();
    }
    for (const auto& field :
         {"tools",
          "tool_choice",
          "parallel_tool_calls",
          "stream_options",
          "messages",
          "input",
          "instructions",
          "response_format",
          "text",
          "modalities",
          "audio",
          "max_tokens",
          "max_completion_tokens",
          "max_output_tokens",
          "previous_response_id",
          "conversation",
          "prompt",
          "store"})
        body.remove(field);
    body["model"]  = QString::fromStdString(model.value("modelId", ""));
    body["stream"] = false;
    // 标题最多 16 个汉字：非推理模型 64 个输出 token 足够（原来是 256，纯浪费）；推理模型
    // 的思维链也算输出 token，保留 128 的余量，否则可能只吐思考、不吐标题。字段名仍按各家
    // 规范（o1/o3/o4/gpt-5 走 max_completion_tokens，其它走 max_tokens）。
    const QString titleModelName = QString::fromStdString(model.value("modelId", ""));
    const bool    reasoningTitleModel =
        titleModelName.startsWith("o1") || titleModelName.startsWith("o3") || titleModelName.startsWith("o4")
        || titleModelName.startsWith("gpt-5") || titleModelName.contains("reasoner", Qt::CaseInsensitive)
        || titleModelName.contains("thinking", Qt::CaseInsensitive);
    const int titleTokenLimit = reasoningTitleModel ? 128 : 64;
    if (responses) {
        body["input"]             = prompt;
        body["store"]             = false;
        body["max_output_tokens"] = titleTokenLimit;
    } else {
        body["messages"] = QJsonArray{
            QJsonObject{{"role", "user"}, {"content", prompt}}
        };
        const auto name = body["model"].toString();
        const bool completionLimit =
            !anthropic
            && (name.startsWith("o1") || name.startsWith("o3") || name.startsWith("o4") || name.startsWith("gpt-5"));
        body[completionLimit ? "max_completion_tokens" : "max_tokens"] = titleTokenLimit;
    }
    QNetworkRequest request{QUrl(endpoint)};
    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    if (anthropic) {
        request.setRawHeader("x-api-key", key.toUtf8());
        request.setRawHeader("anthropic-version", "2023-06-01");
    } else request.setRawHeader("Authorization", ("Bearer " + key).toUtf8());
    cancelTitleRequest();
    session.titleAttemptRound = round; // Failures are bounded to one attempt per scheduled round.
    saveSessions();
    const auto configSnapshot       = autoTitleConfig();
    const auto conversationSnapshot = session.messages;
    auto*      reply = m_networkManager->post(request, QJsonDocument(body).toJson(QJsonDocument::Compact));
    m_titleReply     = reply;
    m_activeReplies.append(reply); // Track every reply; title work emits no foreground stream signals.
    info(
        "Auto-title request started: session={}, round={}, frequency={}, attempt={}, protocol={}, promptChars={}",
        sessionId.toStdString(),
        round,
        frequency,
        attempt,
        responses ? "responses" : (anthropic ? "anthropic" : "chat-completions"),
        prompt.size()
    );
    auto payload = std::make_shared<QByteArray>();
    connect(reply, &QNetworkReply::readyRead, this, [reply, payload] {
        if (payload->size() + reply->bytesAvailable() > 64 * 1024) {
            reply->abort();
            return;
        }
        *payload += reply->readAll();
    });
    QTimer::singleShot(20000, reply, [reply] {
        if (!reply->isFinished()) reply->abort();
    });
    connect(
        reply,
        &QNetworkReply::finished,
        this,
        [this,
         reply,
         payload,
         sessionId,
         requestSeq,
         round,
         configSnapshot,
         conversationSnapshot,
         model,
         modelId,
         responses,
         anthropic] {
            if (m_titleReply != reply) {
                reply->deleteLater();
                return;
            }
            m_titleReply = nullptr;
            m_activeReplies.removeAll(reply);
            const bool ok =
                reply->error() == QNetworkReply::NoError && payload->size() + reply->bytesAvailable() <= 64 * 1024;
            if (ok) *payload += reply->readAll();
            reply->deleteLater();
            if (!ok || requestSeq != m_requestSeq || sessionId != m_currentSessionId || !m_sessions.contains(sessionId)
                || configSnapshot != autoTitleConfig()) {
                warn("Auto-title reply rejected: session={}, round={}, networkOk={}, requestCurrent={}, sessionCurrent={}, configCurrent={}",
                     sessionId.toStdString(), round, ok, requestSeq == m_requestSeq,
                     sessionId == m_currentSessionId && m_sessions.contains(sessionId),
                     configSnapshot == autoTitleConfig());
                return;
            }
            bool sameModel = false;
            for (const auto& candidate : m_modelsData["models"])
                if (candidate.value("id", "") == modelId && candidate == model) sameModel = true;
            auto& target = m_sessions[sessionId];
            if (!sameModel || target.manualTitle || target.completedRounds != round
                || !sameConversation(target.messages, conversationSnapshot))
                return;
            const auto object = QJsonDocument::fromJson(*payload).object();
            QString    title;
            if (responses) {
                if (object["status"].toString() != "completed") return;
                title = responseOutputText(object["output"].toArray());
            } else if (anthropic) {
                if (object["stop_reason"].toString() != "end_turn") return;
                for (const auto& block : object["content"].toArray())
                    if (block.toObject()["type"].toString() == "text") title += block.toObject()["text"].toString();
            } else {
                const auto choices = object["choices"].toArray();
                if (choices.isEmpty()) return;
                const auto choice = choices.first().toObject();
                if (choice["finish_reason"].toString() != "stop") return;
                title = choice["message"].toObject()["content"].toString();
            }
            title = splitEmbeddedContent(title).answer.simplified();
            if (title.isEmpty() || title.size() > 80 || title.contains("data:", Qt::CaseInsensitive)) return;
            const QString candidate = title.left(32);
            // 标题没变就不要写盘、也不要发 sessionsChanged（列表重排/闪烁都来自多余的通知）。
            if (candidate == target.title) {
                debug(
                    "Auto-title unchanged: session={}, round={}, title={}",
                    sessionId.toStdString(),
                    round,
                    candidate.toStdString()
                );
                return;
            }
            target.title     = candidate;
            target.updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
            saveSessions();
            emit sessionsChanged();
        }
    );
}

QString ChatBot::getCurrentSessionId() { return m_currentSessionId; }

QString ChatBot::getSessions() {
    json result;
    result["activeSessionId"] = m_currentSessionId.toStdString();
    json sessionsArr          = json::array();

    for (auto it = m_sessions.constBegin(); it != m_sessions.constEnd(); ++it) {
        const SessionData& session = it.value();
        if (session.messages.isEmpty()) continue;
        json sessionObj;
        sessionObj["id"]                 = session.id.toStdString();
        sessionObj["title"]              = session.title.toStdString();
        sessionObj["createdAt"]          = session.createdAt.toStdString();
        sessionObj["lastConversationAt"] = session.lastConversationAt.toStdString();
        sessionObj["updatedAt"]          = session.updatedAt.toStdString();
        sessionObj["messageCount"]       = conversationMessageCount(session.messages);
        sessionsArr.push_back(sessionObj);
    }
    result["sessions"] = sessionsArr;
    return QString::fromStdString(result.dump(2));
}

bool ChatBot::switchSession(const QString& sessionId) {
    if (!m_sessions.contains(sessionId)) {
        warn("切换会话失败：未找到 id={}", sessionId.toStdString());
        return false;
    }
    if (m_currentSessionId == sessionId) return true;

    // 先收尾旧会话进行中的请求与工具调用
    cancelTitleRequest();
    if (hasForegroundReplies() || !m_toolCallBatch.isEmpty() || !m_pendingShellExecs.isEmpty()
        || !m_activeShellExecs.isEmpty() || !m_queuedShellExecs.isEmpty()) {
        cancelRequest();
    }

    cancelTitleRequest();
    // 不在这里丢弃"空"的旧会话：空会话不写索引，一旦它离开 m_sessions，紧随其后的
    // saveSessions() 就会把它的磁盘文件当成孤儿删掉——表现就是点一下历史记录、上一段对话
    // 消失。空会话只能在用户显式删除时清理。
    m_currentSessionId = sessionId;
    saveSessions();
    emit messagesChanged();
    emit sessionSwitched(sessionId);
    // 用量统计跟着会话走：切换到该会话自己的累计值（没有记录就是 0）。
    emit usageStatsChanged();
    // #21-3：切会话后后台预热该会话历史图片缓存。
    warmAttachmentCache(m_sessions[sessionId]);
    info("已切换到会话: {}", sessionId.toStdString());
    return true;
}

QString ChatBot::createSession(const QString& title) {
    if (m_sessions.contains(m_currentSessionId) && currentMessages().isEmpty()) {
        cancelRequest();
        // 复用同一个空会话开新对话：用量统计同样归零（“新会话”语义）。
        m_sessionUsage.remove(m_currentSessionId);
        emit usageStatsChanged();
        return m_currentSessionId;
    }
    cancelTitleRequest();
    SessionData session;
    session.id        = QUuid::createUuid().toString(QUuid::WithoutBraces);
    session.title     = title.isEmpty() ? "新对话" : title;
    session.createdAt = QDateTime::currentDateTime().toString(Qt::ISODate);
    session.updatedAt = session.createdAt;

    if (hasForegroundReplies() || !m_toolCallBatch.isEmpty() || !m_pendingShellExecs.isEmpty()
        || !m_activeShellExecs.isEmpty() || !m_queuedShellExecs.isEmpty()) {
        cancelRequest();
    }

    m_sessions.insert(session.id, session);
    m_currentSessionId = session.id;
    // 新会话从零开始统计用量。
    m_sessionUsage.remove(session.id);
    saveSessions();
    emit messagesChanged();
    emit sessionsChanged();
    emit sessionSwitched(session.id);
    emit usageStatsChanged();
    info("已创建新会话: {} ({})", session.title.toStdString(), session.id.toStdString());
    return session.id;
}

bool ChatBot::deleteSession(const QString& sessionId) {
    if (sessionId == m_currentSessionId) cancelTitleRequest();
    // 删除当前会话前先收尾进行中的请求
    if (sessionId == m_currentSessionId
        && (hasForegroundReplies() || !m_toolCallBatch.isEmpty() || !m_pendingShellExecs.isEmpty()
            || !m_activeShellExecs.isEmpty() || !m_queuedShellExecs.isEmpty())) {
        cancelRequest();
    }

    if (!m_sessions.contains(sessionId)) {
        warn("删除会话失败：未找到 id={}", sessionId.toStdString());
        return false;
    }
    m_observedMessages.remove(sessionId);
    m_sessions.remove(sessionId);
    m_sessionUsage.remove(sessionId);
    AttachmentManager::removeSession(QFileInfo(sessionsFilePath()).absolutePath(), sessionId);
    if (m_currentSessionId == sessionId) {
        cancelTitleRequest();
        m_currentSessionId.clear();
        ensureCurrentSession();
        emit messagesChanged();
        emit sessionSwitched(m_currentSessionId);
    }
    emit usageStatsChanged();
    saveSessions();
    emit sessionsChanged();
    info("已删除会话: {}", sessionId.toStdString());
    return true;
}

bool ChatBot::setSessionPreviewTitle(const QString& sessionId, const QString& newTitle) {
    if (!m_sessions.contains(sessionId) || newTitle.trimmed().isEmpty()) return false;
    auto& session = m_sessions[sessionId];
    // 只覆盖"还没标题"的会话：手动改名（manualTitle）和已经兜过预览串的都不再改。
    if (session.manualTitle || !isPlaceholderSessionTitle(session.title)) return false;
    session.title        = newTitle.trimmed();
    // 标记成预览：DeepSeek 原生标题回来时必须能覆盖它。以前没有这个标记，
    // 于是响应里的标题被 applyNativeSessionTitle() 的"已有标题就不覆盖"判成已存在 ——
    // 真机上就是"开与不开没区别"（列表里永远是发送时那句用户原话）。
    session.previewTitle = true;
    session.updatedAt    = QDateTime::currentDateTime().toString(Qt::ISODate);
    saveSessions();
    emit sessionsChanged();
    return true;
}

bool ChatBot::renameSession(const QString& sessionId, const QString& newTitle) {
    if (!m_sessions.contains(sessionId)) {
        warn("重命名会话失败：未找到 id={}", sessionId.toStdString());
        return false;
    }
    if (newTitle.trimmed().isEmpty()) return false;
    if (sessionId == m_currentSessionId) cancelTitleRequest();
    m_sessions[sessionId].manualTitle = true;
    m_sessions[sessionId].title       = newTitle.trimmed();
    m_sessions[sessionId].updatedAt   = QDateTime::currentDateTime().toString(Qt::ISODate);
    saveSessions();
    emit sessionsChanged();
    info("会话已重命名: {} -> {}", sessionId.toStdString(), newTitle.toStdString());
    return true;
}

QVariantList ChatBot::getSessionMessages(const QString& sessionId) {
    QVariantList messageList;
    if (!m_sessions.contains(sessionId)) return messageList;
    for (const auto& msg : m_sessions[sessionId].messages) {
        QVariantMap m;
        m["role"]    = msg.role;
        m["content"] = msg.content;
        messageList.append(m);
    }
    return messageList;
}

// -----------------------------------------------------------------------
// 网络搜索（厂商 / Tavily / DeepSeek）
// -----------------------------------------------------------------------

void ChatBot::initSearch() {
    json aiCfg = mod::Config::getInstance().read("ai");
    if (aiCfg.is_null() || !aiCfg.is_object()) return;

    json s = json::object();
    if (aiCfg.contains("search") && aiCfg["search"].is_object()) s = aiCfg["search"];

    const auto strOf = [](const json& o, const char* key, const std::string& def) {
        return (o.contains(key) && o[key].is_string()) ? o[key].get<std::string>() : def;
    };
    const auto intOf = [](const json& o, const char* key, int def) {
        return (o.contains(key) && o[key].is_number_integer()) ? o[key].get<int>() : def;
    };
    const auto boolOf = [](const json& o, const char* key, bool def) {
        return (o.contains(key) && o[key].is_boolean()) ? o[key].get<bool>() : def;
    };

    QString provider = QString::fromStdString(strOf(s, "provider", "off"));
    if (provider != "off" && provider != "tavily" && provider != "deepseek") provider = "off";

    m_nativeSearchEnabled   = boolOf(s, "native_enabled", true);
    m_searchProvider        = provider;
    m_searchEnabled         = boolOf(s, "enabled", false);
    m_searchCount           = qBound(1, intOf(s, "count", 5), 50);
    m_searchNeedContent     = boolOf(s, "need_content", false);
    m_searchMaxChars        = qBound(500, intOf(s, "max_chars", 6000), 20000);
    m_searchTavilyKey       = QString::fromStdString(strOf(s, "tavily_api_key", ""));
    m_searchTavilyDepth     = QString::fromStdString(strOf(s, "tavily_search_depth", "advanced"));
    m_searchDeepseekKey     = QString::fromStdString(strOf(s, "deepseek_api_key", ""));
    m_searchDeepseekBaseUrl = QString::fromStdString(strOf(s, "deepseek_base_url", "https://api.deepseek.com"));
    if (m_searchDeepseekBaseUrl.trimmed().isEmpty()) m_searchDeepseekBaseUrl = "https://api.deepseek.com";

    // 迁移旧的 ai.tavily：只在新的配置还没有任何内容时执行一次
    const json old = (aiCfg.contains("tavily") && aiCfg["tavily"].is_object()) ? aiCfg["tavily"] : json::object();
    if (m_searchTavilyKey.isEmpty() && m_searchProvider == "off") {
        const QString oldKey = QString::fromStdString(strOf(old, "api_key", ""));
        if (!oldKey.isEmpty()) {
            m_searchTavilyKey   = oldKey;
            m_searchTavilyDepth = QString::fromStdString(strOf(old, "search_depth", "advanced"));
            m_searchCount       = qBound(1, intOf(old, "max_results", 5), 50);
            m_searchEnabled     = boolOf(old, "enabled", false);
            m_searchProvider    = m_searchEnabled ? "tavily" : "off";
            saveSearchConfig();
            info("已迁移旧的 Tavily 配置到 ai.search");
        }
    }

    emit searchConfigChanged();
    emit tavilyConfigChanged();
    info(
        "网络搜索配置已加载, provider={}, enabled={}, configured={}",
        m_searchProvider.toStdString(),
        m_searchEnabled,
        searchConfigured()
    );
}

void ChatBot::saveSearchConfig() {
    json aiCfg = mod::Config::getInstance().read("ai");
    if (aiCfg.is_null() || !aiCfg.is_object()) aiCfg = json::object();
    if (!aiCfg.contains("search") || !aiCfg["search"].is_object()) aiCfg["search"] = json::object();

    json& s                  = aiCfg["search"];
    s["native_enabled"]      = m_nativeSearchEnabled;
    s["provider"]            = m_searchProvider.toStdString();
    s["enabled"]             = m_searchEnabled;
    s["count"]               = m_searchCount;
    s["need_content"]        = m_searchNeedContent;
    s["max_chars"]           = m_searchMaxChars;
    s["tavily_api_key"]      = m_searchTavilyKey.toStdString();
    s["tavily_search_depth"] = m_searchTavilyDepth.toStdString();
    s["deepseek_api_key"]    = m_searchDeepseekKey.toStdString();
    s["deepseek_base_url"]   = m_searchDeepseekBaseUrl.toStdString();

    // 旧字段同步一份，回退旧版本时仍可用
    if (!aiCfg.contains("tavily") || !aiCfg["tavily"].is_object()) aiCfg["tavily"] = json::object();
    aiCfg["tavily"]["api_key"]      = m_searchTavilyKey.toStdString();
    aiCfg["tavily"]["search_depth"] = m_searchTavilyDepth.toStdString();
    aiCfg["tavily"]["max_results"]  = m_searchCount;
    aiCfg["tavily"]["enabled"]      = (m_searchProvider == "tavily" && m_searchEnabled);

    mod::Config::getInstance().write("ai", aiCfg, true);
}

bool ChatBot::searchConfigured() const {
    if (m_searchProvider == "tavily") return !m_searchTavilyKey.isEmpty();
    if (m_searchProvider == "deepseek") return !effectiveSearchKey().isEmpty();
    return false;
}

bool ChatBot::getNativeSearchActive() const {
    // DeepSeek 原生联网工具同样接管上层搜索服务：开启后上层「搜索服务」冻结为「DeepSeek 原生」，
    // 用户原来的 provider 选择只保留在配置里、不做任何改写，所以切回别的模型或关掉该能力就自动解冻。
    // 适配生效时只认“模型原生联网工具”这一个开关，避免残留的 nativeWebSearchEnabled 造成假冻结。
    if (deepseekAdapterActive()) return m_capNativeWebTools;
    return usesResponsesApi() && m_nativeWebSearchEnabled;
}

// -----------------------------------------------------------------------
// DeepSeek 官方 API 适配
// -----------------------------------------------------------------------

bool ChatBot::deepseekAdapterActive() const {
    // 唯一判定点：模型开了适配开关 **且** endpoint 指向官方域名。
    // 域名是硬门槛——中转/第三方端点收到 DeepSeek 专有字段会直接 400。
    return m_deepseekAdapter && isOfficialHttps(QUrl(m_apiEndpoint), QStringLiteral("api.deepseek.com"));
}

bool ChatBot::getDeepseekAdapterActive() const { return deepseekAdapterActive(); }
bool ChatBot::getDeepseekWebToolsActive() const { return deepseekAdapterActive() && m_capNativeWebTools; }
bool ChatBot::getDeepseekSessionTitleActive() const { return deepseekAdapterActive() && m_capSessionTitle; }
bool ChatBot::getFileParsingActive() const { return deepseekAdapterActive() && m_capFileParsing; }

bool ChatBot::deepseekCitationStrippingActive() const {
    // 只有联网工具/阅读链接的回答才需要剥内联角标；普通模型（含数学、数组内容）行为保持不变。
    return deepseekAdapterActive() && (m_capNativeWebTools || m_capReadUrl);
}

QString ChatBot::sanitizeAnswerText(const QString& text) const {
    if (text.isEmpty() || !deepseekCitationStrippingActive()) return text;
    return stripInlineCitationMarkers(text);
}

bool ChatBot::nativeTitleRequestWanted() const {
    if (!getDeepseekSessionTitleActive()) return false;
    // 「会话标题」这个模型能力开关本身就是授权，不再要求外层 ai.auto_title.enabled：
    // 后者默认是 false（见 Config 默认值），再要求它等于让原生标题默认永远静默 ——
    // 真机反馈"开了没区别"的一半原因就是这个。冻结语义也没变：原生标题生效期间
    // requestAutoTitle() 会跳过本会话，不需要外层开关来"关掉"本地标题模型。
    // 官方文档核对（2026-11-22）：请求体是 "title": {"enabled": true}，
    // Chat Completions 流式取最后一个 chunk 的 choices[0].delta.title、非流式取
    // choices[0].message.title；Responses/Messages 取顶层 title 或 response.title ——
    // 与本文件的 extractSessionTitle() 一致。
    if (!m_sessions.contains(m_currentSessionId)) return false;
    const auto& session = m_sessions[m_currentSessionId];
    if (session.manualTitle || session.completedRounds > 0
        || (!session.previewTitle && !isPlaceholderSessionTitle(session.title)))
        return false;
    // 官方建议只在会话第一次请求上开启 title（响应最多多等 5 秒），每个会话只发一次。
    return !m_nativeTitleRequested.contains(m_currentSessionId);
}

void ChatBot::applyNativeSessionTitle(const QString& title) {
    const QString value = title.simplified();
    if (value.isEmpty() || value.size() > 80 || value.contains("data:", Qt::CaseInsensitive)) return;
    if (!m_sessions.contains(m_currentSessionId)) return;
    auto& session = m_sessions[m_currentSessionId];
    // 手动改名优先，与本地自动标题同样的保护；已经有真实标题也不覆盖。
    // 但"发送时用用户原话兜出来的预览标题"必须能被覆盖：那条预览串在请求发出时就写进
    // session.title 了，而原生标题要等响应回来，否则这里永远判定"已有标题"而丢弃。
    if (session.manualTitle) return;
    if (!isPlaceholderSessionTitle(session.title) && !session.previewTitle) return;
    session.previewTitle = false;
    session.title     = value.left(32);
    session.updatedAt = QDateTime::currentDateTime().toString(Qt::ISODate);
    saveSessions();
    emit sessionsChanged();
    info("已应用 DeepSeek 原生会话标题: {}", session.title.toStdString());
}

void ChatBot::setNativeSearchEnabled(bool v) {
    if (m_nativeSearchEnabled == v) return;
    m_nativeSearchEnabled = v;
    saveSearchConfig();
    emit searchConfigChanged();
}

bool ChatBot::searchToolAvailable() const {
    // 厂商搜索接管当前模型的搜索；保留外部服务配置，供切回其他模型时使用。
    return !getNativeSearchActive() && m_capToolCall && m_searchEnabled && searchConfigured();
}

QString ChatBot::effectiveSearchKey() const {
    if (m_searchProvider == "deepseek") return m_searchDeepseekKey.isEmpty() ? m_apiKey : m_searchDeepseekKey;
    return m_searchTavilyKey;
}

void ChatBot::setSearchProvider(const QString& provider) {
    // 上层「搜索服务」被模型原生联网工具冻结期间忽略切换（UI 也不可点选），
    // 这样解冻后 ai.search.provider 仍是用户原来的选择，不需要备份/还原。
    if (getDeepseekWebToolsActive()) {
        info("忽略搜索服务切换：当前由 DeepSeek 原生联网工具接管（保留原选择）");
        return;
    }
    const QString p = (provider == "tavily" || provider == "deepseek") ? provider : "off";
    if (m_searchProvider == p) return;
    m_searchProvider = p;
    saveSearchConfig();
    emit searchConfigChanged();
    emit tavilyConfigChanged();
}

void ChatBot::setSearchEnabled(bool v) {
    if (m_searchEnabled == v) return;
    m_searchEnabled = v;
    saveSearchConfig();
    emit searchConfigChanged();
    emit tavilyConfigChanged();
}

void ChatBot::setSearchCount(int count) {
    count = qBound(1, count, 50);
    if (m_searchCount == count) return;
    m_searchCount = count;
    saveSearchConfig();
    emit searchConfigChanged();
    emit tavilyConfigChanged();
}

// 旧属性：只映射 Tavily，保留给旧版资源库
void ChatBot::setTavilyEnabled(bool v) {
    m_searchEnabled = v;
    if (v && m_searchProvider == "off") m_searchProvider = "tavily";
    saveSearchConfig();
    emit searchConfigChanged();
    emit tavilyConfigChanged();
}

QString ChatBot::getSearchConfig() {
    json obj;
    obj["nativeEnabled"]   = m_nativeSearchEnabled;
    obj["provider"]        = m_searchProvider.toStdString();
    obj["enabled"]         = m_searchEnabled;
    obj["count"]           = m_searchCount;
    obj["needContent"]     = m_searchNeedContent;
    obj["tavilyApiKey"]    = m_searchTavilyKey.toStdString();
    obj["deepseekApiKey"]  = m_searchDeepseekKey.toStdString();
    obj["deepseekBaseUrl"] = m_searchDeepseekBaseUrl.toStdString();
    return QString::fromStdString(obj.dump(2));
}

void ChatBot::setSearchConfig(const QString& configJson) {
    QJsonDocument doc = QJsonDocument::fromJson(configJson.toUtf8());
    if (!doc.isObject()) return;

    QJsonObject obj = doc.object();
    if (obj.contains("nativeEnabled")) m_nativeSearchEnabled = obj["nativeEnabled"].toBool();
    if (obj.contains("provider")) {
        const QString p = obj["provider"].toString();
        if (p == "off" || p == "tavily" || p == "deepseek") m_searchProvider = p;
    }
    if (obj.contains("enabled")) m_searchEnabled = obj["enabled"].toBool();
    if (obj.contains("count")) m_searchCount = qBound(1, obj["count"].toInt(5), 50);
    if (obj.contains("needContent")) m_searchNeedContent = obj["needContent"].toBool();
    if (obj.contains("tavilyApiKey")) m_searchTavilyKey = obj["tavilyApiKey"].toString();
    if (obj.contains("deepseekApiKey")) m_searchDeepseekKey = obj["deepseekApiKey"].toString();
    if (obj.contains("deepseekBaseUrl")) {
        const QString url       = obj["deepseekBaseUrl"].toString().trimmed();
        m_searchDeepseekBaseUrl = url.isEmpty() ? "https://api.deepseek.com" : url;
    }

    saveSearchConfig();
    emit searchConfigChanged();
    emit tavilyConfigChanged();
    info("网络搜索配置已保存");
}

QString ChatBot::getTavilyConfig() {
    json obj;
    obj["apiKey"]      = m_searchTavilyKey.toStdString();
    obj["searchDepth"] = m_searchTavilyDepth.toStdString();
    obj["maxResults"]  = m_searchCount;
    obj["enabled"]     = getTavilyEnabled();
    return QString::fromStdString(obj.dump(2));
}

void ChatBot::setTavilyConfig(const QString& configJson) {
    QJsonDocument doc = QJsonDocument::fromJson(configJson.toUtf8());
    if (!doc.isObject()) return;

    QJsonObject obj = doc.object();
    if (obj.contains("apiKey")) m_searchTavilyKey = obj["apiKey"].toString();
    if (obj.contains("searchDepth")) m_searchTavilyDepth = obj["searchDepth"].toString();
    if (obj.contains("maxResults")) m_searchCount = qBound(1, obj["maxResults"].toInt(5), 50);
    if (obj.contains("enabled")) {
        m_searchEnabled = obj["enabled"].toBool();
        if (m_searchEnabled && m_searchProvider == "off") m_searchProvider = "tavily";
    }

    saveSearchConfig();
    emit searchConfigChanged();
    emit tavilyConfigChanged();
    info("Tavily 配置已保存");
}

void ChatBot::injectToolDefinitions(QJsonObject& requestBody) {
    // 工具总开关关闭：一个工具都不声明（含服务端工具）。历史里已有的 tool_calls/tool
    // 结果保持原样，请求结构依然自洽；模型只能改用文字回答。
    if (!m_toolsEnabled) return;

    QJsonArray tools;

    const bool deepseekAdapter = deepseekAdapterActive();
    // Anthropic Messages 兼容端点的服务端工具必须显式带 name（官方指南）
    const bool anthropic = m_apiEndpoint.contains(QStringLiteral("/messages"), Qt::CaseInsensitive);

    if (deepseekAdapter && m_capNativeWebTools && m_nativeSearchEnabled) {
        QJsonObject tool{
            {"type", QStringLiteral("deepseek_web_search")}
        };
        if (anthropic) tool["name"] = QStringLiteral("deepseek_web_search");
        tools.append(tool);
    }

    if (deepseekAdapter && m_capReadUrl) {
        QJsonObject tool{
            {"type", QStringLiteral("deepseek_read_url")}
        };
        if (anthropic) tool["name"] = QStringLiteral("deepseek_read_url");
        tools.append(tool);
    }

    // 服务端工具互斥：DeepSeek 原生工具存在时不能再声明 web_search / image_generation（官方会 400）
    if (!deepseekAdapter && usesResponsesApi() && m_capImageGeneration)
        tools.append(
            QJsonObject{
                {"type", "image_generation"}
        }
        );

    if (!deepseekAdapter && getNativeSearchActive() && m_nativeSearchEnabled)
        tools.append(
            QJsonObject{
                {"type", "web_search"}
        }
        );

    if (searchToolAvailable()) {
        QJsonObject funcParam;
        funcParam["type"] = "object";

        QJsonObject queryProp;
        queryProp["type"] = "string";
        queryProp["description"] =
            "The search query in the user's language. Supports site:, -site:, lang:, after:, before: and quoted "
            "phrases.";

        QJsonObject properties;
        properties["query"] = queryProp;

        funcParam["properties"] = properties;
        funcParam["required"]   = QJsonArray({"query"});

        QJsonObject func;
        func["name"]        = "web_search";
        func["description"] = "Search the web for up-to-date information. Use when the user asks about current events, "
                              "recent facts, anything after your training data, or when a fact needs verification. "
                              "Returns titles, URLs, dates and summaries.";
        func["parameters"]  = funcParam;

        if (usesResponsesApi()) {
            func["type"] = "function";
            tools.append(func);
        } else {
            QJsonObject tool;
            tool["type"]     = "function";
            tool["function"] = func;
            tools.append(tool);
        }
    }

    if (m_capToolCall && m_shellMode != mod::shell::ToolMode::Off) {
        QJsonObject funcParam;
        funcParam["type"] = "object";

        QJsonObject commandProp;
        commandProp["type"]        = "string";
        commandProp["description"] = "The shell command to execute (runs via /bin/sh -c)";

        QJsonObject properties;
        properties["command"] = commandProp;

        funcParam["properties"] = properties;
        funcParam["required"]   = QJsonArray({"command"});

        QJsonObject func;
        func["name"] = "shell_exec";
        if (m_shellMode == mod::shell::ToolMode::Automatic) {
            func["description"] =
                "Execute a shell command on the user's Linux device. Automatic mode only executes a strict "
                "read-only web-fetch policy: curl (http/https public URLs only) piped into head/tail/grep/cut/tr/"
                "sort/uniq/wc/cat reading stdin. Commands outside the policy are rejected. Use it to fetch web "
                "pages after web_search; do not try file/*nix admin operations.";
        } else if (m_shellMode == mod::shell::ToolMode::Restricted) {
            func["description"] = "Execute /bin/sh commands without per-command approval as unprivileged UID 65533. "
                                  "Working directory persists until app restart. No privilege escalation. "
                                  "Network and world-readable/writable files remain accessible. This is not a sandbox. "
                                  "Blocklist, timeout and output limits apply.";
        } else if (m_shellMode == mod::shell::ToolMode::Full) {
            func["description"] = "Execute /bin/sh commands without per-command approval with full application "
                                  "privileges (root on this device). Use only for the user requested task. "
                                  "Blocklist, timeout and output limits still apply.";
        } else {
            func["description"] = "Execute a shell command on the user's Linux device. Requires user approval. "
                                  "Use for file operations, system queries, diagnostics, package management, etc.";
        }
        func["parameters"] = funcParam;

        if (usesResponsesApi()) {
            func["type"] = "function";
            tools.append(func);
        } else {
            QJsonObject tool;
            tool["type"]     = "function";
            tool["function"] = func;
            tools.append(tool);
        }
    }

    if (!tools.isEmpty()) {
        requestBody["tools"]       = tools;
        requestBody["tool_choice"] = "auto";
    }
}

// 工具总开关关闭后到达的工具调用：修好 id、建卡片、写入明确失败结果，然后立刻带着这些
// 结果继续对话。这样历史里不会留下悬空的 tool_calls（那才是 400 的来源），也不会执行
// 任何工具；已有消息与工具卡片不受影响。
void ChatBot::rejectDisabledToolCalls(QJsonArray& calls, const QString& reason) {
    if (calls.isEmpty()) return;
    m_toolCallBatch.clear();
    QSet<QString> ids;
    for (int i = 0; i < calls.size(); ++i) {
        QJsonObject call = calls.at(i).toObject();
        QString     id   = call.value(QLatin1String("id")).toString();
        if (id.isEmpty() || ids.contains(id)) {
            id                        = m_responseMessageId + QStringLiteral("_disabled_") + QString::number(i);
            call[QLatin1String("id")] = id;
            calls.replace(i, call);
        }
        ids.insert(id);
        prepareTool(i, json::parse(QJsonDocument(call).toJson(QJsonDocument::Compact).toStdString()));
        m_toolCallBatch.append(
            {id,
             call.value(QLatin1String("function")).toObject().value(QLatin1String("name")).toString(),
             true,
             reason}
        );
    }
    // 修好的 id 落回本轮 assistant 消息，保证每个 tool 结果都能和它的调用配对。
    const QString normalized = QString::fromUtf8(QJsonDocument(calls).toJson(QJsonDocument::Compact));
    for (auto& message : currentMessages()) {
        if (message.messageId != m_responseMessageId) continue;
        message.toolCallsJson = normalized;
        message.toolStates    = m_responseToolStates;
    }
    for (const auto& entry : m_toolCallBatch)
        updateTool(entry.id, QStringLiteral("error"), QStringLiteral("工具调用已被关闭"), entry.result);
    emit toolCallReceived(normalized);
    emit messagesChanged();
    saveSessions();
    // 立刻带着失败结果继续对话（本轮不声明任何工具，模型会改用文字回答）。
    tryFlushToolBatch();
}

void ChatBot::dispatchToolCalls(const QString& toolCallsJson) {
    if (m_cancelled) return;
    const auto doc = QJsonDocument::fromJson(toolCallsJson.toUtf8());
    if (!doc.isArray()) {
        finishOutstandingTools("error", "工具调用格式无效");
        emit toolCallReceived(toolCallsJson);
        emit errorOccurred("工具调用格式无效，本次没有执行");
        return;
    }
    auto calls = doc.array();
    if (!m_toolsEnabled) {
        // 总开关关闭后模型仍可能照旧发起工具调用（历史里带着工具结果，或服务端工具）。
        // 这里统一拒绝并写入失败结果，而不是留下没有结果的 tool_calls（那才是 400 的来源）。
        rejectDisabledToolCalls(calls, QStringLiteral("工具调用已被用户关闭，本次没有执行。"));
        return;
    }
    m_toolCallBatch.clear();
    QSet<QString> ids;
    QSet<QString> invalidIds;
    // Register every entry before any synchronous rejection can resolve the batch.
    for (int i = 0; i < calls.size(); ++i) {
        auto call = calls[i].toObject();
        auto id = call["id"].toString();
        if (id.isEmpty() || ids.contains(id)) {
            id = m_responseMessageId + "_invalid_" + QString::number(i);
            call["id"] = id;
            invalidIds.insert(id);
            calls[i] = call;
        }
        ids.insert(id);
        prepareTool(i, json::parse(QJsonDocument(call).toJson().toStdString()));
        m_toolCallBatch.append({id, call["function"].toObject()["name"].toString(), false, ""});
    }
    // Store repaired IDs only locally and in the API's own tool_calls field.
    for (auto& message : currentMessages()) {
        if (message.messageId == m_responseMessageId) {
            message.toolCallsJson = QString::fromUtf8(QJsonDocument(calls).toJson(QJsonDocument::Compact));
            message.toolStates = m_responseToolStates;
        }
    }
    emit toolCallReceived(toolCallsJson);
    for (const auto& value : calls) {
        if (m_cancelled) break;
        const auto call = value.toObject();
        const auto id = call["id"].toString();
        const auto fn = call["function"].toObject();
        const auto name = fn["name"].toString();
        const auto args = QJsonDocument::fromJson(fn["arguments"].toString().toUtf8());
        const bool search = name == "web_search" || name == "tavily_search" || name == "deepseek_search";
        const bool shell    = name == "shell_exec";
        const auto argument = args.object().value(search ? "query" : "command");
        QString    failure;
        if (invalidIds.contains(id) || !args.isObject() || !argument.isString()
            || argument.toString().trimmed().isEmpty())
            failure = "工具调用参数无效或不完整，本次没有执行。";
        else if (!(search && searchToolAvailable()) && !(shell && m_capToolCall && m_shellToolEnabled))
            failure = "工具 " + name + " 当前不可用或未启用，本次没有执行。";
        // Shell 命令一律先经过结构解析 + 策略判定（off 模式在上面已按“工具不可用”拦截）。
        mod::shell::Decision shellDecision;
        if (failure.isEmpty() && shell) {
            shellDecision = mod::shell::evaluateCommand(argument.toString().toStdString(), shellPolicyConfig());
            if (!shellDecision.allowed && !shellDecision.needsConfirm) {
                failure = QString::fromStdString(shellDecision.reason);
                warn(
                    "Shell 策略拒绝 [{}], mode={}, code={}, reason={}",
                    id.toStdString(),
                    mod::shell::toolModeName(m_shellMode),
                    mod::shell::decisionCodeName(shellDecision.code),
                    shellDecision.reason
                );
            }
        }
        if (!failure.isEmpty()) {
            updateTool(id, "error", failure, failure);
            submitToolResultBatched(id, name, failure);
            if (shell) emit shellCommandFinished(id, false, failure, fn["arguments"].toString());
        } else if (search) {
            executeWebSearch(id, argument.toString());
        } else if (shellDecision.needsConfirm) {
            // 只有 confirm 模式逐条询问；其余开启模式直接执行或拒绝。
            m_pendingShellExecs.append({id, argument.toString()});
            emit shellCommandPending(id, argument.toString());
        } else {
            // 无需逐条确认：策略放行后入队，仍受并发/超时/输出/取消约束。
            updateTool(
                id,
                "pending",
                "自动执行（" + getShellMode() + "）：" + QString::fromStdString(shellDecision.summary),
                argument.toString()
            );
            QueuedShellExec request;
            request.toolCallId = id;
            request.command    = argument.toString();
            request.sessionId  = m_currentSessionId;
            request.batchId    = m_responseMessageId;
            request.requestSeq = m_requestSeq;
            request.automatic  = true;
            info(
                "Shell automatic 放行 [{}], code={}, summary={}",
                id.toStdString(),
                mod::shell::decisionCodeName(shellDecision.code),
                shellDecision.summary
            );
            enqueueShellExec(request);
        }
    }
    // All unavailable calls still have results and a visible terminal state.
    saveSessions();
    if (calls.isEmpty()) {
        finishOutstandingTools("error", "工具调用为空");
        emit errorOccurred("工具调用为空，本次没有执行");
    }
}

void ChatBot::executeWebSearch(const QString& toolCallId, const QString& query) {
    if (m_searchProvider == "deepseek") executeDeepSeekSearch(toolCallId, query);
    else executeTavilySearch(toolCallId, query);
}

QString ChatBot::formatSearchResults(const QString& query, const QJsonArray& results, bool includeContent) const {
    QString   formatted           = QString("网络搜索结果（查询: \"%1\"）：\n\n").arg(query);
    int       count               = 0;
    const int perItemContentLimit = 1500;

    for (const auto& val : results) {
        QJsonObject r = val.toObject();

        QString title = r["title"].toString();
        QString url   = r["url"].toString();
        // summary 是官方给模型阅读的长摘要；snippet/content 作为兼容回退
        QString summary = r["summary"].toString();
        if (summary.isEmpty()) summary = r["snippet"].toString();
        if (summary.isEmpty()) summary = r["content"].toString();
        if (summary.isEmpty() && url.isEmpty()) continue;

        QStringList meta;
        QString     date = r["date"].toString();
        if (date.isEmpty()) date = r["published_date"].toString();
        if (!date.isEmpty()) meta << date;
        const QString site = r["site_name"].toString();
        if (!site.isEmpty()) meta << site;

        QString item = QString("%1. %2\n   %3\n").arg(++count).arg(title.isEmpty() ? url : title).arg(url);
        if (!meta.isEmpty()) item += "   " + meta.join(" | ") + "\n";

        if (!summary.isEmpty()) {
            if (summary.length() > 800) summary = summary.left(800) + "…";
            summary.replace("\n", " ");
            item += "   " + summary + "\n";
        }
        item += "\n";

        if (includeContent) {
            QString content = r["content"].toString();
            if (!content.isEmpty()) {
                if (content.length() > perItemContentLimit) content = content.left(perItemContentLimit) + "…";
                item += content + "\n\n";
            }
        }

        if (formatted.length() + item.length() > m_searchMaxChars) {
            formatted += "（结果已按长度截断）\n";
            break;
        }
        formatted += item;
    }

    return count == 0 ? QString() : formatted;
}

void ChatBot::executeTavilySearch(const QString& toolCallId, const QString& query) {
    info("Tavily 搜索: {}", query.toStdString());
    emit webSearchStarted(toolCallId, query);
    emit tavilySearchStarted(toolCallId, query);

    QJsonObject body;
    body["query"]        = query;
    body["search_depth"] = m_searchTavilyDepth;
    body["max_results"]  = m_searchCount;

    QNetworkRequest request;
    request.setUrl(QUrl("https://api.tavily.com/search"));
    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    request.setRawHeader("Authorization", QString("Bearer %1").arg(m_searchTavilyKey).toUtf8());
    request.setRawHeader("User-Agent", "PenMods ChatBot/1.0");

    QByteArray     data  = QJsonDocument(body).toJson(QJsonDocument::Compact);
    QNetworkReply* reply = m_networkManager->post(request, data);
    m_activeReplies.append(reply);

    connect(reply, &QNetworkReply::finished, this, [this, reply, toolCallId, query]() {
        if (!m_activeReplies.contains(reply)) {
            reply->deleteLater();
            return;
        }
        m_activeReplies.removeAll(reply);

        if (m_cancelled) {
            reply->deleteLater();
            return;
        }

        const auto       netError = reply->error();
        const QString    errMsg   = reply->errorString();
        const QByteArray raw      = reply->readAll();
        reply->deleteLater();

        if (netError != QNetworkReply::NoError) {
            warn("Tavily 搜索失败: {}", errMsg.toStdString());
            submitToolResultBatched(toolCallId, "web_search", "搜索失败: " + errMsg);
            emit webSearchFinished(toolCallId, false, errMsg, errMsg);
            emit tavilySearchFinished(toolCallId, false, errMsg, errMsg);
            return;
        }

        QJsonDocument doc = QJsonDocument::fromJson(raw);
        if (!doc.isObject()) {
            submitToolResultBatched(toolCallId, "web_search", "搜索失败: 响应格式错误");
            emit webSearchFinished(toolCallId, false, "响应格式错误", "响应格式错误");
            emit tavilySearchFinished(toolCallId, false, "响应格式错误", "响应格式错误");
            return;
        }

        const QJsonArray results   = doc.object()["results"].toArray();
        const QString    formatted = formatSearchResults(query, results, true);
        if (formatted.isEmpty()) {
            submitToolResultBatched(toolCallId, "web_search", "未找到相关结果");
            emit webSearchFinished(toolCallId, true, "未找到结果", "未找到相关结果");
            emit tavilySearchFinished(toolCallId, true, "未找到结果", "未找到相关结果");
            return;
        }

        const int count = results.size();
        submitToolResultBatched(toolCallId, "web_search", formatted);
        emit webSearchFinished(toolCallId, true, QString("找到 %1 条结果").arg(count), formatted);
        emit tavilySearchFinished(toolCallId, true, QString("找到 %1 条结果").arg(count), formatted);
        info("Tavily 搜索完成，找到 {} 条结果", count);
    });
}

void ChatBot::executeDeepSeekSearch(const QString& toolCallId, const QString& query) {
    info("DeepSeek 搜索: {}", query.toStdString());
    emit webSearchStarted(toolCallId, query);
    emit tavilySearchStarted(toolCallId, query);
    requestDeepSeekSearch(toolCallId, query, 0);
}

void ChatBot::requestDeepSeekSearch(const QString& toolCallId, const QString& query, int attempt) {
    const QString key = effectiveSearchKey();
    if (key.isEmpty()) {
        const QString err = "未配置 DeepSeek API Key";
        submitToolResultBatched(toolCallId, "web_search", "搜索失败: " + err);
        emit webSearchFinished(toolCallId, false, err, err);
        emit tavilySearchFinished(toolCallId, false, err, err);
        return;
    }

    QJsonObject body;
    body["query"]        = query;
    body["count"]        = m_searchCount;
    body["need_content"] = m_searchNeedContent;

    // 允许配置 http(s)://host 或 http(s)://host/v1
    QString base = m_searchDeepseekBaseUrl.trimmed();
    while (base.endsWith('/')) base.chop(1);
    if (base.endsWith("/v1")) base.chop(3);
    const QUrl url(base + "/v1/tools/search");

    QNetworkRequest request;
    request.setUrl(url);
    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    request.setRawHeader("Authorization", QString("Bearer %1").arg(key).toUtf8());
    request.setRawHeader("User-Agent", "PenMods ChatBot/1.0");

    QByteArray     data  = QJsonDocument(body).toJson(QJsonDocument::Compact);
    QNetworkReply* reply = m_networkManager->post(request, data);
    m_activeReplies.append(reply);

    connect(reply, &QNetworkReply::finished, this, [this, reply, toolCallId, query, attempt]() {
        if (!m_activeReplies.contains(reply)) {
            reply->deleteLater();
            return;
        }
        m_activeReplies.removeAll(reply);

        if (m_cancelled) {
            reply->deleteLater();
            return;
        }

        const int        httpStatus  = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const auto       netError    = reply->error();
        const QString    netErrorStr = reply->errorString();
        const QByteArray raw         = reply->readAll();
        reply->deleteLater();

        if (netError != QNetworkReply::NoError) {
            const bool retryable = (httpStatus == 408 || httpStatus == 429 || httpStatus >= 500);
            if (retryable && attempt < 1) {
                info("DeepSeek 搜索暂时失败（HTTP {}），1.5s 后重试", httpStatus);
                const auto seq = m_requestSeq;
                QTimer::singleShot(1500, this, [this, toolCallId, query, attempt, seq]() {
                    if (m_cancelled || seq != m_requestSeq) return;
                    requestDeepSeekSearch(toolCallId, query, attempt + 1);
                });
                return;
            }

            QString errMsg;
            // DeepSeek 错误格式：{"error":{"message":"...", ...}}
            const QJsonObject errObj = QJsonDocument::fromJson(raw).object()["error"].toObject();
            if (errObj.contains("message")) errMsg = errObj["message"].toString();
            if (errMsg.isEmpty()) {
                if (httpStatus == 401) errMsg = "DeepSeek API Key 无效";
                else if (httpStatus == 402) errMsg = "DeepSeek 账户余额不足，请充值后重试";
                else if (httpStatus == 429) errMsg = "搜索请求过于频繁，请稍后再试";
                else errMsg = netErrorStr;
            }
            warn("DeepSeek 搜索失败: HTTP {}, {}", httpStatus, errMsg.toStdString());
            submitToolResultBatched(toolCallId, "web_search", "搜索失败: " + errMsg);
            emit webSearchFinished(toolCallId, false, errMsg, errMsg);
            emit tavilySearchFinished(toolCallId, false, errMsg, errMsg);
            return;
        }

        QJsonDocument doc = QJsonDocument::fromJson(raw);
        if (!doc.isObject()) {
            submitToolResultBatched(toolCallId, "web_search", "搜索失败: 响应格式错误");
            emit webSearchFinished(toolCallId, false, "响应格式错误", "响应格式错误");
            emit tavilySearchFinished(toolCallId, false, "响应格式错误", "响应格式错误");
            return;
        }

        const QJsonArray results   = doc.object()["results"].toArray();
        const QString    formatted = formatSearchResults(query, results, m_searchNeedContent);
        if (formatted.isEmpty()) {
            submitToolResultBatched(toolCallId, "web_search", "未找到相关结果");
            emit webSearchFinished(toolCallId, true, "未找到结果", "未找到相关结果");
            emit tavilySearchFinished(toolCallId, true, "未找到结果", "未找到相关结果");
            return;
        }

        const int count = results.size();
        submitToolResultBatched(toolCallId, "web_search", formatted);
        emit webSearchFinished(toolCallId, true, QString("找到 %1 条结果").arg(count), formatted);
        emit tavilySearchFinished(toolCallId, true, QString("找到 %1 条结果").arg(count), formatted);
        info("DeepSeek 搜索完成，找到 {} 条结果", count);
    });
}


// -----------------------------------------------------------------------
// Shell Tool
// -----------------------------------------------------------------------

namespace {

// 边读边截断：最多保留 cap 字节，其余读取后丢弃（QProcess 缓冲区仍会被 drain）。
void appendShellOutput(QString& buffer, int& storedBytes, bool& truncated, int cap, const QByteArray& chunk) {
    if (chunk.isEmpty()) return;
    if (storedBytes >= cap) {
        truncated = true;
        return;
    }
    const int        remaining  = cap - storedBytes;
    const QByteArray part       = chunk.size() <= remaining ? chunk : chunk.left(remaining);
    buffer                     += QString::fromUtf8(part);
    storedBytes                += part.size();
    if (part.size() < chunk.size()) truncated = true;
}

int clampShellTimeoutMs(int value) {
    if (value <= 0) return 0;
    return std::min(value, 120 * 1000);
}

int clampShellMaxOutput(int value) {
    if (value <= 0) return 4096;
    return std::clamp(value, 256, 64 * 1024);
}

int clampShellConcurrent(int value) {
    if (value <= 0) return 2;
    return std::clamp(value, 1, 4);
}

QStringList defaultShellBlocklist() {
    return QStringList{
        "rm -rf /",
        "rm -rf /*",
        "mkfs",
        "dd if=",
        ":(){ :|:&",
        "> /dev/sd",
        "chmod -R 777 /",
        "shutdown",
        "reboot",
        "init 0",
        "init 6",
        "halt",
        "fdisk",
        "mount -o remount"
    };
}

// 配置读取 helper：缺失键、类型不匹配一律回退默认值；不使用 nlohmann 的 value()/at()
// （旧配置缺少某个节时，value() 会抛异常把整个进程 abort）。
bool shellJsonBool(const json& object, const char* key, bool fallback) {
    if (!object.is_object()) return fallback;
    const auto it = object.find(key);
    if (it == object.end()) return fallback;
    if (it->is_boolean()) return it->get<bool>();
    if (it->is_number()) return it->get<double>() != 0.0;
    if (it->is_string()) {
        const std::string value = it->get<std::string>();
        return value == "true" || value == "1";
    }
    return fallback;
}

int shellJsonInt(const json& object, const char* key, int fallback) {
    if (!object.is_object()) return fallback;
    const auto it = object.find(key);
    if (it == object.end()) return fallback;
    if (it->is_number_integer()) return it->get<int>();
    if (it->is_number_unsigned()) return static_cast<int>(it->get<unsigned>());
    if (it->is_number_float()) return static_cast<int>(it->get<double>());
    if (it->is_string()) {
        const std::string value = it->get<std::string>();
        try {
            return std::stoi(value);
        } catch (...) {
            return fallback;
        }
    }
    return fallback;
}

} // namespace

void ChatBot::initShellTool() {
    json aiCfg = mod::Config::getInstance().read("ai");

    // 旧配置/损坏配置可能没有 ai 节或 shell_tool 节：按 off 处理（fail closed），
    // 全程不用 nlohmann value()/at()，避免缺节时抛异常导致进程 abort。
    const auto failClosed = [this](const std::string& reason) {
        const mod::shell::ToolMode previous = m_shellMode;
        m_shellMode                         = mod::shell::ToolMode::Off;
        m_shellToolEnabled                  = false;
        m_shellToolTimeoutMs                = 10000;
        m_shellToolMaxOutput                = 4096;
        m_shellToolMaxConcurrent            = 2;
        m_shellToolBlocklist                = defaultShellBlocklist();
        if (previous != mod::shell::ToolMode::Off) abortAllShellExecs(QString::fromStdString(reason));
        emit shellToolConfigChanged();
        warn("{}", reason);
    };
    if (!aiCfg.is_object()) {
        failClosed("Shell tool 配置缺失（ai 节不存在或格式错误），已按 off 处理");
        return;
    }
    const auto sectionIt = aiCfg.find("shell_tool");
    if (sectionIt == aiCfg.end() || !sectionIt->is_object()) {
        failClosed("Shell tool 配置缺失（旧配置没有 shell_tool 节），已按 off 处理");
        return;
    }
    const json& st = *sectionIt;

    // mode 优先；缺失/非法时按旧 enabled 推导：true -> confirm（绝不自动开启 automatic）。
    mod::shell::ToolMode mode     = mod::shell::ToolMode::Off;
    bool                 haveMode = false;
    const auto           modeIt   = st.find("mode");
    if (modeIt != st.end() && modeIt->is_string()) {
        haveMode = mod::shell::toolModeFromName(modeIt->get<std::string>(), mode);
        if (!haveMode) warn("Shell tool mode 配置非法，按旧 enabled 兼容逻辑处理");
    }
    if (!haveMode) {
        mode = shellJsonBool(st, "enabled", false) ? mod::shell::ToolMode::Confirm : mod::shell::ToolMode::Off;
    }

    const mod::shell::ToolMode previousMode = m_shellMode;
    m_shellMode                             = mode;
    m_shellToolEnabled                      = (mode != mod::shell::ToolMode::Off);
    m_shellToolTimeoutMs                    = clampShellTimeoutMs(shellJsonInt(st, "timeout_ms", 10000));
    m_shellToolMaxOutput                    = clampShellMaxOutput(shellJsonInt(st, "max_output_bytes", 4096));
    m_shellToolMaxConcurrent                = clampShellConcurrent(shellJsonInt(st, "max_concurrent", 2));

    m_shellToolBlocklist.clear();
    const auto blocklistIt = st.find("blocklist");
    if (blocklistIt != st.end() && blocklistIt->is_array()) {
        for (const auto& item : *blocklistIt) {
            if (item.is_string()) m_shellToolBlocklist.append(QString::fromStdString(item.get<std::string>()));
        }
    } else {
        m_shellToolBlocklist = defaultShellBlocklist();
    }

    // 配置重载后模式可能变窄：取消不再允许的请求，避免用户以为已经关闭却继续执行。
    if (previousMode != m_shellMode) {
        if (m_shellMode == mod::shell::ToolMode::Off) {
            abortAllShellExecs("Shell 工具已关闭，本次执行已取消");
        } else {
            abortAllShellExecs("Shell 模式已切换，本次执行已取消");
        }
    }

    emit shellToolConfigChanged();
    info(
        "Shell tool 配置已加载, mode={}, timeout={}ms, max_output={}B, max_concurrent={}, blocklist={} 条",
        mod::shell::toolModeName(m_shellMode),
        m_shellToolTimeoutMs,
        m_shellToolMaxOutput,
        m_shellToolMaxConcurrent,
        static_cast<int>(m_shellToolBlocklist.size())
    );
}

void ChatBot::persistShellToolConfig() {
    json aiCfg = mod::Config::getInstance().read("ai");
    if (!aiCfg.is_object()) aiCfg = json::object();
    const auto sectionIt = aiCfg.find("shell_tool");
    if (sectionIt == aiCfg.end() || !sectionIt->is_object()) aiCfg["shell_tool"] = json::object();

    json& shell               = aiCfg["shell_tool"];
    shell["mode"]             = mod::shell::toolModeName(m_shellMode);
    shell["enabled"]          = (m_shellMode != mod::shell::ToolMode::Off);
    shell["timeout_ms"]       = m_shellToolTimeoutMs;
    shell["max_output_bytes"] = m_shellToolMaxOutput;
    shell["max_concurrent"]   = m_shellToolMaxConcurrent;
    json bl                   = json::array();
    for (const auto& pattern : m_shellToolBlocklist) bl.push_back(pattern.toStdString());
    shell["blocklist"] = bl;
    if (!mod::Config::getInstance().write("ai", aiCfg, true)) {
        warn("Shell tool 配置写入失败（ai 配置节不可写），本次修改仅保留在内存中");
    }
}

mod::shell::PolicyConfig ChatBot::shellPolicyConfig() const {
    mod::shell::PolicyConfig config;
    config.mode = m_shellMode;
    config.blocklist.reserve(static_cast<std::size_t>(m_shellToolBlocklist.size()));
    for (const auto& pattern : m_shellToolBlocklist) config.blocklist.push_back(pattern.toStdString());
    return config;
}

QString ChatBot::auditShellCommand(const QString& command) {
    const mod::shell::AuditReport report   = mod::shell::auditCommand(command.toStdString());
    const mod::shell::Decision    decision = mod::shell::evaluateCommand(command.toStdString(), shellPolicyConfig());

    auto toJsonArray = [](const std::vector<std::string>& values) {
        QJsonArray array;
        for (const auto& value : values) array.append(QString::fromStdString(value));
        return array;
    };

    QJsonObject obj;
    obj["policyVersion"] = QString::fromLatin1(mod::shell::policyVersion());
    obj["mode"]          = getShellMode();
    obj["ok"]            = report.ok;
    obj["error"]         = QString::fromStdString(report.error);
    obj["summary"]       = QString::fromStdString(report.summary);
    obj["allowed"]       = decision.allowed;
    obj["needsConfirm"]  = decision.needsConfirm;
    obj["decisionCode"]  = QString::fromLatin1(mod::shell::decisionCodeName(decision.code));
    obj["reason"]        = QString::fromStdString(decision.reason);
    obj["commands"]      = toJsonArray(report.commands);
    obj["warnings"]      = toJsonArray(report.warnings);
    obj["features"]      = toJsonArray(report.features);
    return QString::fromUtf8(QJsonDocument(obj).toJson(QJsonDocument::Compact));
}

void ChatBot::setShellToolEnabled(bool v) {
    // 旧接口只映射到 confirm：要 automatic 必须显式 setShellMode("automatic")。
    setShellMode(v ? "confirm" : "off");
}

void ChatBot::setShellMode(const QString& mode) {
    mod::shell::ToolMode parsed = mod::shell::ToolMode::Off;
    if (!mod::shell::toolModeFromName(mode.toStdString(), parsed)) {
        warn("setShellMode: 非法模式 {}，已忽略", mode.toStdString());
        return;
    }
    const mod::shell::ToolMode previous = m_shellMode;
    if (previous == parsed) return;

    m_shellMode        = parsed;
    m_shellToolEnabled = (parsed != mod::shell::ToolMode::Off);
    persistShellToolConfig();

    if (parsed == mod::shell::ToolMode::Off) {
        abortAllShellExecs("Shell 工具已关闭，本次执行已取消");
    } else {
        abortAllShellExecs("Shell 模式已切换，本次执行已取消");
    }

    emit shellToolConfigChanged();
    info("Shell mode 已切换: {} -> {}", mod::shell::toolModeName(previous), mod::shell::toolModeName(parsed));
}

QString ChatBot::getShellToolConfig() {
    json obj;
    obj["mode"]             = mod::shell::toolModeName(m_shellMode);
    obj["enabled"]          = m_shellToolEnabled;
    obj["timeout_ms"]       = m_shellToolTimeoutMs;
    obj["max_output_bytes"] = m_shellToolMaxOutput;
    obj["max_concurrent"]   = m_shellToolMaxConcurrent;
    obj["policy_version"]   = mod::shell::policyVersion();
    json bl                 = json::array();
    for (const auto& pattern : m_shellToolBlocklist) bl.push_back(pattern.toStdString());
    obj["blocklist"]        = bl;
    json automaticAllowlist = json::array();
    for (const auto& name : mod::shell::automaticAllowedCommands()) automaticAllowlist.push_back(name);
    obj["automatic_allowlist"] = automaticAllowlist;
    return QString::fromStdString(obj.dump(2));
}

void ChatBot::setShellToolConfig(const QString& configJson) {
    QJsonDocument doc = QJsonDocument::fromJson(configJson.toUtf8());
    if (!doc.isObject()) return;

    const QJsonObject          obj      = doc.object();
    const mod::shell::ToolMode previous = m_shellMode;

    mod::shell::ToolMode newMode    = m_shellMode;
    bool                 modeParsed = false;
    if (obj.contains("mode") && obj["mode"].isString()) {
        modeParsed = mod::shell::toolModeFromName(obj["mode"].toString().toStdString(), newMode);
        if (!modeParsed) warn("setShellToolConfig: 非法 mode {}，保持原模式", obj["mode"].toString().toStdString());
    } else if (obj.contains("enabled") && obj["enabled"].isBool()) {
        // 旧版 QML 只提交 enabled：true 只映射到 confirm（安全回退）
        newMode    = obj["enabled"].toBool() ? mod::shell::ToolMode::Confirm : mod::shell::ToolMode::Off;
        modeParsed = true;
    }
    if (modeParsed) {
        m_shellMode        = newMode;
        m_shellToolEnabled = (newMode != mod::shell::ToolMode::Off);
    }

    if (obj.contains("timeout_ms")) m_shellToolTimeoutMs = clampShellTimeoutMs(obj["timeout_ms"].toInt(10000));
    if (obj.contains("max_output_bytes")) {
        m_shellToolMaxOutput = clampShellMaxOutput(obj["max_output_bytes"].toInt(4096));
    }
    if (obj.contains("max_concurrent")) m_shellToolMaxConcurrent = clampShellConcurrent(obj["max_concurrent"].toInt(2));
    if (obj.contains("blocklist") && obj["blocklist"].isArray()) {
        m_shellToolBlocklist.clear();
        for (const auto& v : obj["blocklist"].toArray()) m_shellToolBlocklist.append(v.toString());
    }

    persistShellToolConfig();

    if (previous != m_shellMode) {
        if (m_shellMode == mod::shell::ToolMode::Off) {
            abortAllShellExecs("Shell 工具已关闭，本次执行已取消");
        } else {
            abortAllShellExecs("Shell 模式已切换，本次执行已取消");
        }
    }

    emit shellToolConfigChanged();
    info("Shell tool 配置已保存, mode={}", mod::shell::toolModeName(m_shellMode));
}

void ChatBot::approveShellCommand(const QString& toolCallId) {
    for (int i = 0; i < m_pendingShellExecs.size(); ++i) {
        if (m_pendingShellExecs[i].toolCallId != toolCallId) continue;
        const PendingShellExec pending = m_pendingShellExecs.takeAt(i);
        QueuedShellExec        request;
        request.toolCallId = pending.toolCallId;
        request.command    = pending.command;
        request.sessionId  = m_currentSessionId;
        request.batchId    = m_responseMessageId;
        request.requestSeq = m_requestSeq;
        request.automatic  = false;
        enqueueShellExec(request);
        return;
    }
    warn("approveShellCommand: toolCallId 未找到: {}", toolCallId.toStdString());
}

void ChatBot::denyShellCommand(const QString& toolCallId) {
    for (int i = 0; i < m_pendingShellExecs.size(); ++i) {
        if (m_pendingShellExecs[i].toolCallId == toolCallId) {
            auto pending = m_pendingShellExecs.takeAt(i);

            updateTool(toolCallId, "cancelled", "用户拒绝执行", pending.command);
            submitToolResultBatched(toolCallId, "shell_exec", "用户拒绝了该操作");
            emit shellCommandFinished(toolCallId, false, "用户拒绝执行", pending.command);
            return;
        }
    }
    warn("denyShellCommand: toolCallId 未找到: {}", toolCallId.toStdString());
}

bool ChatBot::isShellRequestCurrent(const QueuedShellExec& request) const {
    return request.requestSeq == m_requestSeq && request.sessionId == m_currentSessionId
        && request.batchId == m_responseMessageId;
}

void ChatBot::enqueueShellExec(const QueuedShellExec& request) {
    if (!isShellRequestCurrent(request)) {
        info("Shell 请求已过期，未入队 [{}]", request.toolCallId.toStdString());
        return;
    }
    if (m_activeShellExecs.size() >= m_shellToolMaxConcurrent) {
        if (m_queuedShellExecs.size() >= m_shellToolQueueLimit) {
            const QString reason = "Shell 并发/排队已满，命令未执行，请稍后重试";
            updateTool(request.toolCallId, "error", reason, request.command);
            submitToolResultBatched(request.toolCallId, "shell_exec", reason);
            emit shellCommandFinished(request.toolCallId, false, reason, request.command);
            warn("Shell 队列已满，拒绝 [{}]", request.toolCallId.toStdString());
            return;
        }
        m_queuedShellExecs.append(request);
        updateTool(request.toolCallId, "pending", "等待执行（并发限制）：" + request.command, request.command);
        info("Shell 命令排队 [{}], queue={}", request.toolCallId.toStdString(), m_queuedShellExecs.size());
        return;
    }
    startShellProcess(request);
}

void ChatBot::drainShellQueue() {
    while (m_activeShellExecs.size() < m_shellToolMaxConcurrent && !m_queuedShellExecs.isEmpty()) {
        const QueuedShellExec request = m_queuedShellExecs.takeFirst();
        if (!isShellRequestCurrent(request)) {
            info("Shell 排队请求已过期，丢弃 [{}]", request.toolCallId.toStdString());
            continue;
        }
        startShellProcess(request);
    }
}

namespace {
class RestrictedShellProcess final : public QProcess {
public:
    using QProcess::QProcess;

protected:
    void setupChildProcess() override {
        if (!mod::shell::restrictShellPrivileges()) _exit(126);
    }
};

// Root-owned parent prevents an unprivileged command from replacing the workspace.
QString restrictedShellWorkspace() {
    static QTemporaryDir parent(QDir::tempPath() + "/penmods-ai-XXXXXX");
    static const QString work = [&]() -> QString {
        if (!parent.isValid()) return {};
        const QByteArray base    = QFile::encodeName(parent.path());
        const QString    path    = parent.path() + "/work";
        const QByteArray encoded = QFile::encodeName(path);
        if (chmod(base.constData(), 0711) != 0 || mkdir(encoded.constData(), 0700) != 0
            || chown(encoded.constData(), 65533, 65533) != 0)
            return {};
        return path;
    }();
    return work;
}
} // namespace

void ChatBot::startShellProcess(const QueuedShellExec& request) {
    if (!isShellRequestCurrent(request)) {
        info("Shell 请求已过期，未启动 [{}]", request.toolCallId.toStdString());
        return;
    }

    auto* exec       = new ActiveShellExec;
    exec->toolCallId = request.toolCallId;
    exec->command    = request.command;
    exec->sessionId  = request.sessionId;
    exec->batchId    = request.batchId;
    exec->requestSeq = request.requestSeq;
    exec->automatic  = request.automatic;
    // automatic 不得跳过超时：即使配置 timeout_ms=0，也给一个硬上限。
    exec->timeoutMs       = m_shellToolTimeoutMs > 0 ? m_shellToolTimeoutMs : (request.automatic ? 10000 : 0);
    const bool restricted = m_shellMode == mod::shell::ToolMode::Restricted;
    exec->process         = restricted ? new RestrictedShellProcess(this) : new QProcess(this);
    if (restricted) {
        const QString workspace = restrictedShellWorkspace();
        if (workspace.isEmpty()) {
            exec->process->deleteLater();
            delete exec;
            const QString reason = "受限工作目录创建失败，命令未执行";
            submitToolResultBatched(request.toolCallId, "shell_exec", reason);
            emit shellCommandFinished(request.toolCallId, false, reason, request.command);
            return;
        }
        exec->process->setWorkingDirectory(workspace);
    }

    // 用 setsid 让 /bin/sh 成为新进程组组长：超时/取消时可整组 kill，避免只杀 sh 留下 curl。
    // Qt 5.15 没有 setChildProcessModifier，设备有 busybox setsid（/usr/bin/setsid）。
    const bool useSetsid = QFile::exists("/usr/bin/setsid");
    if (useSetsid) {
        exec->process->setProgram("/usr/bin/setsid");
        exec->process->setArguments({"/bin/sh", "-c", request.command});
    } else {
        exec->process->setProgram("/bin/sh");
        exec->process->setArguments({"-c", request.command});
    }
    exec->process->setProcessChannelMode(QProcess::SeparateChannels);

    // 所有免确认模式使用最小环境，避免继承代理/LD_*/ENV；confirm 继承环境。
    if (request.automatic) {
        QProcessEnvironment env;
        env.insert("PATH", "/usr/bin:/bin:/sbin:/usr/sbin");
        env.insert("HOME", restricted ? restrictedShellWorkspace() : "/nonexistent");
        env.insert("CURL_HOME", "/nonexistent");
        env.insert("TMPDIR", "/tmp");
        env.insert("LC_ALL", "C");
        env.insert("LANG", "C");
        env.insert("SHELL", "/bin/sh");
        exec->process->setProcessEnvironment(env);
    }

    connect(exec->process, &QProcess::readyReadStandardOutput, this, [this, id = request.toolCallId]() {
        auto* e = m_activeShellExecs.value(id);
        if (!e) return;
        appendShellOutput(
            e->stdoutBuf,
            e->stdoutBytes,
            e->stdoutTruncated,
            m_shellToolMaxOutput,
            e->process->readAllStandardOutput()
        );
    });
    connect(exec->process, &QProcess::readyReadStandardError, this, [this, id = request.toolCallId]() {
        auto* e = m_activeShellExecs.value(id);
        if (!e) return;
        const int cap = std::max(512, m_shellToolMaxOutput / 2);
        appendShellOutput(e->stderrBuf, e->stderrBytes, e->stderrTruncated, cap, e->process->readAllStandardError());
    });
    connect(
        exec->process,
        QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
        this,
        [this, id = request.toolCallId](int exitCode, QProcess::ExitStatus status) {
            auto* e = m_activeShellExecs.value(id);
            if (!e) return;
            const bool crashed = (status != QProcess::NormalExit);
            const bool success = (exitCode == 0 && !crashed);
            QString    resultText;
            resultText += QString("Exit code: %1\n").arg(exitCode);
            if (crashed) resultText += "（进程崩溃）\n";
            resultText            += shellResultText(*e);
            const QString summary  = success ? "执行成功" : crashed ? "进程崩溃" : QString("退出码: %1").arg(exitCode);
            finalizeShellExec(id, resultText, success, summary, exitCode);
        }
    );

    connect(exec->process, &QProcess::errorOccurred, this, [this, id = request.toolCallId](QProcess::ProcessError err) {
        if (err != QProcess::FailedToStart) return;
        auto* e = m_activeShellExecs.value(id);
        if (!e) return;
        finalizeShellExec(id, "命令启动失败，请检查命令是否正确。", false, "启动失败", -1);
    });

    m_activeShellExecs.insert(request.toolCallId, exec);
    emit shellCommandStarted(request.toolCallId, request.command);
    info(
        "Shell 命令启动 [{}], automatic={}, setsid={}",
        request.toolCallId.toStdString(),
        request.automatic,
        useSetsid
    );
    exec->process->start();

    if (exec->timeoutMs > 0) {
        exec->timer = new QTimer(this);
        exec->timer->setSingleShot(true);
        connect(exec->timer, &QTimer::timeout, this, [this, id = request.toolCallId]() {
            auto* e = m_activeShellExecs.value(id);
            if (!e) return;
            warn("Shell 命令超时 [{}]: {}", id.toStdString(), e->command.toStdString());
            QString resultText  = QString("命令超时（%1ms）。\n").arg(e->timeoutMs);
            resultText         += shellResultText(*e);
            finalizeShellExec(id, resultText, false, "执行超时", -1);
        });
        exec->timer->start(exec->timeoutMs);
    }
}

QString ChatBot::shellResultText(const ActiveShellExec& exec) const {
    QString out;
    if (!exec.stdoutBuf.isEmpty()) out += "stdout:\n" + exec.stdoutBuf + "\n";
    if (exec.stdoutTruncated) out += "... [stdout 输出已截断]\n";
    if (!exec.stderrBuf.isEmpty()) out += "stderr:\n" + exec.stderrBuf + "\n";
    if (exec.stderrTruncated) out += "... [stderr 输出已截断]\n";
    return out;
}

void ChatBot::finalizeShellExec(
    const QString& toolCallId,
    const QString& resultText,
    bool           success,
    const QString& summary,
    int            exitCode
) {
    auto* e = m_activeShellExecs.value(toolCallId);
    if (!e) return;

    // cleanup 会 delete e，必须先取出会话/批次/请求序号。
    const QString session = e->sessionId;
    const QString batch   = e->batchId;
    const QString command = e->command;
    const int     seq     = e->requestSeq;

    cleanupShellExec(toolCallId);

    const bool current = (seq == m_requestSeq && session == m_currentSessionId && batch == m_responseMessageId);
    if (current) {
        submitToolResultBatched(toolCallId, "shell_exec", resultText);
        emit shellCommandFinished(toolCallId, success, summary, resultText);
        info("Shell 命令完成 [{}], exitCode={}, success={}", command.toStdString(), exitCode, success);
    } else {
        // 取消/切会话/请求过期：绝不把结果提交给模型。
        info("Shell 结果因取消/会话切换/请求过期被丢弃 [{}]", toolCallId.toStdString());
    }

    drainShellQueue();
}

void ChatBot::cleanupShellExec(const QString& toolCallId) {
    auto* e = m_activeShellExecs.take(toolCallId);
    if (!e) return;

    if (e->timer) {
        e->timer->stop();
        e->timer->deleteLater();
    }

    if (e->process) {
        const qint64 pid = e->process->processId();
        e->process->disconnect(this);
        if (e->process->state() != QProcess::NotRunning) {
            // setsid 包装后 sh 是进程组组长：整组 kill，避免留下 curl/head 等子进程。
            if (pid > 0) ::kill(static_cast<pid_t>(-pid), SIGKILL);
            e->process->kill();
            e->process->waitForFinished(300);
        }
        e->process->deleteLater();
    }

    delete e;
}

void ChatBot::abortAllShellExecs(const QString& reason) {
    const auto activeKeys = m_activeShellExecs.keys();
    for (const auto& key : activeKeys) {
        auto* e = m_activeShellExecs.value(key);
        if (!e) continue;
        const QString command = e->command;
        cleanupShellExec(key);
        updateTool(key, "cancelled", reason, command);
        submitToolResultBatched(key, "shell_exec", reason);
        emit shellCommandFinished(key, false, reason, command);
    }

    while (!m_pendingShellExecs.isEmpty()) {
        const PendingShellExec pending = m_pendingShellExecs.takeFirst();
        updateTool(pending.toolCallId, "cancelled", reason, pending.command);
        submitToolResultBatched(pending.toolCallId, "shell_exec", reason);
        emit shellCommandFinished(pending.toolCallId, false, reason, pending.command);
    }

    while (!m_queuedShellExecs.isEmpty()) {
        const QueuedShellExec request = m_queuedShellExecs.takeFirst();
        updateTool(request.toolCallId, "cancelled", reason, request.command);
        submitToolResultBatched(request.toolCallId, "shell_exec", reason);
        emit shellCommandFinished(request.toolCallId, false, reason, request.command);
    }
}

void ChatBot::abortAutomaticShellExecs(const QString& reason) {
    const auto activeKeys = m_activeShellExecs.keys();
    for (const auto& key : activeKeys) {
        auto* e = m_activeShellExecs.value(key);
        if (!e || !e->automatic) continue;
        const QString command = e->command;
        cleanupShellExec(key);
        updateTool(key, "cancelled", reason, command);
        submitToolResultBatched(key, "shell_exec", reason);
        emit shellCommandFinished(key, false, reason, command);
    }

    for (int i = m_queuedShellExecs.size() - 1; i >= 0; --i) {
        if (!m_queuedShellExecs[i].automatic) continue;
        const QueuedShellExec request = m_queuedShellExecs.takeAt(i);
        updateTool(request.toolCallId, "cancelled", reason, request.command);
        submitToolResultBatched(request.toolCallId, "shell_exec", reason);
        emit shellCommandFinished(request.toolCallId, false, reason, request.command);
    }

    // 取消 automatic 的运行中命令后腾出了并发槽位：继续启动仍有效的 confirm 排队请求。
    drainShellQueue();
}


// -----------------------------------------------------------------------
// 数学公式渲染
// -----------------------------------------------------------------------

QString ChatBot::getMathServerPath() const { return m_mathRuntime ? m_mathRuntime->path() : QString(); }
bool ChatBot::getMathRenderEnabled() const { return m_mathRuntime && m_mathRuntime->enabled(); }
bool ChatBot::getMathServerInstalled() const { return m_mathRuntime && m_mathRuntime->installed(); }
QString ChatBot::getMathServerStatus() const { return m_mathRuntime ? m_mathRuntime->status() : QString(); }
bool ChatBot::getMathServerRunning() const { return m_mathRuntime && m_mathRuntime->running(); }

bool ChatBot::startMathServer() { return m_mathRuntime && m_mathRuntime->start(); }
bool ChatBot::startManagedMathServer() { return startMathServer(); }
void ChatBot::initMathRender() {
    if (!m_mathRuntime) {
        m_mathRuntime = new MathServerRuntime(mod::util::getUpdateDirectory() + "/active/mathjax/mathjax-server",
            [](const QJsonObject& settings) {
                auto aiCfg = mod::Config::getInstance().read("ai");
                if (!aiCfg.is_object()) aiCfg = json::object();
                aiCfg["math_render"] = json::parse(QJsonDocument(settings).toJson(QJsonDocument::Compact).toStdString());
                return mod::Config::getInstance().write("ai", std::move(aiCfg), true);
            }, this);
        m_mathRuntime->changed = [this]() { emit mathServerStateChanged(); };
        m_mathRuntime->selectionChanged = [this]() { emit mathRenderConfigChanged(); };
        m_mathRuntime->failed = [this](const QString& reason) {
            warn("Formula renderer: {}", reason.toStdString());
            emit errorOccurred(reason);
        };
    }
    const auto aiCfg = mod::Config::getInstance().read("ai");
    QJsonObject settings;
    if (aiCfg.is_object() && aiCfg.contains("math_render") && aiCfg["math_render"].is_object())
        settings = QJsonDocument::fromJson(QByteArray::fromStdString(aiCfg["math_render"].dump())).object();
    m_mathRuntime->load(settings);
    info("Math render config loaded, enabled={}, path={}", getMathRenderEnabled(), getMathServerPath().toStdString());
}

void ChatBot::setMathRenderEnabled(bool value) {
    if (!m_mathRuntime || !m_mathRuntime->setEnabled(value)) return;
    if (value) startMathServer();
}

void ChatBot::setBubbleRenderMode(const QString& mode) {
    if (mode != "full" && mode != "basic" && mode != "plain") return;
    if (m_bubbleRenderMode == mode) return;

    m_bubbleRenderMode = mode;
    json aiCfg         = mod::Config::getInstance().read("ai");
    if (aiCfg.is_null()) aiCfg = json::object();
    aiCfg["bubble_render_mode"] = mode.toStdString();
    mod::Config::getInstance().write("ai", aiCfg, true);
    emit bubbleRenderModeChanged();
}

QString ChatBot::getMathRenderConfig() {
    return m_mathRuntime ? QString::fromUtf8(QJsonDocument(m_mathRuntime->config()).toJson(QJsonDocument::Indented)) : "{}";
}

void ChatBot::setMathRenderConfig(const QString& configJson) {
    const auto document = QJsonDocument::fromJson(configJson.toUtf8());
    if (!document.isObject() || !m_mathRuntime || !m_mathRuntime->update(document.object())) return;
    if (getMathRenderEnabled()) startMathServer();
}

} // namespace mod::chatbot
