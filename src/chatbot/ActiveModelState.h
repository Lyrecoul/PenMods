// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include "chatbot/RequestBuilder.h"
#include "shell/ShellCommandPolicy.h"

#include <QString>

#include <nlohmann/json.hpp>

namespace mod::chatbot {

class ActiveModelState {
public:
    struct ApplyResult {
        bool accountChanged     = false;
        bool proxyVisionChanged = false;
    };

    ActiveModelState();

    ApplyResult applyModelConfig(const nlohmann::json& modelObj);

    bool setApiKey(const QString& key);
    bool setApiEndpoint(const QString& endpoint);
    bool setModel(const QString& model);
    bool setTemperature(double temp);
    bool setProxyVisionModelId(const QString& id);
    bool setProxyVisionPrompt(const QString& prompt);
    bool clearProxyVisionModelIdIfMatches(const QString& id);

    static bool isValidReasoningEffort(const QString& effort);
    bool        setReasoningEffort(const QString& effort);

    const QString&        apiKey() const { return m_apiKey; }
    const QString&        apiEndpoint() const { return m_apiEndpoint; }
    const QString&        model() const { return m_model; }
    const QString&        apiProtocol() const { return m_apiProtocol; }
    double                temperature() const { return m_temperature; }
    const nlohmann::json& extraParams() const { return m_extraParams; }
    int                   maxContextSize() const { return m_maxContextSize; }
    const QString&        reasoningEffort() const { return m_reasoningEffort; }
    const QString&        proxyVisionModelId() const { return m_proxyVisionModelId; }
    const QString&        proxyVisionPrompt() const { return m_proxyVisionPrompt; }

    bool capText() const { return m_capText; }
    bool capVision() const { return m_capVision; }
    bool capToolCall() const { return m_capToolCall; }
    bool capReasoning() const { return m_capReasoning; }

    // Derived capabilities & adapter gating (single source of truth)
    bool         usesResponsesApi() const;
    bool         deepseekAdapterActive() const;
    bool         deepseekWebToolsActive() const;
    bool         deepseekSessionTitleActive() const;
    bool         fileParsingActive() const;
    bool         deepseekCitationStrippingActive() const;
    PdfTransport pdfTransport() const;
    bool         capPdf() const;
    bool         capAudio() const;
    bool         capImageGeneration() const;
    bool         nativeSearchActive() const;
    bool         searchToolAvailable(bool webSearchEnabled, bool webSearchConfigured) const;
    QString      sanitizeAnswerText(const QString& text) const;

    ChatRequestOptions buildChatRequestOptions(
        bool                 isStreaming,
        bool                 toolsEnabled,
        bool                 nativeSearchEnabled,
        bool                 webSearchEnabled,
        bool                 webSearchConfigured,
        bool                 shellToolEnabled,
        mod::shell::ToolMode shellMode,
        bool                 requestNativeTitle,
        bool                 hasPdf
    ) const;

private:
    QString        m_apiKey;
    QString        m_apiEndpoint             = QStringLiteral("https://api.deepseek.com/v1/chat/completions");
    QString        m_model                   = QStringLiteral("deepseek-flash");
    QString        m_apiProtocol             = QStringLiteral("chat_completions");
    double         m_temperature             = 0.7;
    nlohmann::json m_extraParams;
    int            m_maxContextSize          = 0;
    QString        m_reasoningEffort;
    bool           m_nativeWebSearchEnabled  = false;
    QString        m_nativeWebSearchProvider = QStringLiteral("auto");

    bool m_capText            = true;
    bool m_capVision          = false;
    bool m_capPdf             = false;
    bool m_capAudio           = false;
    bool m_capToolCall        = false;
    bool m_capReasoning       = false;
    bool m_capImageGeneration = false;

    bool m_deepseekAdapter   = false;
    bool m_capNativeWebTools = false;
    bool m_capFileParsing    = false;
    bool m_capReadUrl        = false;
    bool m_capSessionTitle   = false;
    bool m_capMetaMarker     = false;

    QString m_proxyVisionModelId;
    QString m_proxyVisionPrompt = QStringLiteral("请详细描述这张图片的内容。如果图片中有文字，请完整转录。");
};

} // namespace mod::chatbot
