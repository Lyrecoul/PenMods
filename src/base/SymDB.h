// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include "common/service/Logger.h"
#include "common/service/Singleton.h"

#include <QHash>

#include <shared_mutex>
#include <string_view>

namespace mod {

class SymDB : public Singleton<SymDB>, private Logger {
public:
    size_t count() const;

    void* query(std::string_view name);

private:
    friend Singleton<SymDB>;
    explicit SymDB();

    mutable std::shared_mutex mMutex;
    QHash<uint64, uint64>     mDatabase;
};

} // namespace mod
