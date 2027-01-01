// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include "common/service/Logger.h"

#include <nlohmann/json.hpp>

#include <shared_mutex>

using json = nlohmann::json;

namespace mod {

class Config : public Singleton<Config>, private Logger {
public:
    json read(const std::string& name);

    bool write(const std::string& name, json content, bool saveImmediately = true);

    bool reload() { return _load(); }

    bool sanitize();

private:
    friend Singleton<Config>;
    explicit Config();

    json mData;
    json mDefaults;
    mutable std::shared_mutex mMutex;

    bool _save();
    bool _saveLocked();

    bool _load();
    bool _loadLocked();

    bool _update(json&);

    bool _fill_missing_defaults(json& target, const json& defaults);

    bool _upgrade_legacy_ai_defaults(json& data);
    bool _upgrade_scan_behavior(json& data);

    void _strip_unknown_keys(json& target, const json& reference);
};

} // namespace mod

#define WRITE_CFG Config::getInstance().write(mClassName, mCfg)

#define UPDATE_CFG(item, value)                                                                                        \
    mCfg[item] = value;                                                                                                \
    WRITE_CFG
