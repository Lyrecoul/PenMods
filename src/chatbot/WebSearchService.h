// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include "chatbot/HttpRequestRunner.h"

#include <QByteArray>
#include <QJsonArray>
#include <QObject>
#include <QString>
#include <QUrl>

#include <functional>
#include <string>

#include <nlohmann/json.hpp>

namespace mod::chatbot {

struct WebSearchConfig {
    bool    nativeEnabled   = true;
    QString provider        = QStringLiteral("off"); // off | tavily | deepseek
    bool    enabled         = false;
    int     count           = 5;
    bool    needContent     = false;
    int     maxChars        = 6000;
    QString tavilyKey;
    QString tavilyDepth     = QStringLiteral("advanced");
    QString deepseekKey;
    QString deepseekBaseUrl = QStringLiteral("https://api.deepseek.com");
};

// Pure config / URL / formatting helpers (host-testable without Qt Widgets or mod::Config).
WebSearchConfig loadWebSearchConfig(const nlohmann::json& aiCfg, bool* migratedLegacy = nullptr);
void            writeWebSearchConfig(nlohmann::json& aiCfg, const WebSearchConfig& cfg);
QString         webSearchConfigToJson(const WebSearchConfig& cfg);
bool            applyWebSearchConfigJson(const QString& configJson, WebSearchConfig& cfg);
QString         tavilyConfigToJson(const WebSearchConfig& cfg);
bool            applyTavilyConfigJson(const QString& configJson, WebSearchConfig& cfg);

bool    isWebSearchConfigured(const WebSearchConfig& cfg, const QString& fallbackApiKey);
QString resolveEffectiveSearchKey(const WebSearchConfig& cfg, const QString& fallbackApiKey);
QUrl    resolveDeepSeekSearchUrl(const QString& baseUrl);
bool    isRetryableSearchStatus(int httpStatus);
QString extractDeepSeekSearchError(int httpStatus, const QByteArray& body, const QString& netErrorString);
QString formatSearchResults(const QString& query, const QJsonArray& results, bool includeContent, int maxChars);

class WebSearchService {
public:
    struct Callbacks {
        std::function<bool()>                                                                 isCancelled;
        std::function<int()>                                                                  requestSeq;
        std::function<QString()>                                                              fallbackApiKey;
        std::function<void(const QString& toolCallId, const QString& toolName, const QString& result)>
            submitToolResult;
        std::function<void(const QString& toolCallId, const QString& query)> onStarted;
        std::function<void(const QString& toolCallId, bool ok, const QString& summary, const QString& resultText)>
                                                onFinished;
        std::function<void(const std::string&)> logInfo;
        std::function<void(const std::string&)> logWarn;
    };

    explicit WebSearchService(HttpRequestRunner* runner = nullptr);

    void setRunner(HttpRequestRunner* runner) { m_runner = runner; }
    void setCallbacks(Callbacks callbacks) { m_callbacks = std::move(callbacks); }
    void setRetryDelayMs(int ms) { m_retryDelayMs = ms; }

    // Config lifecycle
    void initFromAiConfig(const nlohmann::json& aiCfg, bool* migratedLegacy = nullptr);
    void writeToAiConfig(nlohmann::json& aiCfg) const;

    const WebSearchConfig& config() const { return m_config; }
    void                   setConfig(const WebSearchConfig& cfg) { m_config = cfg; }

    bool    nativeEnabled() const { return m_config.nativeEnabled; }
    QString provider() const { return m_config.provider; }
    bool    enabled() const { return m_config.enabled; }
    int     count() const { return m_config.count; }
    bool    configured(const QString& fallbackApiKey) const {
        return isWebSearchConfigured(m_config, fallbackApiKey);
    }
    bool    tavilyEnabled() const { return m_config.provider == QLatin1String("tavily") && m_config.enabled; }
    bool    tavilyConfigured() const { return !m_config.tavilyKey.isEmpty(); }
    QString effectiveKey(const QString& fallbackApiKey) const {
        return resolveEffectiveSearchKey(m_config, fallbackApiKey);
    }

    bool setNativeEnabled(bool v);
    bool setProvider(const QString& provider);
    bool setEnabled(bool v);
    bool setCount(int count);
    void setTavilyEnabled(bool v);

    QString configJson() const { return webSearchConfigToJson(m_config); }
    bool    applyConfigJson(const QString& configJson) { return applyWebSearchConfigJson(configJson, m_config); }
    QString tavilyConfigJson() const { return tavilyConfigToJson(m_config); }
    bool    applyTavilyConfigJson(const QString& configJson) {
        return mod::chatbot::applyTavilyConfigJson(configJson, m_config);
    }

    // Execution
    void execute(QObject* context, const QString& toolCallId, const QString& query);

private:
    void executeTavily(QObject* context, const QString& toolCallId, const QString& query);
    void executeDeepSeek(QObject* context, const QString& toolCallId, const QString& query);
    void requestDeepSeek(QObject* context, const QString& toolCallId, const QString& query, int attempt);

    void finishSearch(const QString& toolCallId, bool ok, const QString& summary, const QString& toolResult, const QString& uiResult);
    void emitInfo(const std::string& msg) const;
    void emitWarn(const std::string& msg) const;
    bool isCancelled() const;
    int  currentSeq() const;
    QString currentFallbackKey() const;

    HttpRequestRunner* m_runner       = nullptr;
    WebSearchConfig    m_config;
    Callbacks          m_callbacks;
    int                m_retryDelayMs = 1500;
};

} // namespace mod::chatbot
