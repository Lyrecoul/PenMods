// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include <QFileInfo>
#include <QString>

#include <string>

namespace mod::util {

extern QFileInfo getModuleFileInfo();

extern QFileInfo getApplicationFileInfo();

// Mutable data must stay outside immutable update generations.
QString getStateDirectory();
QString getUpdateDirectory();

// Shared low-overhead system helpers (zero-fork where possible).
bool        remountRootRw();
bool        isMountPoint(const QString& path);
std::string getPcbaVersion();
void        rebootSystemAsync();

} // namespace mod::util
