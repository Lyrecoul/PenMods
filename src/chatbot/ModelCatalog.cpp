// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "chatbot/ModelCatalog.h"

#include "chatbot/ModelConfig.h"

#include <string>

namespace mod::chatbot {

namespace {

using json = nlohmann::json;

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

} // namespace

ActiveModelConfig parseActiveModelConfig(const json& modelObj) {
    std::string warning;
    const json  norm = normalizeModel(modelObj, "", warning);

    ActiveModelConfig cfg;
    cfg.endpoint                = readString(norm, "endpoint", "");
    cfg.apiKey                  = readString(norm, "apiKey", "");
    cfg.modelId                 = readString(norm, "modelId", "");
    cfg.apiProtocol             = readString(norm, "apiProtocol", "chat_completions");
    cfg.temperature             = readDouble(norm, "temperature", 0.7);
    cfg.extraParams             = norm.value("extraParams", json::object());
    cfg.maxContextSize          = readInt(norm, "maxContextSize", 0);
    cfg.reasoningEffort         = readString(norm, "reasoningEffort", "");
    cfg.nativeWebSearchEnabled  = readBool(norm, "nativeWebSearchEnabled", false);
    cfg.nativeWebSearchProvider = readString(norm, "nativeWebSearchProvider", "auto");
    cfg.deepseekAdapter         = readBool(norm, "deepseekAdapter", false);
    cfg.proxyVisionModelId      = readString(norm, "proxyVisionModelId", "");
    cfg.proxyVisionPrompt       = readString(norm, "proxyVisionPrompt", kDefaultProxyVisionPrompt);

    const json cap         = norm.value("capabilities", defaultCapabilities());
    cfg.capText            = readBool(cap, "text", true);
    cfg.capVision          = readBool(cap, "vision", false);
    cfg.capAudio           = readBool(cap, "audio", false);
    cfg.capToolCall        = readBool(cap, "toolCall", false);
    cfg.capReasoning       = readBool(cap, "reasoning", false);
    cfg.capImageGeneration = readBool(cap, "imageGeneration", false);
    cfg.capPdf             = readBool(cap, "pdf", false);
    cfg.capNativeWebTools  = readBool(cap, "nativeWebTools", false);
    cfg.capFileParsing     = readBool(cap, "fileParsing", false);
    cfg.capReadUrl         = readBool(cap, "readUrl", false);
    cfg.capSessionTitle    = readBool(cap, "sessionTitle", false);
    cfg.capMetaMarker      = readBool(cap, "metaMarker", false);
    return cfg;
}

bool ModelCatalog::initFromAiConfig(
    const json&                         aiCfg,
    const DefaultModelSeed&             seed,
    std::map<std::string, std::string>* warningsOut
) {
    m_warnings.clear();
    m_data = json::object();

    const bool hasModels =
        aiCfg.is_object() && aiCfg.contains("models") && aiCfg["models"].is_array() && !aiCfg["models"].empty();
    if (hasModels) {
        m_data["models"]        = aiCfg["models"];
        m_data["activeModelId"] = readString(aiCfg, "activeModelId", "");
    } else {
        json defaultModel                 = emptyModelTemplate();
        defaultModel["id"]                = seed.id;
        defaultModel["name"]              = "DeepSeek V4.1 Flash";
        defaultModel["provider"]          = "DeepSeek";
        defaultModel["endpoint"]          = seed.endpoint;
        defaultModel["apiKey"]            = seed.apiKey;
        defaultModel["modelId"]           = seed.modelId;
        defaultModel["temperature"]       = seed.temperature;
        defaultModel["proxyVisionPrompt"] = kDefaultProxyVisionPrompt;
        m_data["models"]                  = json::array({defaultModel});
        m_data["activeModelId"]           = seed.id;
    }

    normalizeModelsData(m_data, m_warnings);
    if (warningsOut) *warningsOut = m_warnings;
    return !hasModels;
}

void ModelCatalog::writeToAiConfig(json& aiCfg) const {
    if (!aiCfg.is_object()) aiCfg = json::object();
    aiCfg["models"]        = m_data.value("models", json::array());
    aiCfg["activeModelId"] = readString(m_data, "activeModelId", "");
}

std::string ModelCatalog::activeModelId() const { return readString(m_data, "activeModelId", ""); }

const json* ModelCatalog::findModel(const std::string& id) const {
    if (id.empty() || !m_data.contains("models") || !m_data["models"].is_array()) return nullptr;
    for (const auto& model : m_data["models"]) {
        if (model.is_object() && readString(model, "id", "") == id) return &model;
    }
    return nullptr;
}

const json* ModelCatalog::activeModel() const { return findModel(activeModelId()); }

std::string ModelCatalog::modelsJson() const {
    const std::string activeId = activeModelId();
    json              out      = json::object();
    json              list     = json::array();
    for (const auto& model : m_data.value("models", json::array())) {
        json copy = model;
        copy.erase("apiKey");
        copy["apiKeySet"] = !readString(model, "apiKey", "").empty();
        copy["isActive"]  = readString(model, "id", "") == activeId;
        list.push_back(std::move(copy));
    }
    out["models"]        = list;
    out["activeModelId"] = activeId;
    return out.dump(2);
}

std::string ModelCatalog::modelSummariesJson() const {
    const std::string activeId = activeModelId();
    const json        models   = m_data.value("models", json::array());
    json              out      = json::object();
    json              list     = json::array();
    for (const auto& model : models) {
        const std::string id            = readString(model, "id", "");
        json              capabilities  = json::object();
        const json        cap           = model.value("capabilities", json::object());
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
        list.push_back(json{
            {"id",              id                                           },
            {"name",            readString(model, "name", id)                },
            {"provider",        readString(model, "provider", "")            },
            {"modelId",         readString(model, "modelId", "")             },
            {"endpoint",        readString(model, "endpoint", "")            },
            {"apiProtocol",     readString(model, "apiProtocol", "chat_completions")},
            {"deepseekAdapter", readBool(model, "deepseekAdapter", false)    },
            {"apiKeySet",       !readString(model, "apiKey", "").empty()     },
            {"isActive",        id == activeId                               },
            {"hasWarning",      m_warnings.find(id) != m_warnings.end()      },
            {"capabilities",    capabilities                                 },
        });
    }
    out["models"]        = list;
    out["activeModelId"] = activeId;
    return out.dump();
}

std::string ModelCatalog::modelDetailJson(const std::string& modelId) const {
    json detail;
    if (modelId.empty()) {
        detail = emptyModelTemplate();
    } else {
        const json* found = findModel(modelId);
        if (found) {
            detail = *found;
        } else {
            detail            = emptyModelTemplate();
            detail["id"]      = modelId;
            detail["name"]    = modelId;
            detail["missing"] = true;
        }
    }

    const std::string id = readString(detail, "id", "");
    detail["isNew"]      = modelId.empty();
    detail["isActive"]   = !modelId.empty() && !detail.value("missing", false) && id == activeModelId();
    detail["apiKeySet"]  = !readString(detail, "apiKey", "").empty();
    detail.erase("apiKey");
    if (!modelId.empty()) {
        const auto it = m_warnings.find(modelId);
        if (it != m_warnings.end()) detail["normalizeWarning"] = it->second;
    }
    return detail.dump(2);
}

std::string ModelCatalog::activeModelJson() const {
    const json* model = activeModel();
    if (!model) return "{}";
    json result = *model;
    result.erase("apiKey");
    result["apiKeySet"] = !readString(*model, "apiKey", "").empty();
    result["isActive"]  = true;
    return result.dump(2);
}

ModelCatalog::UpsertResult ModelCatalog::upsertModelJson(const std::string& payload) {
    m_lastError.clear();
    UpsertResult result;

    if (static_cast<int>(payload.size()) > kModelJsonMaxBytes) {
        m_lastError  = "模型配置过大（上限 32 KiB）";
        result.error = m_lastError;
        return result;
    }
    const json raw = json::parse(payload, nullptr, false);
    if (raw.is_discarded() || !raw.is_object()) {
        m_lastError  = "模型配置格式错误";
        result.error = m_lastError;
        return result;
    }

    auto& models = m_data["models"];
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
    if (containsKey(raw, "deepseekAdapter")) merged["deepseekAdapter"] = readBool(raw, "deepseekAdapter", false);
    if (containsKey(raw, "capabilities")) {
        json caps = raw["capabilities"];
        if (updating && caps.is_object()) {
            const json oldCaps = existing->value("capabilities", json::object());
            for (const char* key : {"pdf", "fileParsing", "nativeWebTools", "readUrl", "sessionTitle", "metaMarker"}) {
                if (!caps.contains(key)) caps[key] = readBool(oldCaps, key, false);
            }
        }
        merged["capabilities"] = std::move(caps);
    }
    if (containsKey(raw, "apiKey")) {
        const std::string key = readString(raw, "apiKey", "");
        if (!key.empty() || !updating) merged["apiKey"] = key;
    }
    if (readBool(raw, "clearApiKey", false)) merged["apiKey"] = "";

    if (containsKey(raw, "extraParams")) {
        json        extraParams;
        std::string extraParamsError;
        if (!parseExtraParams(raw["extraParams"], extraParams, extraParamsError)) {
            m_lastError  = extraParamsError;
            result.error = m_lastError;
            return result;
        }
        merged["extraParams"] = extraParams;
    }

    std::string       warning;
    const json        normalized = normalizeModel(merged, readString(merged, "id", "model"), warning);
    const std::string modelId    = readString(normalized, "id", "");
    if (readString(normalized, "name", "").empty()) {
        m_lastError  = "模型名称不能为空";
        result.error = m_lastError;
        return result;
    }
    if (readString(normalized, "endpoint", "").empty()) {
        m_lastError  = "接口地址不能为空";
        result.error = m_lastError;
        return result;
    }
    if (readString(normalized, "modelId", "").empty()) {
        m_lastError  = "模型 ID 不能为空";
        result.error = m_lastError;
        return result;
    }

    if (warning.empty()) m_warnings.erase(modelId);
    else m_warnings[modelId] = warning;

    if (updating) *existing = normalized;
    else models.push_back(normalized);

    result.ok             = true;
    result.updated        = updating;
    result.activeAffected = updating && activeModelId() == modelId;
    result.modelId        = modelId;
    return result;
}

ModelCatalog::RemoveResult ModelCatalog::removeModel(const std::string& id) {
    m_lastError.clear();
    RemoveResult result;

    auto& models = m_data["models"];
    if (!models.is_array()) {
        m_lastError  = "模型列表不可用";
        result.error = m_lastError;
        return result;
    }
    for (auto it = models.begin(); it != models.end(); ++it) {
        if (!it->is_object() || readString(*it, "id", "") != id) continue;

        models.erase(it);
        m_warnings.erase(id);
        if (activeModelId() == id) {
            const std::string nextId = models.empty() ? "" : readString(models[0], "id", "");
            m_data["activeModelId"]  = nextId;
            result.activeChanged     = true;
            result.hasNextActive     = !models.empty();
        }
        for (auto& model : models) {
            if (model.is_object() && readString(model, "proxyVisionModelId", "") == id) {
                model["proxyVisionModelId"]  = "";
                result.clearedProxyVisionRef = true;
            }
        }
        result.ok = true;
        return result;
    }
    m_lastError  = "未找到要删除的模型";
    result.error = m_lastError;
    return result;
}

bool ModelCatalog::setActiveModel(const std::string& id) {
    m_lastError.clear();
    if (!m_data.contains("models") || !m_data["models"].is_array()) {
        m_lastError = "未找到要切换的模型";
        return false;
    }
    for (const auto& model : m_data["models"]) {
        if (!model.is_object() || readString(model, "id", "") != id) continue;
        m_data["activeModelId"] = id;
        return true;
    }
    m_lastError = "未找到要切换的模型";
    return false;
}

bool ModelCatalog::setActiveReasoningEffort(const std::string& effort) {
    if (!m_data.contains("models") || !m_data["models"].is_array()) return false;
    const std::string activeId = activeModelId();
    for (auto& model : m_data["models"]) {
        if (!model.is_object() || readString(model, "id", "") != activeId) continue;
        model["reasoningEffort"] = effort;
        return true;
    }
    return false;
}

} // namespace mod::chatbot
