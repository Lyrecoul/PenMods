// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include <string>

#include <nlohmann/json.hpp>

namespace mod::chatbot {

class PromptCatalog {
public:
    struct UpsertResult {
        bool        ok       = false;
        bool        updated  = false;
        std::string promptId;
    };

    struct RemoveResult {
        bool        ok            = false;
        bool        activeChanged = false;
        std::string newActiveContent;
    };

    struct SelectResult {
        bool        ok = false;
        std::string activeContent;
    };

    PromptCatalog();

    // Returns true when a default prompt was created and should be persisted by the caller.
    bool initFromAiConfig(const nlohmann::json& aiCfg, const std::string& defaultContent);
    void writeToAiConfig(nlohmann::json& aiCfg) const;

    bool        findActiveContent(std::string* outContent) const;
    std::string promptsJson() const;
    std::string activePromptJson() const;

    UpsertResult upsertPromptJson(const std::string& payload);
    RemoveResult removePrompt(const std::string& id);
    SelectResult setActivePrompt(const std::string& id);

private:
    nlohmann::json m_data;
};

} // namespace mod::chatbot
