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

constexpr int kModelExtraParamsMaxBytes = 4096;
extern const char* const kDefaultProxyVisionPrompt;

// Pure validation / normalization helpers shared by model template creation,
// config loading, saving, and applying the active model in ChatBot.
bool           isValidReasoningEffort(const std::string& effort);
bool           isValidWebSearchProvider(const std::string& provider);
double         clampTemperature(double value);
std::string    slugifyModelId(const std::string& source);
nlohmann::json defaultCapabilities();
nlohmann::json normalizeCapabilities(const nlohmann::json& raw);
nlohmann::json emptyModelTemplate();
bool           parseExtraParams(const nlohmann::json& raw, nlohmann::json& out, std::string& error);
nlohmann::json normalizeModel(const nlohmann::json& raw, const std::string& fallbackId, std::string& warning);
void           normalizeModelsData(nlohmann::json& modelsData, std::map<std::string, std::string>& warnings);

} // namespace mod::chatbot
