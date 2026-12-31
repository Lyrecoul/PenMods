// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "tweaker/LoggerMonitor.h"

#include "common/Event.h"

#include <QQmlContext>

#include <algorithm>
#include <cctype>
#include <cstdarg>
#include <cstdio>

namespace mod {

namespace {

int logDebugFormatted(const char* format, va_list args) {
    auto& monitor = LoggerMonitor::getInstance();
    auto& log     = monitor.getLogging();
    if (!format || !log || !log->should_log(spdlog::level::debug)) return 0;

    char      buffer[1024];
    const int written = vsnprintf(buffer, sizeof(buffer), format, args);
    if (written <= 0) return written;

    size_t len = std::min<size_t>(static_cast<size_t>(written), sizeof(buffer) - 1);
    while (len > 0 && buffer[len - 1] == '\n') {
        buffer[--len] = '\0';
    }
    if (len > 0 && !monitor.isTagFiltered(std::string_view(buffer, len))) {
        log->debug(std::string_view(buffer, len));
    }
    return written;
}

} // namespace

LoggerMonitor::LoggerMonitor() {

    mCfg = Config::getInstance().read(mClassName);

    mNoUploadUserAction = mCfg.value("no_upload_user_action", false);
    mNoUploadRawScanImg = mCfg.value("no_upload_raw_scan_img", false);
    mNoUploadHttplog    = mCfg.value("no_upload_httplog", false);

    // 读取过滤标签列表
    if (mCfg.contains("filtered_tags") && mCfg["filtered_tags"].is_array()) {
        for (const auto& tag : mCfg["filtered_tags"]) {
            if (tag.is_string()) mFilteredTags.insert(tag.get<std::string>());
        }
    }

    // 为原生日志拦截器启用彩色输出
    mReplacer->set_pattern("[%H:%M:%S.%e] [%n] [%^%l%$] %^%v%$");

    connect(&Event::getInstance(), &Event::beforeUiInitialization, [this](QQuickView& view, QQmlContext* context) {
        context->setContextProperty("loggerMonitor", this);
    });
}

std::shared_ptr<spdlog::logger>& LoggerMonitor::getLogging() { return mReplacer; }

bool LoggerMonitor::getNoUploadUserAction() const { return mNoUploadUserAction; }

bool LoggerMonitor::getNoUploadRawScanImg() const { return mNoUploadRawScanImg; }

bool LoggerMonitor::getNoUploadHttplog() const { return mNoUploadHttplog; }

void LoggerMonitor::setNoUploadUserAction(bool val) {
    if (mNoUploadUserAction != val) {
        mNoUploadUserAction           = val;
        mCfg["no_upload_user_action"] = val;
        WRITE_CFG;
        emit noUploadUserActionChanged();
    }
}

void LoggerMonitor::setNoUploadRawScanImg(bool val) {
    if (mNoUploadRawScanImg != val) {
        mNoUploadRawScanImg            = val;
        mCfg["no_upload_raw_scan_img"] = val;
        WRITE_CFG;
        emit noUploadRawScanImgChanged();
    }
}

void LoggerMonitor::setNoUploadHttplog(bool val) {
    if (mNoUploadHttplog != val) {
        mNoUploadHttplog          = val;
        mCfg["no_upload_httplog"] = val;
        WRITE_CFG;
        emit noUploadHttplogChanged();
    }
}

bool LoggerMonitor::isTagFiltered(std::string_view message) const {
    if (mFilteredTags.empty()) return false;

    // 原始消息格式示例: "[YDownloader] download finished. task 10143..."
    // 或: "[queue] sem_timedwait() timed out"
    // 只需提取第一个 [...] 中的内容作为标签名进行匹配
    auto openBracket = message.find('[');
    if (openBracket == std::string_view::npos) return false;

    auto closeBracket = message.find(']', openBracket);
    if (closeBracket == std::string_view::npos) return false;

    if (closeBracket <= openBracket + 1) return false; // 空括号

    const std::string_view tag = message.substr(openBracket + 1, closeBracket - openBracket - 1);
    return mFilteredTags.find(tag) != mFilteredTags.end();
}

} // namespace mod

// Local Logging

PEN_HOOK(void, runtime_log, int priority, const char* format, ...) {
    (void)priority;
    va_list args;
    va_start(args, format);
    mod::logDebugFormatted(format, args);
    va_end(args);
}

PEN_HOOK(void, DictPen_log, int priority, const char* format, ...) {
    (void)priority;
    va_list args;
    va_start(args, format);
    mod::logDebugFormatted(format, args);
    va_end(args);
}

PEN_HOOK(
    int,
    hal_logger_print,
    uint32      a1,
    const char* fileName,
    void*       a3,
    const char* funcName,
    void*       a5,
    void*       a6,
    const char* format,
    ...
) {
    (void)a1;
    (void)fileName;
    (void)a3;
    (void)funcName;
    (void)a5;
    (void)a6;
    va_list args;
    va_start(args, format);
    mod::logDebugFormatted(format, args);
    va_end(args);
    return 1;
}

PEN_HOOK(int, printf, const char* format, ...) {
    va_list args;
    va_start(args, format);
    const int ret = mod::logDebugFormatted(format, args);
    va_end(args);
    return ret;
}

PEN_HOOK(int, fprintf, FILE* stream, const char* format, ...) {
    va_list args;
    va_start(args, format);
    int ret = 0;
    if (stream == stdout || stream == stderr) {
        ret = mod::logDebugFormatted(format, args);
    } else {
        ret = vfprintf(stream, format, args);
    }
    va_end(args);
    return ret;
}

// User Action

PEN_HOOK(void, _ZN11YLogManager19reportUserActionLogERK7QString, uint64 self, uint64 a2) {
    if (!mod::LoggerMonitor::getInstance().getNoUploadUserAction()) {
        origin(self, a2);
    }
}

PEN_HOOK(void, _ZN11YLogManager19uploadUserActionLogEv, uint64 self) {
    if (!mod::LoggerMonitor::getInstance().getNoUploadUserAction()) {
        origin(self);
    }
}

// Raw Scan Img.

#if PL_BUILD_YDP02X
PEN_HOOK(uint64, _ZN11YLogManager22doUploadUserRawScanImgEb, uint64 self, bool a2) {
    bool rtn = false;
    if (!mod::LoggerMonitor::getInstance().getNoUploadRawScanImg()) {
        rtn = origin(self, a2);
    }
    return rtn;
}

PEN_HOOK(void, _ZN11YLogManager20uploadUserRawScanImgEb, uint64 self, bool a2) {
    if (!mod::LoggerMonitor::getInstance().getNoUploadRawScanImg()) {
        origin(self, a2);
    }
}
#endif

// Http Log

PEN_HOOK(void, _ZN11YLogManager11sendHttpLogERK7QStringS2_, uint64 self, uint64 a2, uint64 a3) {
    if (!mod::LoggerMonitor::getInstance().getNoUploadHttplog()) {
        origin(self, a2, a3);
    }
}