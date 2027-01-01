// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "helper/ZramSwap.h"

#include "common/Event.h"
#include "common/Utils.h"
#include "common/util/Runnable.h"
#include "common/util/System.h"
#include "mod/Config.h"

#include <QByteArray>
#include <QFile>
#include <QPointer>
#include <QProcess>
#include <QQmlContext>
#include <QQuickView>
#include <QSaveFile>

#include <sys/swap.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <functional>

namespace mod {

namespace {

constexpr auto kInitPath  = "/etc/init.d/S23PenModsZram";
constexpr auto kDevice    = "/dev/zram0";
constexpr auto kSysfsDir  = "/sys/block/zram0";
constexpr auto kSwapNode  = "/dev/block/by-name/swap";
constexpr auto kSwapExtra = "/dev/mmcblk1p13";

// Linux swapon(2) ABI (include/linux/swap.h): priority lives in the low 15 bits.
constexpr int kSwapFlagPrefer = 0x8000;
constexpr int kSwapPrioMask   = 0x7fff;
constexpr int kZramPriority   = 100; // eMMC swap gets -1 from the kernel

constexpr int kDefaultSizeMb = 192;
constexpr int kMinSizeMb     = 64;
constexpr int kMaxSizeMb     = 512;

bool writeSysfs(const char* name, const QByteArray& value) {
    QFile file(QString::fromLatin1(kSysfsDir) + QLatin1Char('/') + QString::fromLatin1(name));
    return file.open(QIODevice::WriteOnly) && file.write(value) == value.size();
}

bool zramActive() {
    QFile file(QStringLiteral("/proc/swaps"));
    if (!file.open(QIODevice::ReadOnly)) return false;
    const QList<QByteArray> lines = file.readAll().split('\n');
    for (const auto& line : lines) {
        if (line.startsWith(kDevice) && (line.size() == qstrlen(kDevice) || line.at(qstrlen(kDevice)) == ' ')) {
            return true;
        }
    }
    return false;
}

QString swapDevice() {
    if (QFile::exists(QString::fromLatin1(kSwapNode))) return QString::fromLatin1(kSwapNode);
    if (QFile::exists(QString::fromLatin1(kSwapExtra))) return QString::fromLatin1(kSwapExtra);
    return {};
}

/// Bring up the zram swap with priority above the firmware's eMMC swap.
bool bringUpZram(int sizeMb, QString& error) {
    if (!QFile::exists(QString::fromLatin1(kDevice))) {
        error = QStringLiteral("内核未提供 /dev/zram0");
        return false;
    }
    if (zramActive()) return true;

    writeSysfs("reset", "1"); // best effort: clear any stale disksize
    if (!writeSysfs("disksize", QByteArray::number(qint64(sizeMb) * 1024 * 1024))) {
        error = QStringLiteral("无法设置 zram 大小");
        return false;
    }
    const int mk = QProcess::execute(
        QStringLiteral("/bin/sh"),
        {QStringLiteral("-c"), QStringLiteral("mkswap /dev/zram0 >/dev/null 2>&1")}
    );
    if (mk != 0) {
        writeSysfs("reset", "1");
        error = QStringLiteral("mkswap 失败");
        return false;
    }

    if (::swapon(kDevice, kSwapFlagPrefer | (kZramPriority & kSwapPrioMask)) == 0) return true;

    // Fallback for kernels rejecting the prefer flag: add zram with the default
    // negative priority, then re-add the eMMC swap after it so zram ends up higher.
    if (::swapon(kDevice, 0) != 0) {
        error = QString::fromLocal8Bit(std::strerror(errno));
        writeSysfs("reset", "1");
        return false;
    }
    const QString swap = swapDevice();
    if (!swap.isEmpty()) {
        const QByteArray path = QFile::encodeName(swap);
        if (::swapoff(path.constData()) == 0) {
            ::swapon(path.constData(), 0);
        }
    }
    return true;
}

bool takeDownZram(QString& error) {
    if (!QFile::exists(QString::fromLatin1(kDevice))) return true;
    if (zramActive() && ::swapoff(kDevice) != 0) {
        error = QString::fromLocal8Bit(std::strerror(errno));
        return false;
    }
    writeSysfs("reset", "1");
    return true;
}

} // namespace

ZramSwap::ZramSwap() : Logger("ZramSwap") {
    mCfg = Config::getInstance().read(mClassName);
    m_pool.setMaxThreadCount(1);

    connect(&Event::getInstance(), &Event::beforeUiInitialization, [this](QQuickView&, QQmlContext* context) {
        context->setContextProperty("zramSwap", this);
        reconcile();
    });
}

bool ZramSwap::enabled() const {
    const auto it = mCfg.find("enabled");
    return it != mCfg.end() && it->is_boolean() && it->get<bool>();
}

bool ZramSwap::supported() const {
#ifdef PL_QEMU
    return false;
#endif
    return ::geteuid() == 0 && QFile::exists(QString::fromLatin1(kDevice));
}

int ZramSwap::sizeMb() const {
    int value = kDefaultSizeMb;
    const auto it = mCfg.find("size_mb");
    if (it != mCfg.end() && it->is_number_integer()) value = it->get<int>();
    return qBound(kMinSizeMb, value, kMaxSizeMb);
}

QByteArray ZramSwap::initScript(int sizeMb) const {
    const QString script = QStringLiteral(R"SH(#!/bin/sh
# Managed by PenMods: add a zram swap device preferred over the eMMC swap.
case "${1:-start}" in
    start) ;;
    stop) exit 0 ;; # The kernel releases all swap devices on reboot.
    *) exit 1 ;;
