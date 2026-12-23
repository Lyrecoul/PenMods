// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include <map>
#include <string>

#include <nlohmann/json.hpp>

namespace mod::chatbot {

constexpr int kModelJsonMaxBytes = 32 * 1024;

struct ActiveModelConfig {
    std::string    endpoint;
    std::string    apiKey;
    std::string    modelId;
    std::string    apiProtocol             = "chat_completions";
    double         temperature             = 0.7;
    nlohmann::json extraParams             = nlohmann::json::object();
    int            maxContextSize          = 0;
    std::string    reasoningEffort;
    bool           nativeWebSearchEnabled  = false;
    std::string    nativeWebSearchProvider = "auto";
    bool           deepseekAdapter         = false;
    std::string    proxyVisionModelId;
    std::string    proxyVisionPrompt;

    bool capText            = true;
    bool capVision          = false;
    bool capAudio           = false;
    bool capToolCall        = false;
    bool capReasoning       = false;
    bool capImageGeneration = false;
    bool capPdf             = false;
    bool capNativeWebTools  = false;
    bool capFileParsing     = false;
    bool capReadUrl         = false;
    bool capSessionTitle    = false;
    bool capMetaMarker      = false;
};

ActiveModelConfig parseActiveModelConfig(const nlohmann::json& modelObj);

class ModelCatalog {
public:
    struct DefaultModelSeed {
        std::string id;
        std::string endpoint;
        std::string apiKey;
        std::string modelId;
        double      temperature = 0.7;
    };

    struct UpsertResult {
        bool        ok             = false;
        bool        updated        = false;
        bool        activeAffected = false;
        std::string modelId;
        std::string error;
    };

    struct RemoveResult {
        bool        ok                    = false;
        bool        activeChanged         = false;
        bool        hasNextActive         = false;
        bool        clearedProxyVisionRef = false;
        std::string error;
    };

    // Returns true when a default model was created and should be persisted by the caller.
    bool initFromAiConfig(
        const nlohmann::json&               aiCfg,
        const DefaultModelSeed&             seed,
        std::map<std::string, std::string>* warningsOut = nullptr
    );
    void writeToAiConfig(nlohmann::json& aiCfg) const;

    std::string           activeModelId() const;
    const nlohmann::json* findModel(const std::string& id) const;
    const nlohmann::json* activeModel() const;

    // Redacted JSON views (never include full apiKey).
    std::string modelsJson() const;
    std::string modelSummariesJson() const;
    std::string modelDetailJson(const std::string& modelId) const;
    std::string activeModelJson() const;

    UpsertResult upsertModelJson(const std::string& payload);
    RemoveResult removeModel(const std::string& id);
    bool         setActiveModel(const std::string& id);
    bool         setActiveReasoningEffort(const std::string& effort);

    const std::string&                        lastError() const { return m_lastError; }
    void                                      clearLastError() { m_lastError.clear(); }
    const std::map<std::string, std::string>& warnings() const { return m_warnings; }

private:
    nlohmann::json                     m_data     = nlohmann::json::object();
    std::map<std::string, std::string> m_warnings;
    std::string                        m_lastError;
};

} // namespace mod::chatbot
