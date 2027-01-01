// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

class QString;

#include <QColor>

namespace mod {

std::string exec(const char* cmd);
std::string exec(const QString& cmd);

double dec(double d, uint16 n);

constexpr uint32 H(const char* str) noexcept {
    uint32 hash = 5381;
    while (*str) {
        hash = (hash * 33u) ^ static_cast<unsigned char>(*str++);
    }
    return hash;
}

std::string readFile(const char*);

std::string readFileNoLast(const char*);

void showToast(const std::string& content, const QColor& theme = "#1A1B1F");

bool judgeIsLegalFileName(const QString& filename);

QString generateUUID();

/// 模糊匹配歌词文件名：计算两个歌名（不含扩展名）的相似度，返回 0.0 ~ 1.0
double fuzzyLrcMatch(const QString& songName, const QString& lrcName);

} // namespace mod
