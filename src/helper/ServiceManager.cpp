// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "ServiceManager.h"

#include "common/Event.h"
#include "common/Utils.h"

#include <QDir>
#include <QFile>
#include <QProcess>
#include <QQmlContext>
#include <QRandomGenerator>
#include <QSaveFile>
#include <QTimer>

#include <fcntl.h>
#include <sys/mount.h>
#include <unistd.h>

namespace mod {

namespace {

bool isProcessRunningByComm(const QByteArray& name) {
    QDir proc(QStringLiteral("/proc"));
    for (const auto& entry : proc.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        bool ok = false;
        entry.toInt(&ok);
        if (!ok) continue;
        QFile comm(QStringLiteral("/proc/%1/comm").arg(entry));
        if (!comm.open(QIODevice::ReadOnly)) continue;
        if (comm.readAll().trimmed() == name) return true;
    }
    return false;
}

} // namespace

ServiceManager::ServiceManager() {

    mCfg = Config::getInstance().read(mClassName);

    mAdbAutoRun          = mCfg["adb_autorun"];
    mSkipAdbVerification = mCfg["adb_skip_verification"];
    mSshAutoRun          = mCfg["ssh_autorun"];

    connect(&Event::getInstance(), &Event::uiCompleted, this, &ServiceManager::onUiCompleted);
    connect(&Event::getInstance(), &Event::beforeUiInitialization, [this](QQuickView& view, QQmlContext* context) {
        context->setContextProperty("serviceManager", this);
    });
}

void ServiceManager::onUiCompleted() {
    if (!getAdbStatus() && getAdbAutoRun()) {
        startAdb(true);
    }
    if (!getSshStatus() && getSshAutoRun()) {
        startSsh(true);
    }
    if (getSkipAdbVerification()) {
        _passAdbVerification();
    }
}

bool ServiceManager::getAdbStatus() const {
    return readFileNoLast("/tmp/.usb_config").find("usb_adb_en") != std::string::npos;
}

bool ServiceManager::getSshStatus() const { return isProcessRunningByComm(QByteArrayLiteral("sshd")); }

bool ServiceManager::startAdb(bool dontShowToast) {
    PEN_CALL(uint64, "adb_onoff", char)(1);
    if (!dontShowToast) {
        showToast("ADB服务已启用");
    }
    emit adbStatusChanged();
    return true;
}
bool ServiceManager::stopAdb(bool dontShowToast) {
    PEN_CALL(uint64, "adb_onoff", char)(0);
    if (!dontShowToast) {
        showToast("ADB服务已停用");
    }
    emit adbStatusChanged();
    return true;
}

bool ServiceManager::startSsh(bool dontShowToast) {
    QProcess::startDetached(QStringLiteral("sshd_sevice"), {QStringLiteral("start")});
    if (!dontShowToast) {
        showToast("SSH服务已启用");
    }
    QTimer::singleShot(300, this, &ServiceManager::sshStatusChanged);
    emit sshStatusChanged();
    return true;
}

bool ServiceManager::stopSsh(bool dontShowToast) {
    QProcess::startDetached(QStringLiteral("sshd_sevice"), {QStringLiteral("stop")});
    if (!dontShowToast) {
        showToast("SSH服务已停用");
    }
    QTimer::singleShot(300, this, &ServiceManager::sshStatusChanged);
    emit sshStatusChanged();
    return true;
}

bool ServiceManager::getAdbAutoRun() const { return mAdbAutoRun; }

bool ServiceManager::getSshAutoRun() const { return mSshAutoRun; }

bool ServiceManager::getSkipAdbVerification() const { return mSkipAdbVerification; }

void ServiceManager::setSkipAdbVerification(bool val) {
    if (mSkipAdbVerification != val) {
        mSkipAdbVerification          = val;
        mCfg["adb_skip_verification"] = val;
        if (val) {
            _passAdbVerification();
        }
        WRITE_CFG;
        emit skipAdbVerificationChanged();
    }
}

void ServiceManager::setAdbAutoRun(bool val) {
    if (mAdbAutoRun != val) {
        mAdbAutoRun         = val;
        mCfg["adb_autorun"] = val;
        WRITE_CFG;
        emit adbAutoRunChanged();
    }
}

void ServiceManager::setSshAutoRun(bool val) {
    if (mSshAutoRun != val) {
        mSshAutoRun         = val;
        mCfg["ssh_autorun"] = val;
        WRITE_CFG;
        emit sshAutoRunChanged();
    }
}

bool ServiceManager::setSshRootPasswd(const QString& val) {
    try {
        QFile shadow(QStringLiteral("/etc/shadow"));
        if (!shadow.open(QIODevice::ReadOnly | QIODevice::Text)) {
            showToast("无法打开影子文件", "#E9900C");
            return false;
        }
        const QFile::Permissions origPerms = shadow.permissions();
        QString                  tmp;
        bool                     isModified = false;
        while (!shadow.atEnd()) {
            auto line = QString::fromUtf8(shadow.readLine());
            auto data = line.split(':');
            if (data.length() < 2 || data[0] != "root" || isModified) {
                tmp.append(line);
            } else {
                const auto       salt      = _getRandomString(6);
                const QByteArray passBytes = val.toLocal8Bit();
                const QByteArray saltBytes = QStringLiteral("$1$%1$").arg(QString::fromStdString(salt)).toUtf8();
                char*            crypted   = crypt(passBytes.constData(), saltBytes.constData());
                if (!crypted || crypted[0] == '*') {
                    showToast("无法加密密码", "#E9900C");
                    return false;
                }
                data[1] = QString::fromUtf8(crypted);
                tmp.append(data.join(':'));
                isModified = true;
            }
        }
        shadow.close();
        if (!isModified) {
            showToast("Root账户找不到", "#E9900C");
            return false;
        }

        const QByteArray payload = tmp.toUtf8();
        auto             writeShadow = [&]() -> bool {
            QSaveFile out(QStringLiteral("/etc/shadow"));
            if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
            out.setPermissions(origPerms);
            if (out.write(payload) != payload.size()) {
                out.cancelWriting();
                return false;
            }
            return out.commit();
        };
        if (!writeShadow()) {
            ::mount(nullptr, "/", nullptr, MS_REMOUNT, nullptr);
            if (!writeShadow()) {
                showToast("无法写入影子文件", "#E9900C");
                return false;
            }
        }
        showToast("密码重设成功");
        return true;
    } catch (...) {
        showToast("未知错误", "#E9900C");
        return false;
    }
}

void ServiceManager::_passAdbVerification() {
    const int fd = ::open("/tmp/.adb_auth_verified", O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
    if (fd >= 0) ::close(fd);
}

std::string ServiceManager::_getRandomString(uint32 length) {
    auto*       generator = QRandomGenerator::global();
    const char* sigs      = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";
    std::string ret;
    for (uint32 i = 0; i < length; i++) {
        ret += sigs[generator->bounded(26 * 2)];
    }
    return ret;
}

} // namespace mod