esac
[ -e /dev/zram0 ] || exit 0
grep -q '/dev/zram0' /proc/swaps 2>/dev/null && exit 0
swap=/dev/block/by-name/swap
[ -e "$swap" ] || swap=/dev/mmcblk1p13
echo 1 > /sys/block/zram0/reset 2>/dev/null
echo %1 > /sys/block/zram0/disksize 2>/dev/null || exit 0
mkswap /dev/zram0 >/dev/null 2>&1 || exit 0
# S21 enables the eMMC swap while it is still empty. Re-add it after zram so the
# kernel gives zram the higher priority (-1 vs -2).
swapoff "$swap" 2>/dev/null
swapon /dev/zram0 2>/dev/null || { swapon "$swap" 2>/dev/null; exit 0; }
swapon "$swap" 2>/dev/null
exit 0
)SH").arg(qint64(sizeMb) * 1024 * 1024);
    return script.toUtf8();
}

bool ZramSwap::installInitScript() {
    const QString    path   = QString::fromLatin1(kInitPath);
    const QByteArray script = initScript(sizeMb());
    QFile            current(path);
    if (current.open(QIODevice::ReadOnly) && current.readAll() == script) return true;
    current.close();

    auto writeScript = [&]() {
        QSaveFile file(path);
        return file.open(QIODevice::WriteOnly) && file.write(script) == script.size()
            && file.setPermissions(
                QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner | QFile::ReadGroup | QFile::ExeGroup
                | QFile::ReadOther | QFile::ExeOther
            )
            && file.commit();
    };
    if (!writeScript()) {
        // Some firmware mounts the rootfs read-only.
        util::remountRootRw();
        if (!writeScript()) {
            error("Cannot install {}", kInitPath);
            return false;
        }
    }
    info("Installed early-boot zram swap script");
    return true;
}

bool ZramSwap::removeInitScript() {
    const QString path = QString::fromLatin1(kInitPath);
    if (!QFile::exists(path)) return true;
    if (!QFile::remove(path)) {
        util::remountRootRw();
        if (!QFile::remove(path)) {
            error("Cannot remove {}", kInitPath);
            return false;
        }
    }
    info("Removed early-boot zram swap script");
    return true;
}

void ZramSwap::setEnabled(bool value) {
    if (!supported()) {
        warn("zram swap is not supported on this device");
        emit stateChanged();
        return;
    }
    if (value == enabled()) return;

    if (value) {
        if (!installInitScript()) {
            emit stateChanged();
            showToast("ZRAM 开机脚本写入失败", "#E9900C");
            return;
        }
        mCfg["enabled"] = true;
        WRITE_CFG;
    } else {
        if (!removeInitScript()) {
            emit stateChanged();
            showToast("ZRAM 开机脚本删除失败", "#E9900C");
            return;
        }
        mCfg["enabled"] = false;
        WRITE_CFG;
    }
    emit stateChanged();
    scheduleApply(value, true);
}

void ZramSwap::reconcile() {
#ifdef PL_QEMU
    return;
#endif
    if (!supported()) return;

    if (enabled()) {
        if (!installInitScript()) return; // keep the preference; retried next start
        if (!zramActive()) scheduleApply(true, false);
    } else if (QFile::exists(QString::fromLatin1(kInitPath))) {
        // A fresh install with the default off must not swapoff a device
        // already configured by the firmware or a separate boot script.
        if (!removeInitScript()) return;
        if (zramActive()) scheduleApply(false, false);
    }
}

ZramSwap::~ZramSwap() { m_pool.waitForDone(); }

void ZramSwap::scheduleApply(bool enable, bool rollback) {
    // Serialized on a one-thread pool; a newer request supersedes older rollbacks.
    const quint64       seq        = ++m_requestSeq;
    const int           wantedSize = sizeMb();
    QPointer<ZramSwap>  self(this);
    m_pool.start(util::makeRunnable([self, enable, rollback, seq, wantedSize]() {
        QString    error;
        const bool ok = enable ? bringUpZram(wantedSize, error) : takeDownZram(error);
        if (!self) return;
        QMetaObject::invokeMethod(
            self.data(),
            [self, enable, rollback, seq, ok, error, wantedSize]() {
                if (!self) return;
                if (ok) {
                    if (enable) self->info("zram swap enabled ({} MB logical)", wantedSize);
                    else self->info("zram swap disabled");
                    if (seq == self->m_requestSeq) emit self->stateChanged();
                    return;
                }
                self->warn("zram {} failed: {}", enable ? "enable" : "disable", error.toStdString());
                if (!rollback || seq != self->m_requestSeq) return;

                // Put the persisted preference back to what is still in effect.
                self->mCfg["enabled"] = !enable;
                auto& mCfg            = self->mCfg;
                auto& mClassName      = self->mClassName;
                WRITE_CFG;
                if (enable) {
                    self->removeInitScript();
                } else {
                    self->installInitScript();
                }
                emit self->stateChanged();
                showToast(QStringLiteral("ZRAM 切换失败：%1").arg(error).toStdString(), "#E9900C");
            },
            Qt::QueuedConnection
        );
    }));
}

} // namespace mod
