// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include <QRunnable>

#include <type_traits>
#include <utility>

namespace mod::util {

// Do NOT use QRunnable::create(std::function): the system Qt build uses libstdc++
// while PenMods links libc++, so std::function ABI differs across the DSO boundary.
// FunctionRunnable keeps the callable entirely inside mod's own compilation units.
template <typename Function>
class FunctionRunnable final : public QRunnable {
public:
    explicit FunctionRunnable(Function fn) : mFn(std::move(fn)) {}
    void run() override { mFn(); }

private:
    Function mFn;
};

template <typename Function>
inline QRunnable* makeRunnable(Function&& fn) {
    using Task = FunctionRunnable<std::decay_t<Function>>;
    return new Task(std::forward<Function>(fn));
}

} // namespace mod::util
