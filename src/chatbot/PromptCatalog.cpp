// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "chatbot/PromptCatalog.h"

namespace mod::chatbot {

using json = nlohmann::json;

namespace {

std::string jsonStringField(const json& obj, const char* key) {
    const auto it = obj.find(key);
    if (it == obj.end() || !it->is_string()) return {};
    return it->get<std::string>();
}

} // namespace

PromptCatalog::PromptCatalog() : m_data{{"prompts", json::array()}, {"activePromptId", ""}} {}

bool PromptCatalog::initFromAiConfig(const json& aiCfg, const std::string& defaultContent) {
    if (aiCfg.is_object() && aiCfg.contains("prompts") && aiCfg["prompts"].is_array() && !aiCfg["prompts"].empty()) {
        m_data["prompts"]        = aiCfg["prompts"];
        m_data["activePromptId"] = aiCfg.value("activePromptId", "");
        return false;
    }

    json defaultPrompt;
    defaultPrompt["id"]      = "default";
    defaultPrompt["name"]    = "通用助手";
    defaultPrompt["content"] = defaultContent;
    m_data["prompts"]        = json::array({defaultPrompt});
    m_data["activePromptId"] = "default";
    return true;
}

void PromptCatalog::writeToAiConfig(json& aiCfg) const {
    if (!aiCfg.is_object()) aiCfg = json::object();
    aiCfg["prompts"]        = m_data["prompts"];
    aiCfg["activePromptId"] = m_data.value("activePromptId", "");
}

bool PromptCatalog::findActiveContent(std::string* outContent) const {
    if (!m_data.contains("activePromptId") || !m_data["activePromptId"].is_string()) return false;
    if (!m_data.contains("prompts") || !m_data["prompts"].is_array()) return false;
    const std::string activeId = m_data["activePromptId"].get<std::string>();
    for (const auto& prompt : m_data["prompts"]) {
        if (prompt.is_object() && prompt.contains("id") && prompt["id"] == activeId) {
            if (outContent) *outContent = prompt.value("content", "");
            return true;
        }
    }
    return false;
}

std::string PromptCatalog::promptsJson() const { return m_data.dump(2); }

std::string PromptCatalog::activePromptJson() const {
    const std::string activeId = m_data.value("activePromptId", "");
    for (const auto& p : m_data["prompts"]) {
        if (p.is_object() && p.contains("id") && p["id"] == activeId) {
            json result        = p;
            result["isActive"] = true;
            return result.dump(2);
        }
    }
    return "{}";
}

PromptCatalog::UpsertResult PromptCatalog::upsertPromptJson(const std::string& payload) {
    UpsertResult result;
    const json   input = json::parse(payload, nullptr, false);
    if (input.is_discarded() || !input.is_object()) return result;

    const std::string id      = jsonStringField(input, "id");
    const std::string name    = jsonStringField(input, "name");
    const std::string content = jsonStringField(input, "content");
    if (id.empty() || name.empty()) return result;

    json newPrompt;
    newPrompt["id"]      = id;
    newPrompt["name"]    = name;
    newPrompt["content"] = content;

    result.promptId = id;
    result.ok       = true;
    for (auto& p : m_data["prompts"]) {
        if (p.is_object() && p.contains("id") && p["id"] == id) {
            p              = newPrompt;
            result.updated = true;
            return result;
        }
    }
    m_data["prompts"].push_back(newPrompt);
    return result;
}

PromptCatalog::RemoveResult PromptCatalog::removePrompt(const std::string& id) {
    RemoveResult result;
    auto&        prompts = m_data["prompts"];
    for (auto it = prompts.begin(); it != prompts.end(); ++it) {
        if (it->is_object() && it->contains("id") && (*it)["id"] == id) {
            prompts.erase(it);
            result.ok = true;
            if (m_data["activePromptId"] == id && !prompts.empty()) {
                m_data["activePromptId"] = prompts[0]["id"];
                result.activeChanged     = true;
                result.newActiveContent  = prompts[0].value("content", "");
            }
            return result;
        }
    }
    return result;
}

PromptCatalog::SelectResult PromptCatalog::setActivePrompt(const std::string& id) {
    SelectResult result;
    for (const auto& p : m_data["prompts"]) {
        if (p.is_object() && p.contains("id") && p["id"] == id) {
            m_data["activePromptId"] = id;
            result.ok                = true;
            result.activeContent     = p.value("content", "");
            return result;
        }
    }
    return result;
}

} // namespace mod::chatbot
