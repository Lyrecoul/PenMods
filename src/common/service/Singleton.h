// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include <memory>

namespace mod {

template <typename T>
class Singleton {
public:
    static inline T& getInstance() {
        // C++11 thread-safe Meyers singleton; intentionally leaked to avoid
        // QObject destruction after QCoreApplication teardown.
        static T* instance = new T();
        return *instance;
    }

    static inline void createInstance() { getInstance(); }

    Singleton(const Singleton&)            = delete;
    Singleton& operator=(const Singleton&) = delete;

    Singleton(const Singleton&&)             = delete;
    Singleton&& operator=(const Singleton&&) = delete;

protected:
    explicit Singleton() = default;
    virtual ~Singleton() = default;
};

} // namespace mod
