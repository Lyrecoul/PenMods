// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "tweaker/VpuUnlock.h"

#include "common/Event.h"
#include "common/Utils.h"
#include "common/util/System.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMetaObject>
#include <QPointer>
#include <QQmlContext>
#include <QRunnable>
#include <QSaveFile>

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace mod {

namespace {

constexpr auto BOOT_DIR      = "/userdisk/PenMods";
constexpr auto STOCK_IMAGE   = "/userdisk/PenMods/boot_stock.img";
constexpr auto STOCK_META    = "/userdisk/PenMods/boot_stock.meta";
constexpr auto PATCHED_IMAGE = "/userdisk/PenMods/boot_vpu.img";
constexpr int  IO_CHUNK_SIZE = 64 * 1024;

constexpr auto DT_VPU_NODE   = "/proc/device-tree/vpu_combo";
constexpr auto DT_VPU_STATUS = "/proc/device-tree/vpu_combo/status";

constexpr quint32 FDT_BEGIN_NODE = 0x1;
constexpr quint32 FDT_END_NODE   = 0x2;
constexpr quint32 FDT_PROP       = 0x3;
constexpr quint32 FDT_NOP        = 0x4;
constexpr quint32 FDT_END        = 0x9;

class VpuTask : public QRunnable {
public:
    explicit VpuTask(std::function<void()> fn) : mFn(std::move(fn)) {}
    void run() override { mFn(); }

private:
    std::function<void()> mFn;
};

/// 大端读取（FDT 全部是大端）
quint32 readBe32(const QByteArray& data, qsizetype offset) {
    const int at = static_cast<int>(offset);
    return (static_cast<quint32>(static_cast<quint8>(data.at(at))) << 24)
         | (static_cast<quint32>(static_cast<quint8>(data.at(at + 1))) << 16)
         | (static_cast<quint32>(static_cast<quint8>(data.at(at + 2))) << 8)
         | static_cast<quint32>(static_cast<quint8>(data.at(at + 3)));
}

/// FDT 里所有值都按 4 字节对齐
qsizetype alignUp(qsizetype value) { return (value + 3) & ~static_cast<qsizetype>(3); }

qsizetype findMagic(const QByteArray& data, qsizetype from) {
    if (from < 0 || from + 4 > data.size()) return -1;
    const char* found = static_cast<const char*>(memmem(data.constData() + from, data.size() - from, "\xd0\x0d\xfe\xed", 4));
    return found ? found - data.constData() : -1;
}

bool computeFileMd5AndSize(const QString& path, QByteArray& outMd5, qint64& outSize) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return false;
    QCryptographicHash hash(QCryptographicHash::Md5);
    qint64             total = 0;
    char               buf[IO_CHUNK_SIZE];
    for (;;) {
        const qint64 n = f.read(buf, sizeof(buf));
        if (n < 0) return false;
        if (n == 0) break;
        hash.addData(buf, static_cast<int>(n));
        total += n;
    }
    outMd5  = hash.result().toHex();
    outSize = total;
    return true;
}

bool writeStockMeta(const QString& partition, const QByteArray& md5Hex, qint64 size) {
    QSaveFile meta(STOCK_META);
    if (!meta.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
    const QByteArray payload = partition.toUtf8() + ' ' + md5Hex + ' ' + QByteArray::number(size) + '\n';
    if (meta.write(payload) != payload.size()) {
        meta.cancelWriting();
        return false;
    }
    return meta.commit();
}

bool stockBackupValid(const QString& partition) {
    if (!QFile::exists(STOCK_IMAGE)) return false;
    QFile meta(STOCK_META);
    if (!meta.open(QIODevice::ReadOnly)) return false;
    const QList<QByteArray> parts = meta.readAll().trimmed().split(' ');
    if (parts.size() != 3) return false;
    if (QString::fromUtf8(parts[0]) != partition) return false;
    bool         ok           = false;
    const qint64 expectedSize = parts[2].toLongLong(&ok);
    if (!ok || expectedSize < 1024 * 1024) return false;
    QByteArray actualMd5;
    qint64     actualSize = 0;
    return computeFileMd5AndSize(STOCK_IMAGE, actualMd5, actualSize) && actualSize == expectedSize
        && actualMd5 == parts[1];
}

/**
 * 就地改写单个 FDT 里的 vpu_combo/status。
 *
 * 原值通常是 "disabled\0"（9 字节，尾部补齐到 12），也可能被写成拼错的 "okey\0"；
 * 这里只把属性值前 5 个字节写成 "okay\0"、其余字节清零，**不修改 length 字段**，
 * 避免破坏 4 字节对齐及后续 token 偏移。
 */
int patchOneDtb(QByteArray& image, qsizetype base, quint32& outTotalSize) {
    const quint64 imgSize = static_cast<quint64>(image.size());
    const quint64 ubase   = static_cast<quint64>(base);
    if (ubase + 40 > imgSize) return -1;

    const quint32 totalSize   = readBe32(image, base + 4);
    const quint32 offStruct   = readBe32(image, base + 8);
    const quint32 offStrings  = readBe32(image, base + 12);
    const quint32 sizeStrings = readBe32(image, base + 32);
    const quint32 sizeStruct  = readBe32(image, base + 36);
    if (totalSize < 40 || ubase + totalSize > imgSize) return -1;
    if (static_cast<quint64>(offStruct) + sizeStruct > totalSize) return -1;
    if (static_cast<quint64>(offStrings) + sizeStrings > totalSize) return -1;
    outTotalSize = totalSize;

    const qsizetype structOff  = base + offStruct;
    const qsizetype structEnd  = structOff + sizeStruct;
    const qsizetype stringsOff = base + offStrings;
    const qsizetype stringsEnd = stringsOff + sizeStrings;

    int       patched  = 0;
    int       vpuDepth = -1; // 进入 vpu_combo 节点时的深度（-1 表示不在该节点里）
    int       depth    = 0;
    qsizetype cursor   = structOff;

    while (cursor + 4 <= structEnd) {
        const quint32 token = readBe32(image, cursor);
        cursor += 4;

        if (token == FDT_BEGIN_NODE) {
            qsizetype end = image.indexOf('\0', cursor);
            if (end < 0 || end >= structEnd) return -1;
            const QByteArray name = image.mid(cursor, end - cursor);
            depth += 1;
            if (vpuDepth < 0 && name == "vpu_combo") vpuDepth = depth;
            cursor = alignUp(end + 1);
        } else if (token == FDT_END_NODE) {
            if (depth == vpuDepth) vpuDepth = -1;
            depth -= 1;
        } else if (token == FDT_PROP) {
            if (cursor + 8 > structEnd) return -1;
            const quint32   length   = readBe32(image, cursor);
            const quint32   nameOff  = readBe32(image, cursor + 4);
            const qsizetype valueOff = cursor + 8;
            if (static_cast<quint64>(valueOff) + length > static_cast<quint64>(structEnd)) return -1;

            // 只匹配 vpu_combo 本节点的属性，避免误改子节点 status。
            if (vpuDepth >= 0 && depth == vpuDepth) {
                if (static_cast<quint64>(stringsOff) + nameOff >= static_cast<quint64>(stringsEnd)) return -1;
                qsizetype nameEnd = image.indexOf('\0', stringsOff + nameOff);
                if (nameEnd < 0 || nameEnd >= stringsEnd) return -1;
                const QByteArray propName = image.mid(stringsOff + nameOff, nameEnd - stringsOff - nameOff);

                if (propName == "status") {
                    QByteArray value = image.mid(valueOff, length);
                    const int  nul   = value.indexOf('\0');
                    if (nul >= 0) value.truncate(nul);
                    // 只认内核 of_device_is_available() 认可的 "okay"/"ok"；
                    // "okey"（拼写错）也要当成未启用，否则会出现"看起来打了补丁其实没有"
                    if (value != "okay" && value != "ok") {
                        // 只改值、**不动长度字段**：FDT 里属性值的 4 字节补齐长度取决于 length，
                        // 把 9 改成 5 会让后续 token 的起始位置前移 4 字节、整个 blob 就坏了。
                        // 保留 length=9、值写成 "okay\0\0\0\0"，字符串仍以第一个 NUL 结束，
                        // of_device_is_available() 的 strcmp 一样成立，而且镜像结构完全不变。
                        if (length < 5) return -1;
                        image.replace(valueOff, 5, QByteArray("okay\0", 5));
                        for (qsizetype i = 5; i < static_cast<qsizetype>(length); ++i) {
                            image[static_cast<int>(valueOff + i)] = '\0';
                        }
                        patched += 1;
                    }
                }
            }
            cursor = alignUp(valueOff + static_cast<qsizetype>(length));
        } else if (token == FDT_NOP) {
            continue;
        } else if (token == FDT_END) {
            break;
        } else {
            return -1;
        }
    }
    return patched;
}

} // namespace

VpuUnlock::VpuUnlock() : Logger("VpuUnlock") {
    mPool.setMaxThreadCount(1);
    connect(&Event::getInstance(), &Event::beforeUiInitialization, [this](QQuickView& view, QQmlContext* context) {
        context->setContextProperty("vpuUnlock", this);
    });
}

VpuUnlock::~VpuUnlock() { mPool.waitForDone(); }

bool VpuUnlock::enabled() const {
    QFile status(DT_VPU_STATUS);
    if (!status.open(QIODevice::ReadOnly)) return false;
    QByteArray value = status.readAll();
    const int  nul   = value.indexOf('\0');
    if (nul >= 0) value.truncate(nul);
    return value == "okay" || value == "ok";
}

bool VpuUnlock::supported() {
    if (geteuid() != 0) return false;
    if (!QFile::exists(DT_VPU_NODE)) return false; // 该机型设备树没有这个节点，补丁没有意义
    const QString partition = bootPartition();
    if (partition.isEmpty()) return false;
    QFileInfo info(partition);
    if (!info.exists() || !info.isWritable()) return false;
    return QDir().mkpath(BOOT_DIR);
}

QString VpuUnlock::bootPartition() const {
    // A/B 设备按 slot_suffix 选 boot_a / boot_b，非 A/B 设备退化成 boot
    QFile cmdline("/proc/cmdline");
    if (cmdline.open(QIODevice::ReadOnly)) {
        const QString  line = QString::fromLatin1(cmdline.readAll());
        const QString  slot = line.section("androidboot.slot_suffix=", 1).section(' ', 0, 0).trimmed();
        if (!slot.isEmpty()) {
            const QString byName = "/dev/block/by-name/boot" + slot;
            if (QFile::exists(byName)) return byName;
        }
    }
    if (QFile::exists("/dev/block/by-name/boot")) return "/dev/block/by-name/boot";
    return "/dev/block/by-name/boot_a";
}

void VpuUnlock::setEnabled(bool value) {
    if (!supported()) {
        fail("VPU 解锁不可用：需要 root、可写的 boot 分区和 vpu_combo 节点");
        return;
    }
    if (value == enabled()) return;
    bool expected = false;
    if (!mBusy.compare_exchange_strong(expected, true)) {
        fail("VPU 操作正在进行中，请稍候");
        return;
    }

    const QString         partition = bootPartition();
    QPointer<VpuUnlock>   self(this);
    mPool.start(new VpuTask([self, this, value, partition]() {
        QString error;
        bool    ok = false;

        if (value) {
            if (!backupFactoryImage(partition, error)) {
                ok = false;
            } else if (!makePatchedImage(error)) {
                error = "生成 VPU 补丁镜像失败：" + error;
            } else if (!flashImage(partition, PATCHED_IMAGE, error)) {
                QString ignored;
                flashImage(partition, STOCK_IMAGE, ignored);
                error = "刷入 VPU 补丁失败，已恢复出厂 boot：" + error;
            } else {
                info("VPU unlock applied; rebooting to take effect.");
                ok = true;
            }
        } else {
            if (!QFile::exists(STOCK_IMAGE)) {
                error = "缺少出厂 boot 备份，无法恢复";
            } else if (!flashImage(partition, STOCK_IMAGE, error)) {
                error = "恢复出厂 boot 失败：" + error;
            } else {
                info("VPU unlock removed; rebooting to take effect.");
                ok = true;
            }
        }

        mBusy.store(false);
        if (!self) return;
        QMetaObject::invokeMethod(
            self,
            [self, ok, error]() {
                if (!self) return;
                if (!ok) {
                    self->fail(error);
                    return;
                }
                emit self->stateChanged();
                self->rebootSystem();
            },
            Qt::QueuedConnection
        );
    }));
}

/// 把当前 boot 分区内容原子存成出厂镜像（校验 slot + size + md5）
bool VpuUnlock::backupFactoryImage(const QString& partition, QString& error) const {
    if (stockBackupValid(partition)) return true;

    QFile source(partition);
    if (!source.open(QIODevice::ReadOnly)) {
        error = QString("备份出厂 boot 失败：无法读取 %1").arg(partition);
        return false;
    }

    QSaveFile target(STOCK_IMAGE);
    if (!target.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        error = QString("备份出厂 boot 失败：无法写入 %1").arg(STOCK_IMAGE);
        return false;
    }

    QCryptographicHash hash(QCryptographicHash::Md5);
    qint64             total = 0;
    char               buf[IO_CHUNK_SIZE];
    for (;;) {
        const qint64 n = source.read(buf, sizeof(buf));
        if (n < 0) {
            target.cancelWriting();
            error = QString("备份出厂 boot 失败：读取 %1 出错").arg(partition);
            return false;
        }
        if (n == 0) break;
        if (target.write(buf, n) != n) {
            target.cancelWriting();
            error = QString("备份出厂 boot 失败：写入 %1 出错").arg(STOCK_IMAGE);
            return false;
        }
        hash.addData(buf, static_cast<int>(n));
        total += n;
    }
    source.close();

    if (total < 1024 * 1024) {
        target.cancelWriting();
        error = "备份出厂 boot 失败：读到的镜像过小";
        return false;
    }
    if (!target.commit()) {
        error = QString("备份出厂 boot 失败：提交 %1 出错").arg(STOCK_IMAGE);
        return false;
    }
    const QByteArray md5Hex = hash.result().toHex();
    if (!writeStockMeta(partition, md5Hex, total)) {
        spdlog::warn("VpuUnlock: Failed to write stock boot backup metadata: {}", STOCK_META);
    }
    spdlog::info("VpuUnlock: Backed up factory boot image to {} ({} bytes)", STOCK_IMAGE, total);
    return true;
}

bool VpuUnlock::makePatchedImage(QString& error) const {
    QFile source(STOCK_IMAGE);
    if (!source.open(QIODevice::ReadOnly)) {
        error = QString("无法读取 %1").arg(STOCK_IMAGE);
        return false;
    }
    QByteArray image = source.readAll();
    source.close();

    const int patched = patchDtbs(image);
    if (patched < 0) {
        error = "boot 镜像里的设备树布局无法识别";
        return false;
    }
    if (patched == 0) {
        error = "没有找到可改写的 vpu_combo/status（可能已经打过补丁）";
        return false;
    }

    QSaveFile target(PATCHED_IMAGE);
    if (!target.open(QIODevice::WriteOnly | QIODevice::Truncate) || target.write(image) != image.size()
        || !target.commit()) {
        error = QString("无法写入 %1").arg(PATCHED_IMAGE);
        return false;
    }

    // 复核：原地再扫一遍补丁后的内容，应当已经没有需要改的节点（无需再读一份全量副本）
    if (patchDtbs(image) != 0) {
        QFile::remove(PATCHED_IMAGE);
        error = "补丁镜像复核失败（仍有未改写的节点）";
        return false;
    }

    spdlog::info("VpuUnlock: Patched {} device tree status propert{} in {} ({} bytes)",
         patched, patched == 1 ? "y" : "ies", PATCHED_IMAGE, image.size());
    return true;
}

int VpuUnlock::patchDtbs(QByteArray& image) {
    int patched = 0;
    for (qsizetype off = 0;;) {
        off = findMagic(image, off);
        if (off < 0) break;
        quint32   totalSize = 0;
        const int result    = patchOneDtb(image, off, totalSize);
        if (result < 0) {
            // Skip coincidental 0xD00DFEED bytes in kernel/ramdisk.
            off += 4;
            continue;
        }
        patched += result;
        off += static_cast<qsizetype>(totalSize);
    }
    return patched;
}

bool VpuUnlock::flashImage(const QString& partition, const QString& image, QString& error) const {
    const QByteArray imgPath  = image.toLocal8Bit();
    const QByteArray partPath = partition.toLocal8Bit();

    const int srcFd = ::open(imgPath.constData(), O_RDONLY | O_CLOEXEC);
    if (srcFd < 0) {
        error = QString("无法读取 %1").arg(image);
        return false;
    }
    const int dstFd = ::open(partPath.constData(), O_RDWR | O_CLOEXEC);
    if (dstFd < 0) {
        ::close(srcFd);
        error = QString("无法打开 %1 写入").arg(partition);
        return false;
    }

    QCryptographicHash srcHash(QCryptographicHash::Md5);
    qint64             writtenTotal = 0;
    char               buf[IO_CHUNK_SIZE];
    for (;;) {
        const ssize_t n = ::read(srcFd, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            ::close(srcFd);
            ::close(dstFd);
            error = "读取待刷入镜像失败";
            return false;
        }
        if (n == 0) break;

        ssize_t sent = 0;
        while (sent < n) {
            const ssize_t w = ::write(dstFd, buf + sent, static_cast<size_t>(n - sent));
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) {
                ::close(srcFd);
                ::close(dstFd);
                error = QString("写入 boot 分区失败: %1").arg(QString::fromLocal8Bit(std::strerror(errno)));
                return false;
            }
            sent += w;
        }
        srcHash.addData(buf, static_cast<int>(n));
        writtenTotal += n;
    }
    ::close(srcFd);

    if (writtenTotal <= 0) {
        ::close(dstFd);
        error = "镜像为空";
        return false;
    }

    if (::fsync(dstFd) != 0) {
        ::close(dstFd);
        error = "同步 boot 分区失败";
        return false;
    }

    // Drop kernel page cache so readback actually reads from eMMC.
    if (::ioctl(dstFd, BLKFLSBUF, 0) != 0) {
        spdlog::warn("VpuUnlock: BLKFLSBUF failed on {}: {}", partition.toStdString(), std::strerror(errno));
    }
    if (::lseek(dstFd, 0, SEEK_SET) != 0) {
        ::close(dstFd);
        error = "回读定位 boot 分区失败";
        return false;
    }

    QCryptographicHash readHash(QCryptographicHash::Md5);
    qint64             readTotal = 0;
    while (readTotal < writtenTotal) {
        const size_t  want = static_cast<size_t>(std::min<qint64>(sizeof(buf), writtenTotal - readTotal));
        const ssize_t n    = ::read(dstFd, buf, want);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            ::close(dstFd);
            error = "回读 boot 分区失败";
            return false;
        }
        readHash.addData(buf, static_cast<int>(n));
        readTotal += n;
    }
    ::close(dstFd);

    if (readTotal != writtenTotal) {
        error = "回读长度不一致";
        return false;
    }
    if (readHash.result() != srcHash.result()) {
        error = "回读校验不一致";
        return false;
    }
    return true;
}

void VpuUnlock::fail(const QString& message) {
    warn("{}", message.toStdString());
    showToast(message.toStdString(), "#E9900C");
    emit stateChanged();
}

void VpuUnlock::rebootSystem() {
    // 设备树只在启动时解析，所以只能重启整机；reboot 会杀掉本进程，
    // 因此放到后台子 shell 里延迟一秒执行，先让 UI 与日志收尾。
    util::rebootSystemAsync();
}

} // namespace mod
