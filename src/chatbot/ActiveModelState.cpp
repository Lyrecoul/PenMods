// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "chatbot/ActiveModelState.h"

#include "chatbot/ModelCatalog.h"

#include <QJsonDocument>
#include <QStringList>

namespace mod::chatbot {

ActiveModelState::ActiveModelState() : m_extraParams(nlohmann::json::object()) {}

ActiveModelState::ApplyResult ActiveModelState::applyModelConfig(const nlohmann::json& modelObj) {
    const ActiveModelConfig cfg = parseActiveModelConfig(modelObj);

    const QString previousEndpoint = m_apiEndpoint;
    const QString previousKey      = m_apiKey;
    m_apiEndpoint                  = QString::fromStdString(cfg.endpoint);
    m_apiKey                       = QString::fromStdString(cfg.apiKey);

    m_model                   = QString::fromStdString(cfg.modelId);
    m_apiProtocol             = QString::fromStdString(cfg.apiProtocol);
    m_temperature             = cfg.temperature;
    m_extraParams             = cfg.extraParams;
    m_maxContextSize          = cfg.maxContextSize;
    m_reasoningEffort         = QString::fromStdString(cfg.reasoningEffort);
    m_nativeWebSearchEnabled  = cfg.nativeWebSearchEnabled;
    m_nativeWebSearchProvider = QString::fromStdString(cfg.nativeWebSearchProvider);
    m_deepseekAdapter         = cfg.deepseekAdapter;

    const QString oldProxyVisionModelId = m_proxyVisionModelId;
    const QString oldProxyVisionPrompt  = m_proxyVisionPrompt;
    m_proxyVisionModelId                = QString::fromStdString(cfg.proxyVisionModelId);
    m_proxyVisionPrompt                 = QString::fromStdString(cfg.proxyVisionPrompt);

    m_capText            = cfg.capText;
    m_capVision          = cfg.capVision;
    m_capAudio           = cfg.capAudio;
    m_capToolCall        = cfg.capToolCall;
    m_capReasoning       = cfg.capReasoning;
    m_capImageGeneration = cfg.capImageGeneration;
    m_capPdf             = cfg.capPdf;
    m_capNativeWebTools  = cfg.capNativeWebTools;
    m_capFileParsing     = cfg.capFileParsing;
    m_capReadUrl         = cfg.capReadUrl;
    m_capSessionTitle    = cfg.capSessionTitle;
    m_capMetaMarker      = cfg.capMetaMarker;

    return {
        m_apiEndpoint != previousEndpoint || m_apiKey != previousKey,
        oldProxyVisionModelId != m_proxyVisionModelId || oldProxyVisionPrompt != m_proxyVisionPrompt,
    };
}

bool ActiveModelState::setApiKey(const QString& key) {
    if (m_apiKey == key) return false;
    m_apiKey = key;
    return true;
}

bool ActiveModelState::setApiEndpoint(const QString& endpoint) {
    if (m_apiEndpoint == endpoint) return false;
    m_apiEndpoint = endpoint;
    return true;
}

bool ActiveModelState::setModel(const QString& model) {
    if (m_model == model) return false;
    m_model = model;
    return true;
}

bool ActiveModelState::setTemperature(double temp) {
    if (m_temperature == temp) return false;
    m_temperature = temp;
    return true;
}

bool ActiveModelState::setProxyVisionModelId(const QString& id) {
    if (m_proxyVisionModelId == id) return false;
    m_proxyVisionModelId = id;
    return true;
}

bool ActiveModelState::setProxyVisionPrompt(const QString& prompt) {
    if (m_proxyVisionPrompt == prompt) return false;
    m_proxyVisionPrompt = prompt;
    return true;
}

bool ActiveModelState::clearProxyVisionModelIdIfMatches(const QString& id) {
    if (m_proxyVisionModelId != id) return false;
    m_proxyVisionModelId.clear();
    return true;
}

bool ActiveModelState::isValidReasoningEffort(const QString& effort) {
    static const QStringList allowed = {
        QString(),                QStringLiteral("none"), QStringLiteral("minimal"), QStringLiteral("low"),
        QStringLiteral("medium"), QStringLiteral("high"), QStringLiteral("xhigh"),
    };
    return allowed.contains(effort);
}

bool ActiveModelState::setReasoningEffort(const QString& effort) {
    if (!isValidReasoningEffort(effort) || m_reasoningEffort == effort) return false;
    m_reasoningEffort = effort;
    return true;
}

bool ActiveModelState::usesResponsesApi() const { return m_apiProtocol == QLatin1String("responses"); }

bool ActiveModelState::deepseekAdapterActive() const {
    return isDeepSeekAdapterActive(m_deepseekAdapter, m_apiEndpoint);
}

bool ActiveModelState::deepseekWebToolsActive() const { return deepseekAdapterActive() && m_capNativeWebTools; }

bool ActiveModelState::deepseekSessionTitleActive() const { return deepseekAdapterActive() && m_capSessionTitle; }

bool ActiveModelState::fileParsingActive() const { return deepseekAdapterActive() && m_capFileParsing; }

bool ActiveModelState::deepseekCitationStrippingActive() const {
    // 只有联网工具/阅读链接的回答才需要剥内联角标；普通模型（含数学、数组内容）行为保持不变。
    return deepseekAdapterActive() && (m_capNativeWebTools || m_capReadUrl);
}

PdfTransport ActiveModelState::pdfTransport() const {
    return selectPdfTransport({
        m_apiEndpoint,
        m_model,
        usesResponsesApi(),
        m_deepseekAdapter,
        m_capFileParsing,
        m_capPdf,
        m_capVision,
    });
}

bool ActiveModelState::capPdf() const { return pdfTransport() != PdfTransport::Unsupported; }

bool ActiveModelState::capAudio() const { return m_capAudio && !deepseekAdapterActive(); }

bool ActiveModelState::capImageGeneration() const { return m_capImageGeneration && !deepseekAdapterActive(); }

bool ActiveModelState::nativeSearchActive() const {
    // DeepSeek 原生联网工具接管上层搜索服务；适配生效时只认模型原生联网工具开关。
    if (deepseekAdapterActive()) return m_capNativeWebTools;
    return usesResponsesApi() && m_nativeWebSearchEnabled;
}

bool ActiveModelState::searchToolAvailable(bool webSearchEnabled, bool webSearchConfigured) const {
    // 厂商搜索接管当前模型的搜索；保留外部服务配置，供切回其他模型时使用。
    return !nativeSearchActive() && m_capToolCall && webSearchEnabled && webSearchConfigured;
}

QString ActiveModelState::sanitizeAnswerText(const QString& text) const {
    if (text.isEmpty() || !deepseekCitationStrippingActive()) return text;
    return stripInlineCitationMarkers(text);
}

ChatRequestOptions ActiveModelState::buildChatRequestOptions(
    bool                 isStreaming,
    bool                 toolsEnabled,
    bool                 nativeSearchEnabled,
    bool                 webSearchEnabled,
    bool                 webSearchConfigured,
    bool                 shellToolEnabled,
    mod::shell::ToolMode shellMode,
    bool                 requestNativeTitle,
    bool                 hasPdf
) const {
    const bool deepseekAdapter = deepseekAdapterActive();
    const bool responses       = usesResponsesApi();
    const bool searchAvailable = searchToolAvailable(webSearchEnabled, webSearchConfigured);
    const bool nativeActive    = nativeSearchActive();

    ChatRequestOptions opts;
    opts.model              = m_model;
    opts.temperature        = m_temperature;
    opts.isStreaming        = isStreaming;
    opts.usesResponsesApi   = responses;
    opts.capReasoning       = m_capReasoning;
    opts.reasoningEffort    = m_reasoningEffort;
    opts.deepseekAdapter    = deepseekAdapter;
    opts.capMetaMarker      = m_capMetaMarker;
    opts.requestNativeTitle = requestNativeTitle;
    opts.hasPdf             = hasPdf;
    opts.toolsEnabled       = toolsEnabled;
    if (!m_extraParams.empty()) {
        const QJsonDocument epDoc = QJsonDocument::fromJson(QByteArray::fromStdString(m_extraParams.dump()));
        if (epDoc.isObject()) opts.extraParams = epDoc.object();
    }
    opts.injectTools = searchAvailable || (toolsEnabled && m_capToolCall && shellToolEnabled)
                    || (!deepseekAdapter && nativeActive && nativeSearchEnabled)
                    || (!deepseekAdapter && responses && m_capImageGeneration)
                    || (deepseekAdapter && (m_capNativeWebTools || m_capReadUrl));
    opts.toolOptions.usesResponsesApi    = responses;
    opts.toolOptions.deepseekAdapter     = deepseekAdapter;
    opts.toolOptions.anthropicEndpoint   = m_apiEndpoint.contains(QStringLiteral("/messages"), Qt::CaseInsensitive);
    opts.toolOptions.capNativeWebTools   = m_capNativeWebTools;
    opts.toolOptions.nativeSearchEnabled = nativeSearchEnabled;
    opts.toolOptions.nativeSearchActive  = nativeActive;
    opts.toolOptions.capReadUrl          = m_capReadUrl;
    opts.toolOptions.capImageGeneration  = m_capImageGeneration;
    opts.toolOptions.searchToolAvailable = searchAvailable;
    opts.toolOptions.toolsEnabled        = toolsEnabled;
    opts.toolOptions.capToolCall         = m_capToolCall;
    opts.toolOptions.shellMode           = shellMode;
    return opts;
}

} // namespace mod::chatbot
