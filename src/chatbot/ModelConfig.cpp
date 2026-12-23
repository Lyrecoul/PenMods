// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "chatbot/ModelConfig.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <set>

namespace mod::chatbot {

const char* const kDefaultProxyVisionPrompt = "请详细描述这张图片的内容。如果图片中有文字，请完整转录。";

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

std::string trimCopy(std::string value) {
    const auto notSpace = [](unsigned char c) { return !std::isspace(c); };
    value.erase(value.begin(), std::find_if(value.begin(), value.end(), notSpace));
    value.erase(std::find_if(value.rbegin(), value.rend(), notSpace).base(), value.end());
    return value;
}

} // namespace

bool isValidReasoningEffort(const std::string& effort) {
    static const std::set<std::string> allowed = {"none", "minimal", "low", "medium", "high", "xhigh"};
    return allowed.find(effort) != allowed.end();
}

bool isValidWebSearchProvider(const std::string& provider) {
    static const std::set<std::string> allowed = {"auto", "openai", "xai", "compatible"};
    return allowed.find(provider) != allowed.end();
}

double clampTemperature(double value) {
    if (!std::isfinite(value)) return 0.7;
    return std::max(0.0, std::min(2.0, value));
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

json defaultCapabilities() {
    return json{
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
}

json normalizeCapabilities(const json& raw) {
    json caps = json::object();
    if (raw.is_object()) {
        caps = raw;
    } else if (raw.is_array()) {
        for (const auto& item : raw) {
            if (item.is_string()) caps[item.get<std::string>()] = true;
        }
    }
    json capOut;
    const json defaults = defaultCapabilities();
    for (auto it = defaults.begin(); it != defaults.end(); ++it) {
        capOut[it.key()] = readBool(caps, it.key().c_str(), it.value().get<bool>());
    }
    // 未知能力字段原样保留（前向兼容）
    for (auto it = caps.begin(); it != caps.end(); ++it) {
        if (!capOut.contains(it.key())) capOut[it.key()] = it.value();
    }
    return capOut;
}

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
    model["capabilities"]            = defaultCapabilities();
    model["extraParams"]             = json::object();
    model["proxyVisionModelId"]      = "";
    model["proxyVisionPrompt"]       = "";
    return model;
}

bool parseExtraParams(const json& raw, json& out, std::string& error) {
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

json normalizeModel(const json& raw, const std::string& fallbackId, std::string& warning) {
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

    out["temperature"]    = clampTemperature(readDouble(raw, "temperature", 0.7));
    out["maxContextSize"] = std::max(0, readInt(raw, "maxContextSize", 0));

    std::string effort = readString(raw, "reasoningEffort", "");
    if (!isValidReasoningEffort(effort)) effort.clear();
    out["reasoningEffort"] = effort;

    // nativeWebSearch：新键优先，旧键名兼容
    bool webSearchEnabled = readBool(raw, "nativeWebSearchEnabled", false);
    if (!containsKey(raw, "nativeWebSearchEnabled") && containsKey(raw, "webSearchEnabled"))
        webSearchEnabled = readBool(raw, "webSearchEnabled", false);
    out["nativeWebSearchEnabled"] = webSearchEnabled;

    std::string webSearchProvider = readString(raw, "nativeWebSearchProvider", "");
    if (!isValidWebSearchProvider(webSearchProvider)) {
        const std::string legacy = readString(raw, "webSearchProvider", "");
        webSearchProvider        = isValidWebSearchProvider(legacy) ? legacy : "auto";
    }
    out["nativeWebSearchProvider"] = webSearchProvider;
    out["deepseekAdapter"]         = readBool(raw, "deepseekAdapter", false);

    out["capabilities"] = normalizeCapabilities(containsKey(raw, "capabilities") ? raw["capabilities"] : json());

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

void normalizeModelsData(json& modelsData, std::map<std::string, std::string>& warnings) {
    warnings.clear();
    if (!modelsData.is_object()) modelsData = json::object();
    if (!modelsData.contains("models") || !modelsData["models"].is_array()) modelsData["models"] = json::array();

    json                  normalized = json::array();
    std::set<std::string> usedIds;
    int                   index = 0;
    for (const auto& raw : modelsData["models"]) {
        ++index;
        if (!raw.is_object()) continue;
        std::string       warning;
        json              model  = normalizeModel(raw, "model-" + std::to_string(index), warning);
        std::string       id     = readString(model, "id", "model-" + std::to_string(index));
        const std::string base   = id;
        int               suffix = 2;
        while (usedIds.find(id) != usedIds.end()) id = base + "-" + std::to_string(suffix++);
        model["id"] = id;
        usedIds.insert(id);
        if (!warning.empty()) warnings[id] = warning;
        normalized.push_back(model);
    }
    modelsData["models"] = normalized;

    std::string activeId = readString(modelsData, "activeModelId", "");
    bool        found    = false;
    if (!activeId.empty()) {
        for (const auto& model : normalized) {
            if (readString(model, "id", "") == activeId) found = true;
        }
    }
    if (!found) activeId = normalized.empty() ? "" : readString(normalized[0], "id", "");
    modelsData["activeModelId"] = activeId;
}

} // namespace mod::chatbot
