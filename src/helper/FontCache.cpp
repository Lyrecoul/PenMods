// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "helper/FontCache.h"

#include "common/Event.h"
#include "common/Utils.h"
#include "common/util/System.h"

#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QList>
#include <QProcess>
#include <QQmlContext>
#include <QQuickView>
#include <QStringList>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <sys/stat.h>

#include <unistd.h>

namespace mod {

namespace {

// fonts.conf 里唯一的 <dir>；真字体在 /usr/lib/fonts（见 AGENTS.md 的 MathJax 一节）。
constexpr auto kFontDir       = "/usr/share/fonts";
constexpr auto kFontDirSource = "/usr/lib/fonts";
constexpr auto kCacheDir      = "/var/cache/fontconfig";
constexpr auto kFontsConfDir  = "/etc/fonts";
constexpr auto kFontsConfFile = "/etc/fonts/fonts.conf";

// /var 是 tmpfs，每次开机清空；缓存以只读副本的形式落在持久化状态目录里，下次开机直接拷回去。
// 名字和 /var/cache/fontconfig 保持一致，方便对照。
constexpr auto kBackupSubdir = "fontconfig";

// fontconfig 的 cache 文件：<hash8>-<machine>.cache-<格式版本>。空目录写出来的缓存只有几百字节，
// 真扫到字体是几百 KB，所以用 1 KiB 当门槛，再校验文件头，避免把上次中断留下的残片当成"已就绪"。
constexpr qint64        kMinCacheSize  = 1024;
constexpr unsigned char kCacheMagic[4] = {0x04, 0xFC, 0x02, 0xFC};

bool hasFontSuffix(const QString& name) {
    static const QStringList kSuffixes{
        QStringLiteral(".ttf"),
        QStringLiteral(".ttc"),
        QStringLiteral(".otf"),
        QStringLiteral(".otc"),
        QStringLiteral(".pfa"),
        QStringLiteral(".pfb"),
        QStringLiteral(".pcf"),
        QStringLiteral(".pcf.gz"),
        QStringLiteral(".bdf"),
        QStringLiteral(".woff"),
        QStringLiteral(".woff2"),
    };
    const auto lower = name.toLower();
    return std::any_of(kSuffixes.cbegin(), kSuffixes.cend(), [&lower](const QString& s) { return lower.endsWith(s); });
}

// /usr/share/fonts 现在能不能用：必须解析成一个装着字体文件的目录。悬空软链、空目录、指向别处都算不能用。
// 只看 QFileInfo::exists() 分辨不出"目录在、里面没字体"，而字体服务靠的正是内容。
bool fontDirLooksUsable() {
    const QFileInfo info(QString::fromLatin1(kFontDir));
    if (!info.exists() || !info.isDir()) {
        return false;
    }
    const QDir dir(QString::fromLatin1(kFontDir));
    for (const auto& name : dir.entryList(QDir::Files | QDir::NoDotAndDotDot)) {
        if (hasFontSuffix(name)) {
            return true;
        }
    }
    return false;
}

// fc-cache 会写到哪个目录：编译进去的是 /var/cache/fontconfig（设备上 fc-cache -v 只 clean 这一个），
// 另两个只是 $HOME 未设时 fc-cache 会退回到的位置，列上是为了不误判成"没有缓存"而白扫 40 秒。
QStringList cacheDirCandidates() {
    QStringList dirs{QString::fromLatin1(kCacheDir)};
    const auto  xdg = qEnvironmentVariable("XDG_CACHE_HOME");
    if (!xdg.isEmpty()) {
        dirs << xdg + QStringLiteral("/fontconfig");
    }
    const auto home = qEnvironmentVariable("HOME");
    dirs << (home.isEmpty() ? QStringLiteral("/.cache/fontconfig") : home + QStringLiteral("/.cache/fontconfig"));
    return dirs;
}

// 缓存是只读副本，放持久化的状态目录；每次重启 /var 清空后从这里拷回。
QString backupCacheDir() { return util::getStateDirectory() + QLatin1Char('/') + QLatin1String(kBackupSubdir); }

bool looksLikeCacheFile(const QString& path) {
    const QFileInfo info(path);
    if (!info.isFile() || info.size() < kMinCacheSize) {
        return false;
    }
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return false;
    }
    const auto head = file.read(4);
    return head.size() == 4 && std::memcmp(head.constData(), kCacheMagic, sizeof(kCacheMagic)) == 0;
}

qint64 newestCacheMTimeIn(const QString& dirPath) {
    qint64     newest = 0;
    const QDir dir(dirPath);
    for (const auto& name : dir.entryList(QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot)) {
        if (!name.contains(QStringLiteral(".cache-"))) {
            continue;
        }
        const auto path = dir.filePath(name);
        if (!looksLikeCacheFile(path)) {
            continue;
        }
        newest = std::max(newest, QFileInfo(path).lastModified().toMSecsSinceEpoch());
    }
    return newest;
}

// 现有缓存的最新时间戳（0 = 一份都没有）。
qint64 newestCacheMTime() {
    qint64 newest = 0;
    for (const auto& dirPath : cacheDirCandidates()) {
        newest = std::max(newest, newestCacheMTimeIn(dirPath));
    }
    return newest;
}

// 影响 fontconfig 缓存内容的所有输入里最新的时间戳：字体目录 + 字体配置。
// 只比字体目录的话，fonts.conf 改过之后旧缓存会被当成"仍然新鲜"而跳过重建。
qint64 newestFontInputMTime() {
    qint64 newest = 0;
    for (const auto& path : {kFontDir, kFontsConfDir, kFontsConfFile}) {
        const QFileInfo info(QString::fromLatin1(path));
        if (info.exists()) {
            newest = std::max(newest, info.lastModified().toMSecsSinceEpoch());
        }
    }
    return newest;
}

// 拷贝时间戳（POSIX futimens 保留文件系统允许的最高精度）。
// 注意 /userdata 的 ext4 只有秒级时间戳，/var 的 tmpfs 有纳秒级：跨这两个目录比较 mtime 时
// 不能要求毫秒级相等（备份上的 mtime 会被截到整秒），只按"是否有可用缓存"判断。
bool copyFileMTime(const QString& src, const QString& dst) {
    struct stat st {};
    if (::stat(QFile::encodeName(src).constData(), &st) != 0) {
        return false;
    }
    const int fd = ::open(QFile::encodeName(dst).constData(), O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    const struct timespec times[2] = {st.st_atim, st.st_mtim};
    const bool            ok       = ::futimens(fd, times) == 0;
    ::close(fd);
    return ok;
}

// rename(2) 原子覆盖目标；QFile::rename 在目标已存在时会失败。
bool replaceFile(const QString& from, const QString& to) {
    return std::rename(QFile::encodeName(from).constData(), QFile::encodeName(to).constData()) == 0;
}

// 持久化副本里是否有与当前字体/配置匹配的可用缓存。
bool hasValidBackup(qint64 inputMTime) {
    const QString cacheDir = backupCacheDir();
    const QDir    dir(cacheDir);
    for (const auto& name : dir.entryList(QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot)) {
        if (!name.contains(QStringLiteral(".cache-"))) {
            continue;
        }
        const auto path = dir.filePath(name);
        if (looksLikeCacheFile(path) && QFileInfo(path).lastModified().toMSecsSinceEpoch() >= inputMTime) {
            return true;
        }
    }
    return false;
}

// rootfs 反正是 rw 的（Mod::onUiCompleted 也会 remount），只有真写不进去时才重挂一次。
void remountRootReadWrite() { util::remountRootRw(); }

bool isWritableFailure(int error) { return error == EROFS || error == EACCES || error == EPERM; }

// 删掉不可用的 /usr/share/fonts（软链走 unlink，空目录走 rmdir），写不进去时重挂 rootfs 再试一次。
bool removeUnusableTarget(bool isSymLink) {
    const auto doRemove = [isSymLink]() { return isSymLink ? ::unlink(kFontDir) == 0 : ::rmdir(kFontDir) == 0; };
    if (doRemove()) {
        return true;
    }
    if (errno == ENOENT) {
        return true;
    }
    if (!isWritableFailure(errno)) {
        return false;
    }
    remountRootReadWrite();
    return doRemove() || errno == ENOENT;
}

bool createFontDirLink() {
    if (::symlink(kFontDirSource, kFontDir) == 0) {
        return true;
    }
    if (!isWritableFailure(errno)) {
        return false;
    }
    remountRootReadWrite();
    return ::symlink(kFontDirSource, kFontDir) == 0;
}

} // namespace

FontCache::FontCache() : Logger("FontCache") {
    QObject::connect(&Event::getInstance(), &Event::beforeUiInitialization, [this]() { _install(); });
}

void FontCache::_install() {
    static std::once_flag once;
    std::call_once(once, [this] {
        bool usable = fontDirLooksUsable();
        if (!usable) {
            mFontDirRepaired = _linkFontDir();
            usable           = fontDirLooksUsable();
        }
        if (!usable) {
            // 目录不可用时宁可什么都不做：扫一个空目录只会写出一份"没有字体"的缓存，
            // 之后 fontconfig 还会拿它当有效缓存用。
            warn("{} is unusable, skipping fontconfig cache build", kFontDir);
            return;
        }

        const auto   newest     = newestCacheMTime();
        const qint64 fontsMTime = newestFontInputMTime();
        mCacheReady             = newest > 0;
        const bool stale        = mCacheReady && fontsMTime > newest;

        if (mCacheReady && !stale && !mFontDirRepaired) {
            // 第一次升级到带持久化的版本时 /var 里可能已经有刚建好的缓存：补一份备份，下次开机就不用等。
            if (!hasValidBackup(fontsMTime) && _persistCache()) {
                info("Saved fontconfig cache backup to {}", backupCacheDir().toStdString());
            }
            info("fontconfig cache is ready, nothing to do");
            return;
        }

        if (qEnvironmentVariableIsSet("PENMODS_NO_FONT_CACHE")) {
            warn(
                "PENMODS_NO_FONT_CACHE is set, not running fc-cache ({} / {})",
                mCacheReady ? "cache present" : "no cache",
                stale ? "cache stale" : "cache fresh"
            );
            return;
        }

        if (!mFontDirRepaired && !mCacheReady && _restoreCache(fontsMTime)) {
            mCacheReady = true;
            info("Restored fontconfig cache from {}, skipped fc-cache", backupCacheDir().toStdString());
            return;
        }

        if (mFontDirRepaired) {
            warn("Linked {} -> {}, building the fontconfig cache", kFontDir, kFontDirSource);
        } else if (!mCacheReady) {
            warn("No fontconfig cache found, running fc-cache (the first scan takes ~40 s on this CPU)");
        } else {
            warn("Fonts are newer than the fontconfig cache, refreshing it with fc-cache");
        }
        _rebuildCache();
    });
}

bool FontCache::_restoreCache(qint64 inputMTime) {
    const QString backupPath = backupCacheDir();
    const QDir    backupDir(backupPath);
    if (!backupDir.exists()) {
        return false;
    }

    const QDir cacheDir(QString::fromLatin1(kCacheDir));
    if (!QDir().mkpath(cacheDir.absolutePath())) {
        warn("Cannot create {}, cannot restore fontconfig cache", kCacheDir);
        return false;
    }

    struct CacheEntry {
        QString name;
        qint64  mtime;
    };
    QList<CacheEntry> entries;
    for (const auto& name : backupDir.entryList(QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot)) {
        if (!name.contains(QStringLiteral(".cache-"))) {
            continue;
        }
        const auto path = backupDir.filePath(name);
        if (!looksLikeCacheFile(path)) {
            continue;
        }
        const auto mtime = QFileInfo(path).lastModified().toMSecsSinceEpoch();
        if (mtime < inputMTime) {
            // 备份比字体/配置旧：跟 /var 里的过期缓存一样处理，交给 fc-cache 重建。
            return false;
        }
        entries.append({name, mtime});
    }
    if (entries.isEmpty()) {
        return false;
    }

    for (const auto& entry : entries) {
        const QString dst = cacheDir.filePath(entry.name);
        const QString tmp = cacheDir.filePath(QStringLiteral(".") + entry.name + QStringLiteral(".restore"));
        QFile::remove(tmp);
        if (!QFile::copy(backupDir.filePath(entry.name), tmp)) {
            warn("Cannot copy {} from backup to {}", entry.name.toStdString(), kCacheDir);
            QFile::remove(tmp);
            return false;
        }
        if (!copyFileMTime(backupDir.filePath(entry.name), tmp)) {
            warn("Cannot preserve mtime of restored cache {}", entry.name.toStdString());
            QFile::remove(tmp);
            return false;
        }
        if (!replaceFile(tmp, dst)) {
            warn("Cannot move restored cache {} into place ({})", entry.name.toStdString(), std::strerror(errno));
            QFile::remove(tmp);
            return false;
        }
    }
    return newestCacheMTimeIn(QString::fromLatin1(kCacheDir)) >= inputMTime;
}

bool FontCache::_persistCache() {
    const QDir    cacheDir(QString::fromLatin1(kCacheDir));
    const QString backupPath = backupCacheDir();
    if (!QDir().mkpath(backupPath)) {
        warn("Cannot create fontconfig backup directory {}", backupPath.toStdString());
        return false;
    }
    const QDir backupDir(backupPath);

    QStringList kept;
    for (const auto& name : cacheDir.entryList(QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot)) {
        if (!name.contains(QStringLiteral(".cache-"))) {
            continue;
        }
        const auto src = cacheDir.filePath(name);
        if (!looksLikeCacheFile(src)) {
            continue;
        }
        const QString dst   = backupDir.filePath(name);
        const QString tmp   = backupDir.filePath(QStringLiteral(".") + name + QStringLiteral(".tmp"));
        QFile::remove(tmp);
        if (!QFile::copy(src, tmp) || !copyFileMTime(src, tmp) || !replaceFile(tmp, dst)) {
            warn("Cannot save fontconfig cache {} to {}", name.toStdString(), backupPath.toStdString());
            QFile::remove(tmp);
            return false;
        }
        kept << name;
    }
    if (kept.isEmpty()) {
        return false;
    }

    // 清掉上一次留下的旧缓存/半成品，避免备份目录无限增长；第一次运行后备份就已存在，不会反复写盘。
    for (const auto& name : backupDir.entryList(QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot)) {
        const bool isCache = name.contains(QStringLiteral(".cache-"));
        const bool isTemp  = name.endsWith(QStringLiteral(".tmp"));
        if ((isCache && !kept.contains(name)) || isTemp) {
            QFile::remove(backupDir.filePath(name));
        }
    }
    return newestCacheMTimeIn(backupPath) > 0;
}

bool FontCache::_linkFontDir() {
    if (!QFileInfo(QString::fromLatin1(kFontDirSource)).isDir()) {
        error("{} is missing, cannot provide {}", kFontDirSource, kFontDir);
        return false;
    }

    const QFileInfo link(QString::fromLatin1(kFontDir));
    const bool      isSymLink = link.isSymLink();
    if (isSymLink || link.exists()) {
        if (!isSymLink) {
            if (!link.isDir()) {
                error("{} exists and is not a directory, leaving it alone", kFontDir);
                return false;
            }
            if (!QDir(QString::fromLatin1(kFontDir)).isEmpty()) {
                // 设备自己往这个目录里放了东西（哪怕是别的布局）：不碰用户/厂商的数据。
                error("{} holds no usable font but is not empty, leaving it alone", kFontDir);
                return false;
            }
        }
        if (!removeUnusableTarget(isSymLink)) {
            error("Cannot remove {} ({})", kFontDir, std::strerror(errno));
            return false;
        }
    }

    const QDir shareDir = link.dir();
    if (!shareDir.exists() && !QDir().mkpath(shareDir.absolutePath())) {
        error("Cannot create {}", shareDir.absolutePath().toStdString());
        return false;
    }

    if (!createFontDirLink()) {
        error("Cannot link {} -> {} ({})", kFontDir, kFontDirSource, std::strerror(errno));
        return false;
    }
    if (!fontDirLooksUsable()) {
        error("{} still holds no font after linking", kFontDir);
        return false;
    }
    return true;
}

void FontCache::_rebuildCache() {
    if (mProcess != nullptr) {
        return;
    }

    auto elapsed = std::make_shared<QElapsedTimer>();
    elapsed->start();

    mProcess = new QProcess();
    // 冷启动输出很少，合并后一次读完，省一个槽。
    mProcess->setProcessChannelMode(QProcess::MergedChannels);

    QObject::connect(
        mProcess,
        QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
        mProcess,
        [this, elapsed](int code, QProcess::ExitStatus status) {
            const auto output = QString::fromUtf8(mProcess->readAll()).trimmed();
            mRebuilding       = false;
            if (status == QProcess::NormalExit && code == 0) {
                mCacheReady = newestCacheMTime() > 0;
                if (mCacheReady) {
                    info("fc-cache finished in {} ms, fontconfig cache is ready", elapsed->elapsed());
                    if (_persistCache()) {
                        info("Saved fontconfig cache backup to {}", backupCacheDir().toStdString());
                    }
                } else {
                    error("fc-cache exited 0 but no usable cache appeared in /var/cache/fontconfig");
                }
            } else {
                error(
                    "fc-cache failed (exit {}, {}, {} ms), output: {}",
                    code,
                    status == QProcess::CrashExit ? "crashed" : "normal exit",
                    elapsed->elapsed(),
                    output.isEmpty() ? "<empty>" : output.toStdString()
                );
            }
            mProcess->deleteLater();
            mProcess = nullptr;
        }
    );

    // FailedToStart 不会再发 finished，得在这里收尾；其它错误交给 finished 统一报。
    QObject::connect(mProcess, &QProcess::errorOccurred, mProcess, [this](QProcess::ProcessError err) {
        if (err != QProcess::FailedToStart) {
            return;
        }
        mRebuilding = false;
        error("Cannot start fc-cache: {}", mProcess->errorString().toStdString());
        mProcess->deleteLater();
        mProcess = nullptr;
    });

    mRebuilding = true;
    // 不带 -f：已经是最新的目录不会重扫，命中时只要几十毫秒。
    mProcess->start(QStringLiteral("fc-cache"), QStringList());
}

} // namespace mod
