// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "System.h"

#include "common/Utils.h"

#include <QFile>
#include <QProcess>

#include <dlfcn.h>
#include <sys/mount.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace mod::util {

QFileInfo getModuleFileInfo() {
    Dl_info info;
    if (dladdr((void*)getModuleFileInfo, &info) == 0) return {};
    return QFileInfo(info.dli_fname);
}

QString getStateDirectory() {
#ifdef PL_QEMU
    return getModuleFileInfo().absolutePath();
#else
    return QStringLiteral("/userdata/PenMods");
#endif
}

QString getUpdateDirectory() {
    const auto fromLauncher = qEnvironmentVariable("PENMODS_UPDATE_ROOT");
    return fromLauncher.isEmpty() ? QStringLiteral("/userdisk/PenMods/update-system") : fromLauncher;
}

QFileInfo getApplicationFileInfo() {
    char       path[4096];
    const auto length = readlink("/proc/self/exe", path, sizeof(path) - 1);
    if (length < 0) return {};
    return QFileInfo(QString::fromLocal8Bit(path, static_cast<int>(length)));
}

bool remountRootRw() {
    unsigned long flags = MS_REMOUNT;
    struct statvfs st {};
    if (::statvfs("/", &st) == 0) {
        if (st.f_flag & ST_NOSUID) flags |= MS_NOSUID;
        if (st.f_flag & ST_NODEV) flags |= MS_NODEV;
        if (st.f_flag & ST_NOEXEC) flags |= MS_NOEXEC;
        if (st.f_flag & ST_NOATIME) flags |= MS_NOATIME;
        if (st.f_flag & ST_NODIRATIME) flags |= MS_NODIRATIME;
        if (st.f_flag & ST_RELATIME) flags |= MS_RELATIME;
        if (st.f_flag & ST_SYNCHRONOUS) flags |= MS_SYNCHRONOUS;
    }
    return ::mount(nullptr, "/", nullptr, flags, nullptr) == 0;
}

bool isMountPoint(const QString& path) {
    QFile mountinfo(QStringLiteral("/proc/self/mountinfo"));
    if (!mountinfo.open(QIODevice::ReadOnly)) {
        return false;
    }
    // procfs reports st_size == 0, so QFile::atEnd()/readLine() returns immediately;
    // always readAll() and split('\n').
    const QByteArray target  = path.toUtf8();
    const QByteArray content = mountinfo.readAll();
    for (const QByteArray& line : content.split('\n')) {
        const auto fields = line.split(' ');
        if (fields.size() > 4 && fields[4] == target) {
            return true;
        }
    }
    return false;
}

std::string getPcbaVersion() {
    static const std::string cached = []() {
        std::string value = exec("get_pcba_version");
        while (!value.empty() && (value.back() == '\n' || value.back() == '\r' || value.back() == ' ')) {
            value.pop_back();
        }
        return value;
    }();
    return cached;
}

void rebootSystemAsync() {
    QProcess::startDetached(
        QStringLiteral("/bin/sh"),
        {QStringLiteral("-c"), QStringLiteral("sync; sleep 1; exec reboot")}
    );
}

} // namespace mod::util