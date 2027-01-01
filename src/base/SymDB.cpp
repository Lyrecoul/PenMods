// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "base/SymDB.h"

#include "common/Utils.h"
#include "common/service/Logger.h"
#include "common/util/System.h"

#include <elfio/elfio.hpp>

#include <dobby.h>

#include <cstring>
#include <mutex>
#include <string>

static_assert(sizeof(void*) == sizeof(uint64), "error");

using namespace ELFIO;

namespace mod {

namespace {

constexpr uint64 fnv1a64(std::string_view sv) noexcept {
    uint64 hash = 14695981039346656037ULL;
    for (unsigned char c : sv) {
        hash ^= c;
        hash *= 1099511628211ULL;
    }
    return hash;
}

} // namespace

SymDB::SymDB() : Logger("SymDB") {

    elfio app;
    if (!app.load(util::getApplicationFileInfo().absoluteFilePath().toStdString(), true)) {
        error("Unable to load image! (CANNOT_OPEN)");
        return;
    }

    section* symtab = nullptr;
    for (auto& sec : app.sections) {
        if (sec->get_name() == ".symtab") {
            symtab = sec.get();
            break;
        }
    }
    if (!symtab) {
        error("Unable to load symbols from image! (SYMTAB_STRIPPED)");
        return;
    }

    const auto linkIdx = symtab->get_link();
    if (linkIdx >= app.sections.size()) {
        error("Invalid .symtab link index!");
        return;
    }
    section*    strtab    = app.sections[linkIdx];
    const char* symData   = symtab->get_data();
    const char* strData   = strtab ? strtab->get_data() : nullptr;
    const auto  symBytes  = symtab->get_size();
    const auto  strBytes  = strtab ? strtab->get_size() : 0;
    const auto  entrySize = symtab->get_entry_size();
    if (!symData || !strData || entrySize < sizeof(Elf64_Sym)) {
        error("Unable to read .symtab / .strtab data!");
        return;
    }

    const size_t symCount = static_cast<size_t>(symBytes / entrySize);
    mDatabase.reserve(static_cast<int>(symCount / 2 + 64));

    for (size_t i = 0; i < symCount; ++i) {
        const auto* sym = reinterpret_cast<const Elf64_Sym*>(symData + i * entrySize);
        if (!sym->st_value || sym->st_name >= strBytes) continue;
        const char*            rawName = strData + sym->st_name;
        const size_t           maxLen  = static_cast<size_t>(strBytes - sym->st_name);
        const size_t           nameLen = strnlen(rawName, maxLen);
        const std::string_view name(rawName, nameLen);
        if (name.empty() || name.starts_with("$") || name.starts_with(".")
            || name.starts_with("_ZNS")    // template
            || name.starts_with("_ZT")     // typeinfo
            || name.starts_with("_ZSt")    // standard library
            || name.starts_with("_ZGV")) { // guard variable
            continue;
        }
        mDatabase.insert(fnv1a64(name), sym->st_value);
    }
    info("{} symbols loaded.", count());
}

void* SymDB::query(std::string_view name) {
    const uint64 hash = fnv1a64(name);
    {
        std::shared_lock<std::shared_mutex> lock(mMutex);
        const auto                          it = mDatabase.constFind(hash);
        if (it != mDatabase.constEnd()) {
            return reinterpret_cast<void*>(it.value());
        }
    }

    const std::string owned(name);
    void*             ret = DobbySymbolResolver(nullptr, owned.c_str());
    if (!ret) {
        warn("{} not found in memory.", owned);
    } else {
        std::unique_lock<std::shared_mutex> lock(mMutex);
        mDatabase.insert(hash, reinterpret_cast<uint64>(ret));
    }
    return ret;
}

size_t SymDB::count() const {
    std::shared_lock<std::shared_mutex> lock(mMutex);
    return static_cast<size_t>(mDatabase.size());
}

} // namespace mod
