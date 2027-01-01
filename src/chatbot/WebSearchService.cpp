// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "chatbot/WebSearchService.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <QStringList>
#include <QTimer>

namespace mod::chatbot {

namespace {

using json = nlohmann::json;

std::string strOf(const json& o, const char* key, const std::string& def) {
    return (o.contains(key) && o[key].is_string()) ? o[key].get<std::string>() : def;
}

int intOf(const json& o, const char* key, int def) {
    return (o.contains(key) && o[key].is_number_integer()) ? o[key].get<int>() : def;
}

bool boolOf(const json& o, const char* key, bool def) {
    return (o.contains(key) && o[key].is_boolean()) ? o[key].get<bool>() : def;
}

} // namespace

WebSearchConfig loadWebSearchConfig(const json& aiCfg, bool* migratedLegacy) {
    WebSearchConfig cfg;
    if (migratedLegacy) *migratedLegacy = false;
    if (aiCfg.is_null() || !aiCfg.is_object()) return cfg;

    json s = json::object();
    if (aiCfg.contains("search") && aiCfg["search"].is_object()) s = aiCfg["search"];

    QString provider = QString::fromStdString(strOf(s, "provider", "off"));
    if (provider != QLatin1String("off") && provider != QLatin1String("tavily")
        && provider != QLatin1String("deepseek")) {
        provider = QStringLiteral("off");
    }

    cfg.nativeEnabled   = boolOf(s, "native_enabled", true);
    cfg.provider        = provider;
    cfg.enabled         = boolOf(s, "enabled", false);
    cfg.count           = qBound(1, intOf(s, "count", 5), 50);
    cfg.needContent     = boolOf(s, "need_content", false);
    cfg.maxChars        = qBound(500, intOf(s, "max_chars", 6000), 20000);
    cfg.tavilyKey       = QString::fromStdString(strOf(s, "tavily_api_key", ""));
    cfg.tavilyDepth     = QString::fromStdString(strOf(s, "tavily_search_depth", "advanced"));
    cfg.deepseekKey     = QString::fromStdString(strOf(s, "deepseek_api_key", ""));
    cfg.deepseekBaseUrl = QString::fromStdString(strOf(s, "deepseek_base_url", "https://api.deepseek.com"));
    if (cfg.deepseekBaseUrl.trimmed().isEmpty()) cfg.deepseekBaseUrl = QStringLiteral("https://api.deepseek.com");

    // Migrate legacy ai.tavily once when ai.search has nothing configured yet.
    const json old = (aiCfg.contains("tavily") && aiCfg["tavily"].is_object()) ? aiCfg["tavily"] : json::object();
    if (cfg.tavilyKey.isEmpty() && cfg.provider == QLatin1String("off")) {
        const QString oldKey = QString::fromStdString(strOf(old, "api_key", ""));
        if (!oldKey.isEmpty()) {
            cfg.tavilyKey   = oldKey;
            cfg.tavilyDepth = QString::fromStdString(strOf(old, "search_depth", "advanced"));
            cfg.count       = qBound(1, intOf(old, "max_results", 5), 50);
            cfg.enabled     = boolOf(old, "enabled", false);
            cfg.provider    = cfg.enabled ? QStringLiteral("tavily") : QStringLiteral("off");
            if (migratedLegacy) *migratedLegacy = true;
        }
    }
    return cfg;
}

void writeWebSearchConfig(json& aiCfg, const WebSearchConfig& cfg) {
    if (aiCfg.is_null() || !aiCfg.is_object()) aiCfg = json::object();
    if (!aiCfg.contains("search") || !aiCfg["search"].is_object()) aiCfg["search"] = json::object();

    json& s                  = aiCfg["search"];
    s["native_enabled"]      = cfg.nativeEnabled;
    s["provider"]            = cfg.provider.toStdString();
    s["enabled"]             = cfg.enabled;
    s["count"]               = cfg.count;
    s["need_content"]        = cfg.needContent;
    s["max_chars"]           = cfg.maxChars;
    s["tavily_api_key"]      = cfg.tavilyKey.toStdString();
    s["tavily_search_depth"] = cfg.tavilyDepth.toStdString();
    s["deepseek_api_key"]    = cfg.deepseekKey.toStdString();
    s["deepseek_base_url"]   = cfg.deepseekBaseUrl.toStdString();

    // Keep legacy ai.tavily in sync for rollback compatibility.
    if (!aiCfg.contains("tavily") || !aiCfg["tavily"].is_object()) aiCfg["tavily"] = json::object();
    aiCfg["tavily"]["api_key"]      = cfg.tavilyKey.toStdString();
    aiCfg["tavily"]["search_depth"] = cfg.tavilyDepth.toStdString();
    aiCfg["tavily"]["max_results"]  = cfg.count;
    aiCfg["tavily"]["enabled"]      = (cfg.provider == QLatin1String("tavily") && cfg.enabled);
}

QString webSearchConfigToJson(const WebSearchConfig& cfg) {
    json obj;
    obj["nativeEnabled"]   = cfg.nativeEnabled;
    obj["provider"]        = cfg.provider.toStdString();
    obj["enabled"]         = cfg.enabled;
    obj["count"]           = cfg.count;
    obj["needContent"]     = cfg.needContent;
    obj["tavilyApiKey"]    = cfg.tavilyKey.toStdString();
    obj["deepseekApiKey"]  = cfg.deepseekKey.toStdString();
    obj["deepseekBaseUrl"] = cfg.deepseekBaseUrl.toStdString();
    return QString::fromStdString(obj.dump(2));
}

bool applyWebSearchConfigJson(const QString& configJson, WebSearchConfig& cfg) {
    const QJsonDocument doc = QJsonDocument::fromJson(configJson.toUtf8());
    if (!doc.isObject()) return false;

    const QJsonObject obj = doc.object();
    if (obj.contains(QLatin1String("nativeEnabled")))
        cfg.nativeEnabled = obj[QLatin1String("nativeEnabled")].toBool();
    if (obj.contains(QLatin1String("provider"))) {
        const QString p = obj[QLatin1String("provider")].toString();
        if (p == QLatin1String("off") || p == QLatin1String("tavily") || p == QLatin1String("deepseek"))
            cfg.provider = p;
    }
    if (obj.contains(QLatin1String("enabled"))) cfg.enabled = obj[QLatin1String("enabled")].toBool();
    if (obj.contains(QLatin1String("count"))) cfg.count = qBound(1, obj[QLatin1String("count")].toInt(5), 50);
    if (obj.contains(QLatin1String("needContent"))) cfg.needContent = obj[QLatin1String("needContent")].toBool();
    if (obj.contains(QLatin1String("tavilyApiKey"))) cfg.tavilyKey = obj[QLatin1String("tavilyApiKey")].toString();
    if (obj.contains(QLatin1String("deepseekApiKey")))
        cfg.deepseekKey = obj[QLatin1String("deepseekApiKey")].toString();
    if (obj.contains(QLatin1String("deepseekBaseUrl"))) {
        const QString url   = obj[QLatin1String("deepseekBaseUrl")].toString().trimmed();
        cfg.deepseekBaseUrl = url.isEmpty() ? QStringLiteral("https://api.deepseek.com") : url;
    }
    return true;
}

QString tavilyConfigToJson(const WebSearchConfig& cfg) {
    json obj;
    obj["apiKey"]      = cfg.tavilyKey.toStdString();
    obj["searchDepth"] = cfg.tavilyDepth.toStdString();
    obj["maxResults"]  = cfg.count;
    obj["enabled"]     = (cfg.provider == QLatin1String("tavily") && cfg.enabled);
    return QString::fromStdString(obj.dump(2));
}

bool applyTavilyConfigJson(const QString& configJson, WebSearchConfig& cfg) {
    const QJsonDocument doc = QJsonDocument::fromJson(configJson.toUtf8());
    if (!doc.isObject()) return false;

    const QJsonObject obj = doc.object();
    if (obj.contains(QLatin1String("apiKey"))) cfg.tavilyKey = obj[QLatin1String("apiKey")].toString();
    if (obj.contains(QLatin1String("searchDepth"))) cfg.tavilyDepth = obj[QLatin1String("searchDepth")].toString();
    if (obj.contains(QLatin1String("maxResults")))
        cfg.count = qBound(1, obj[QLatin1String("maxResults")].toInt(5), 50);
    if (obj.contains(QLatin1String("enabled"))) {
        cfg.enabled = obj[QLatin1String("enabled")].toBool();
        if (cfg.enabled && cfg.provider == QLatin1String("off")) cfg.provider = QStringLiteral("tavily");
    }
    return true;
}

bool isWebSearchConfigured(const WebSearchConfig& cfg, const QString& fallbackApiKey) {
    if (cfg.provider == QLatin1String("tavily")) return !cfg.tavilyKey.isEmpty();
    if (cfg.provider == QLatin1String("deepseek")) return !resolveEffectiveSearchKey(cfg, fallbackApiKey).isEmpty();
    return false;
}

QString resolveEffectiveSearchKey(const WebSearchConfig& cfg, const QString& fallbackApiKey) {
    if (cfg.provider == QLatin1String("deepseek"))
        return cfg.deepseekKey.isEmpty() ? fallbackApiKey : cfg.deepseekKey;
    return cfg.tavilyKey;
}

QUrl resolveDeepSeekSearchUrl(const QString& baseUrl) {
    QString base = baseUrl.trimmed();
    while (base.endsWith(QLatin1Char('/'))) base.chop(1);
    if (base.endsWith(QLatin1String("/v1"))) base.chop(3);
    return QUrl(base + QStringLiteral("/v1/tools/search"));
}

bool isRetryableSearchStatus(int httpStatus) {
    return httpStatus == 408 || httpStatus == 429 || httpStatus >= 500;
}

QString extractDeepSeekSearchError(int httpStatus, const QByteArray& body, const QString& netErrorString) {
    QString           errMsg;
    const QJsonObject errObj = QJsonDocument::fromJson(body).object()[QLatin1String("error")].toObject();
    if (errObj.contains(QLatin1String("message"))) errMsg = errObj[QLatin1String("message")].toString();
    if (errMsg.isEmpty()) {
        if (httpStatus == 401) errMsg = QStringLiteral("DeepSeek API Key 无效");
        else if (httpStatus == 402) errMsg = QStringLiteral("DeepSeek 账户余额不足，请充值后重试");
        else if (httpStatus == 429) errMsg = QStringLiteral("搜索请求过于频繁，请稍后再试");
        else errMsg = netErrorString;
    }
    return errMsg;
}

QString formatSearchResults(const QString& query, const QJsonArray& results, bool includeContent, int maxChars) {
    QString   formatted           = QStringLiteral("网络搜索结果（查询: \"%1\"）：\n\n").arg(query);
    int       count               = 0;
    const int perItemContentLimit = 1500;

    for (const auto& val : results) {
        const QJsonObject r = val.toObject();

        const QString title = r[QLatin1String("title")].toString();
        const QString url   = r[QLatin1String("url")].toString();
        QString       summary = r[QLatin1String("summary")].toString();
        if (summary.isEmpty()) summary = r[QLatin1String("snippet")].toString();
        if (summary.isEmpty()) summary = r[QLatin1String("content")].toString();
        if (summary.isEmpty() && url.isEmpty()) continue;

        QStringList meta;
        QString     date = r[QLatin1String("date")].toString();
        if (date.isEmpty()) date = r[QLatin1String("published_date")].toString();
        if (!date.isEmpty()) meta << date;
        const QString site = r[QLatin1String("site_name")].toString();
        if (!site.isEmpty()) meta << site;

        QString item = QStringLiteral("%1. %2\n   %3\n").arg(++count).arg(title.isEmpty() ? url : title, url);
        if (!meta.isEmpty()) item += QStringLiteral("   ") + meta.join(QStringLiteral(" | ")) + QLatin1Char('\n');

        if (!summary.isEmpty()) {
            if (summary.length() > 800) summary = summary.left(800) + QStringLiteral("…");
            summary.replace(QLatin1Char('\n'), QLatin1Char(' '));
            item += QStringLiteral("   ") + summary + QLatin1Char('\n');
        }
        item += QLatin1Char('\n');

        if (includeContent) {
            QString content = r[QLatin1String("content")].toString();
            if (!content.isEmpty()) {
                if (content.length() > perItemContentLimit)
                    content = content.left(perItemContentLimit) + QStringLiteral("…");
                item += content + QStringLiteral("\n\n");
            }
        }

        if (formatted.length() + item.length() > maxChars) {
            formatted += QStringLiteral("（结果已按长度截断）\n");
            break;
        }
        formatted += item;
    }

    return count == 0 ? QString() : formatted;
}

WebSearchService::WebSearchService(HttpRequestRunner* runner) : m_runner(runner) {}

void WebSearchService::initFromAiConfig(const json& aiCfg, bool* migratedLegacy) {
    m_config = loadWebSearchConfig(aiCfg, migratedLegacy);
}

void WebSearchService::writeToAiConfig(json& aiCfg) const { writeWebSearchConfig(aiCfg, m_config); }

bool WebSearchService::setNativeEnabled(bool v) {
    if (m_config.nativeEnabled == v) return false;
    m_config.nativeEnabled = v;
    return true;
}

bool WebSearchService::setProvider(const QString& provider) {
    const QString p = (provider == QLatin1String("tavily") || provider == QLatin1String("deepseek"))
                          ? provider
                          : QStringLiteral("off");
    if (m_config.provider == p) return false;
    m_config.provider = p;
    return true;
}

bool WebSearchService::setEnabled(bool v) {
    if (m_config.enabled == v) return false;
    m_config.enabled = v;
    return true;
}

bool WebSearchService::setCount(int count) {
    count = qBound(1, count, 50);
    if (m_config.count == count) return false;
    m_config.count = count;
    return true;
}

void WebSearchService::setTavilyEnabled(bool v) {
    m_config.enabled = v;
    if (v && m_config.provider == QLatin1String("off")) m_config.provider = QStringLiteral("tavily");
}

void WebSearchService::execute(QObject* context, const QString& toolCallId, const QString& query) {
    if (m_config.provider == QLatin1String("deepseek")) executeDeepSeek(context, toolCallId, query);
    else executeTavily(context, toolCallId, query);
}

void WebSearchService::executeTavily(QObject* context, const QString& toolCallId, const QString& query) {
    if (!m_runner) return;
    emitInfo("Tavily 搜索: " + query.toStdString());
    if (m_callbacks.onStarted) m_callbacks.onStarted(toolCallId, query);

    QJsonObject body;
    body[QLatin1String("query")]        = query;
    body[QLatin1String("search_depth")] = m_config.tavilyDepth;
    body[QLatin1String("max_results")]  = m_config.count;

    HttpRequestOptions opts;
    opts.contentType      = QStringLiteral("application/json");
    opts.bearerToken      = m_config.tavilyKey.toUtf8();
    opts.timeoutMs        = 25000;
    opts.maxBytes         = 2 * 1024 * 1024;
    const QByteArray data = QJsonDocument(body).toJson(QJsonDocument::Compact);
    const int        seq  = currentSeq();

    m_runner->post(
        context,
        QUrl(QStringLiteral("https://api.tavily.com/search")),
        data,
        opts,
        [this, toolCallId, query, seq](const HttpResponse& resp) {
            if (isCancelled() || seq != currentSeq()) return;

            if (resp.error != QNetworkReply::NoError) {
                emitWarn("Tavily 搜索失败: " + resp.errorString.toStdString());
                finishSearch(
                    toolCallId,
                    false,
                    resp.errorString,
                    QStringLiteral("搜索失败: ") + resp.errorString,
                    resp.errorString
                );
                return;
            }

            const QJsonDocument doc = QJsonDocument::fromJson(resp.body);
            if (!doc.isObject()) {
                const QString err = QStringLiteral("响应格式错误");
                finishSearch(toolCallId, false, err, QStringLiteral("搜索失败: ") + err, err);
                return;
            }

            const QJsonArray results = doc.object()[QLatin1String("results")].toArray();
            const QString    formatted = formatSearchResults(query, results, true, m_config.maxChars);
            if (formatted.isEmpty()) {
                finishSearch(
                    toolCallId,
                    true,
                    QStringLiteral("未找到结果"),
                    QStringLiteral("未找到相关结果"),
                    QStringLiteral("未找到相关结果")
                );
                return;
            }

            const int count = results.size();
            finishSearch(toolCallId, true, QStringLiteral("找到 %1 条结果").arg(count), formatted, formatted);
            emitInfo("Tavily 搜索完成，找到 " + std::to_string(count) + " 条结果");
        }
    );
}

void WebSearchService::executeDeepSeek(QObject* context, const QString& toolCallId, const QString& query) {
    emitInfo("DeepSeek 搜索: " + query.toStdString());
    if (m_callbacks.onStarted) m_callbacks.onStarted(toolCallId, query);
    requestDeepSeek(context, toolCallId, query, 0);
}

void WebSearchService::requestDeepSeek(QObject* context, const QString& toolCallId, const QString& query, int attempt) {
    if (!m_runner) return;
    const QString key = effectiveKey(currentFallbackKey());
    if (key.isEmpty()) {
        const QString err = QStringLiteral("未配置 DeepSeek API Key");
        finishSearch(toolCallId, false, err, QStringLiteral("搜索失败: ") + err, err);
        return;
    }

    QJsonObject body;
    body[QLatin1String("query")]        = query;
    body[QLatin1String("count")]        = m_config.count;
    body[QLatin1String("need_content")] = m_config.needContent;

    const QUrl url = resolveDeepSeekSearchUrl(m_config.deepseekBaseUrl);

    HttpRequestOptions opts;
    opts.contentType      = QStringLiteral("application/json");
    opts.bearerToken      = key.toUtf8();
    opts.timeoutMs        = 25000;
    opts.maxBytes         = 2 * 1024 * 1024;
    const QByteArray data = QJsonDocument(body).toJson(QJsonDocument::Compact);
    const int        seq  = currentSeq();

    m_runner->post(
        context,
        url,
        data,
        opts,
        [this, context, toolCallId, query, attempt, seq](const HttpResponse& resp) {
            if (isCancelled() || seq != currentSeq()) return;

            if (resp.error != QNetworkReply::NoError) {
                if (isRetryableSearchStatus(resp.httpStatus) && attempt < 1) {
                    emitInfo(
                        "DeepSeek 搜索暂时失败（HTTP " + std::to_string(resp.httpStatus) + "），"
                        + std::to_string(m_retryDelayMs) + "ms 后重试"
                    );
                    const int seq = currentSeq();
                    QTimer::singleShot(m_retryDelayMs, context, [this, context, toolCallId, query, attempt, seq]() {
                        if (isCancelled() || seq != currentSeq()) return;
                        requestDeepSeek(context, toolCallId, query, attempt + 1);
                    });
                    return;
                }

                const QString errMsg = extractDeepSeekSearchError(resp.httpStatus, resp.body, resp.errorString);
                emitWarn(
                    "DeepSeek 搜索失败: HTTP " + std::to_string(resp.httpStatus) + ", " + errMsg.toStdString()
                );
                finishSearch(toolCallId, false, errMsg, QStringLiteral("搜索失败: ") + errMsg, errMsg);
                return;
            }

            const QJsonDocument doc = QJsonDocument::fromJson(resp.body);
            if (!doc.isObject()) {
                const QString err = QStringLiteral("响应格式错误");
                finishSearch(toolCallId, false, err, QStringLiteral("搜索失败: ") + err, err);
                return;
            }

            const QJsonArray results = doc.object()[QLatin1String("results")].toArray();
            const QString    formatted = formatSearchResults(query, results, m_config.needContent, m_config.maxChars);
            if (formatted.isEmpty()) {
                finishSearch(
                    toolCallId,
                    true,
                    QStringLiteral("未找到结果"),
                    QStringLiteral("未找到相关结果"),
                    QStringLiteral("未找到相关结果")
                );
                return;
            }

            const int count = results.size();
            finishSearch(toolCallId, true, QStringLiteral("找到 %1 条结果").arg(count), formatted, formatted);
            emitInfo("DeepSeek 搜索完成，找到 " + std::to_string(count) + " 条结果");
        }
    );
}

void WebSearchService::finishSearch(
    const QString& toolCallId,
    bool           ok,
    const QString& summary,
    const QString& toolResult,
    const QString& uiResult
) {
    if (m_callbacks.submitToolResult)
        m_callbacks.submitToolResult(toolCallId, QStringLiteral("web_search"), toolResult);
    if (m_callbacks.onFinished) m_callbacks.onFinished(toolCallId, ok, summary, uiResult);
}

void WebSearchService::emitInfo(const std::string& msg) const {
    if (m_callbacks.logInfo) m_callbacks.logInfo(msg);
}

void WebSearchService::emitWarn(const std::string& msg) const {
    if (m_callbacks.logWarn) m_callbacks.logWarn(msg);
}

bool WebSearchService::isCancelled() const { return m_callbacks.isCancelled && m_callbacks.isCancelled(); }

int WebSearchService::currentSeq() const { return m_callbacks.requestSeq ? m_callbacks.requestSeq() : 0; }

QString WebSearchService::currentFallbackKey() const {
    return m_callbacks.fallbackApiKey ? m_callbacks.fallbackApiKey() : QString();
}

} // namespace mod::chatbot
