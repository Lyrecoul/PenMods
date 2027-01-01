// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "system/sound/AudioDaemon.h"

#include "base/Hook.h"
#include "base/YPointer.h"
#include "common/Event.h"
#include "common/Utils.h"
#include "system/sound/VolumeGuard.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QQmlContext>

#include <signal.h>
#include <unistd.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>

namespace mod {

static const char* sourceToString(AudioSource source) {
    switch (source) {
    case AudioSource::TTS:       return "TTS";
    case AudioSource::MUSIC:     return "MUSIC";
    case AudioSource::FILE_PLAY: return "FILE_PLAY";
    case AudioSource::SYSTEM:    return "SYSTEM";
    }
    return "UNKNOWN";
}

static const char* stateToString(AudioDaemonState state) {
    switch (state) {
    case AudioDaemonState::IDLE:        return "IDLE";
    case AudioDaemonState::PLAYING:     return "PLAYING";
    case AudioDaemonState::CLOSE_DELAY: return "CLOSE_DELAY";
    }
    return "UNKNOWN";
}

AudioDaemon::AudioDaemon() : Logger("AudioDaemon") {
    info("AudioDaemon 正在初始化...");

    // 延迟关闭定时器（单次触发）
    mCloseDelayTimer = new QTimer(this);
    mCloseDelayTimer->setSingleShot(true);
    connect(mCloseDelayTimer, &QTimer::timeout, this, &AudioDaemon::_onCloseTimeout);

    // 状态重评估定时器（每 15 秒触发一次）
    // 用于检测外部进程死后未触发 inotify 事件的孤儿锁场景
    mCleanupTimer = new QTimer(this);
    connect(mCleanupTimer, &QTimer::timeout, this, &AudioDaemon::_onCleanupTick);

    // inotify 防抖定时器（单次触发，50ms）
    mInotifyDebounceTimer = new QTimer(this);
    mInotifyDebounceTimer->setSingleShot(true);
    connect(mInotifyDebounceTimer, &QTimer::timeout, this, [this]() { _onWakeLockChange(); });

    // 输出恢复需要避开音频路由切换/亮屏正在执行的厂商代码，稍后一拍再重建。
    mRecoverTimer = new QTimer(this);
    mRecoverTimer->setSingleShot(true);
    connect(mRecoverTimer, &QTimer::timeout, this, &AudioDaemon::_performOutputRecovery);

    // VolumeGuard 每秒读取当前物理输出路径。只有路径真的改变时重建输出，避免
    // 音量设置变化或周期性读值触发无意义的开关。
    connect(&VolumeGuard::getInstance(), &VolumeGuard::routeChanged, this, [this]() {
        if (mRefCount > 0) {
            // 正在播放/录音/放视频时不能关闭音频进程，只重新应用新的输出路由。
            ensureOutput(QStringLiteral("音频路由切换"));
        } else {
            recoverOutput(QStringLiteral("音频路由切换"));
        }
    });

    connect(&Event::getInstance(), &Event::beforeUiInitialization, [this](QQuickView&, QQmlContext* context) {
        context->setContextProperty("audioDaemon", this);
    });

    // 读取配置（如果存在）
    json cfg = Config::getInstance().read("AudioDaemon");
    if (cfg.contains("enabled"))        mEnabled      = cfg["enabled"].get<bool>();
    if (cfg.contains("closeDelayMs"))   mCloseDelayMs = cfg["closeDelayMs"].get<int>();
    if (cfg.contains("wakelock_dir"))   mWakeLockDir  = QString::fromStdString(cfg["wakelock_dir"].get<std::string>());

    // 连接 UI 初始化完成事件
    connect(&Event::getInstance(), &Event::uiCompleted, this, [this]() {
        // 确保锁目录存在
        QDir().mkpath(mWakeLockDir);
        // 初始化 inotify 监控锁目录
        _initInotify();
        // 仅在活跃或存在外部锁时启动重评估定时器，空闲时零唤醒。
        if (_countWakeLocks() > 0 || mRefCount > 0 || mState != AudioDaemonState::IDLE) {
            mCleanupTimer->start(15000);
        }
        info("AudioDaemon 就绪。closeDelayMs={}, wakelock_dir={}", mCloseDelayMs, mWakeLockDir.toStdString());
    });
}

// ========== 引用计数接口 ==========

int AudioDaemon::acquire(AudioSource source) {
    if (!mEnabled) {
        info("acquire({}) 忽略（daemon 未启用）", sourceToString(source));
        return mRefCount;
    }

    const bool firstRef = mRefCount == 0;
    int& sourceRefCount = mSourceRefCounts[_sourceIndex(source)];

    // 每个 source 的首个引用持有对应锁文件，避免重复 acquire 被一次 release 提前解锁。
    if (sourceRefCount == 0) {
        QDir().mkpath(mWakeLockDir);
        QString lockFile = _lockFilePath(source);
        QFile   f(lockFile);
        if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            warn("acquire({}) 无法创建 lockFile={}", sourceToString(source), lockFile.toStdString());
        } else {
            f.write(QByteArray::number(static_cast<long long>(getpid())));
        }
    }

    sourceRefCount++;
    mRefCount++;
    info("acquire({}) → refCount={}, sourceRefCount={}", sourceToString(source), mRefCount, sourceRefCount);
    emit refCountChanged(mRefCount);

    // 一串新音频开始时主动重新打开输出：上一首释放引用后状态机可能还停在
    // PLAYING/CLOSE_DELAY，仅凭状态判断会跳过打开，实际设备却没有了声音。
    if (firstRef) {
        info("acquire: 引用计数从 0 增加，主动打开音频输出");
        ensureOutput(QStringLiteral("acquire"));
    }

    return mRefCount;
}

int AudioDaemon::release(AudioSource source) {
    if (!mEnabled) {
        info("release({}) 忽略（daemon 未启用）", sourceToString(source));
        return mRefCount;
    }

    int& sourceRefCount = mSourceRefCounts[_sourceIndex(source)];
    if (sourceRefCount <= 0) {
        warn("release({}) 调用时该 source 的引用已为 0！", sourceToString(source));
        return mRefCount;
    }

    sourceRefCount--;
    mRefCount--;
    if (sourceRefCount == 0) {
        QFile::remove(_lockFilePath(source));
    }

    info("release({}) → refCount={}, sourceRefCount={}", sourceToString(source), mRefCount, sourceRefCount);
    emit refCountChanged(mRefCount);
    return mRefCount;
}

void AudioDaemon::acquireFilePlayback() { acquire(AudioSource::FILE_PLAY); }

void AudioDaemon::releaseFilePlayback() {
    release(AudioSource::FILE_PLAY);
}

bool AudioDaemon::acquirePlayback(const QString& owner) {
    const QString key = owner.trimmed();
    if (key.isEmpty()) return false;
    if (mPlaybackOwners.contains(key)) return true;
    mPlaybackOwners.insert(key);
    acquire(AudioSource::FILE_PLAY);
    return true;
}

bool AudioDaemon::releasePlayback(const QString& owner) {
    const QString key = owner.trimmed();
    if (key.isEmpty() || !mPlaybackOwners.remove(key)) return false;
    release(AudioSource::FILE_PLAY);
    return true;
}

bool AudioDaemon::hasPlayback(const QString& owner) const {
    const QString key = owner.trimmed();
    return !key.isEmpty() && mPlaybackOwners.contains(key);
}

// ========== 决策接口（供 detour 调用） ==========

bool AudioDaemon::shouldOpenAudioOutput() {
    if (!mEnabled) return true;  // 不启用时，直接放行

    if (mPendingForceOpen) {
        mPendingForceOpen = false;
        info("强制执行 openAudioOutput（外部唤醒锁输出刷新）");
        return true;
    }

    switch (mState) {
    case AudioDaemonState::IDLE:
        // 需要打开
        _transitionTo(AudioDaemonState::PLAYING);
        return true;

    case AudioDaemonState::PLAYING:
        // 有外部/内部引用时音频仍归我们保持，重复打开按原厂处理；
        // 没有引用却收到打开请求，说明是新的视频/音乐会话，不能再抑制。
        if (mRefCount == 0 && _countWakeLocks() == 0) {
            info("放行 openAudioOutput（PLAYING 但当前没有活动引用）");
            return true;
        }
        info("抑制 openAudioOutput（已在 PLAYING 状态）");
        return false;

    case AudioDaemonState::CLOSE_DELAY:
        // 正在等待关闭，取消延迟定时器，回到 PLAYING
        mCloseDelayTimer->stop();
        info("取消延迟关闭，恢复为 PLAYING");
        _transitionTo(AudioDaemonState::PLAYING);
        // 延迟窗口内设备通常还开着；但若没有内部引用/外部锁，这次请求来自
        // 视频等不登记引用的会话，放行原厂打开以恢复可能已经丢失的输出。
        return mRefCount == 0 && _countWakeLocks() == 0;
    }
    return true;
}

void AudioDaemon::notifyOpenDone() {
    mTotalOpenCalls++;
    info("openAudioOutput 完成（累计={}）", mTotalOpenCalls);
    // 确保状态正确
    if (mState != AudioDaemonState::PLAYING) {
        _transitionTo(AudioDaemonState::PLAYING);
    }
}

bool AudioDaemon::shouldCloseAudioOutput() {
    if (!mEnabled) return true;

    // 检查是否有待处理的强制关闭请求（延迟超时后需要真正关闭）
    if (mPendingForceClose) {
        mPendingForceClose = false;
        info("强制执行 closeAudioOutput（延迟关闭超时后放行）");
        return true;
    }

    switch (mState) {
    case AudioDaemonState::IDLE:
        // 已经是空闲，无需关闭
        info("抑制 closeAudioOutput（已在 IDLE 状态）");
        return false;

    case AudioDaemonState::PLAYING:
        // 判断是否有任何唤醒锁（refCount + 文件锁）
        if (mRefCount == 0) {
            int fileLocks = _countWakeLocks();
            if (fileLocks == 0) {
                // 没有任何引用，进入延迟关闭
                _transitionTo(AudioDaemonState::CLOSE_DELAY);
                return false;
            }
            // 有外部文件锁占用，无需关闭
            info("抑制 closeAudioOutput（refCount=0, fileLocks={}）", fileLocks);
        } else {
            info("抑制 closeAudioOutput（refCount={}）", mRefCount);
        }
        return false;

    case AudioDaemonState::CLOSE_DELAY:
        // 已经在延迟关闭中，由定时器决定
        return false;
    }
    return true;
}

void AudioDaemon::notifyCloseDone() {
    mTotalCloseCalls++;
    info("closeAudioOutput 完成（累计={}）", mTotalCloseCalls);
    _transitionTo(AudioDaemonState::IDLE);
}

// ========== 状态机 ==========

void AudioDaemon::_transitionTo(AudioDaemonState newState) {
    if (mState == newState) return;

    info("状态: {} → {}", stateToString(mState), stateToString(newState));
    mState = newState;
    emit stateChanged(mState);

    switch (newState) {
    case AudioDaemonState::IDLE:
        mCloseDelayTimer->stop();
        break;

    case AudioDaemonState::PLAYING:
        break;

    case AudioDaemonState::CLOSE_DELAY:
        mCloseDelayTimer->start(mCloseDelayMs);
        break;
    }
}

// ========== 文件唤醒锁操作 ==========

QString AudioDaemon::_lockFilePath(AudioSource source) const {
    return QString("%1/%2.lock").arg(mWakeLockDir, sourceToString(source));
}

int AudioDaemon::_countWakeLocks() {
    QDir dir(mWakeLockDir);
    if (!dir.exists()) return 0;

    QStringList filters;
    filters << "*.lock";
    auto entries = dir.entryInfoList(filters, QDir::Files, QDir::Name);
    int  count   = 0;

    for (const auto& entry : entries) {
        // 读取锁文件中的 PID，检查进程是否存活
        QFile f(entry.absoluteFilePath());
        if (!f.open(QIODevice::ReadOnly)) continue;
        QByteArray pidData = f.readAll().trimmed();
        f.close();

        bool  ok   = false;
        pid_t pid  = pidData.toInt(&ok);
        if (ok && pid > 0 && (kill(pid, 0) == 0 || errno == EPERM)) {
            // 进程存活，这是一个有效的锁
            count++;
        } else {
            if (pidData.isEmpty()) {
                // 没有 PID 数据，可能文件刚创建，视为有效锁
                count++;
            } else {
                // 有 PID 但进程已死 → 孤儿锁，顺手删除
                info("清理孤儿锁文件: {} (pid={} 已死)", entry.absoluteFilePath().toStdString(), pid);
                QFile::remove(entry.absoluteFilePath());
            }
        }
    }
    return count;
}

void AudioDaemon::_initInotify() {
    mInotifyFd = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
    if (mInotifyFd < 0) {
        error("inotify_init1 失败: {}", strerror(errno));
        return;
    }

    auto dirPath = mWakeLockDir.toStdString();
    mInotifyWd = inotify_add_watch(mInotifyFd,
                                    dirPath.c_str(),
                                    IN_CREATE | IN_DELETE | IN_DELETE_SELF | IN_MOVED_FROM | IN_MOVED_TO);

    if (mInotifyWd < 0) {
        error("inotify_add_watch 失败: {}", strerror(errno));
        close(mInotifyFd);
        mInotifyFd = -1;
        return;
    }

    // 通过 QSocketNotifier 将 inotify fd 集成到 Qt 事件循环
    mInotifyNotifier = new QSocketNotifier(mInotifyFd, QSocketNotifier::Read, this);
    connect(mInotifyNotifier, &QSocketNotifier::activated, this, &AudioDaemon::_onInotifyReady);
}

void AudioDaemon::_onInotifyReady(int fd) {
    Q_UNUSED(fd);

    if (mInotifyFd < 0) {
        return;
    }

    // 固定 4 KiB 缓冲区循环排空 inotify 队列，避免 17 KiB 栈分配。
    alignas(struct inotify_event) char raw[4096];
    bool                               dirDeleted = false;
    bool                               anyEvent   = false;
    bool                               fatalError = false;

    for (;;) {
        const ssize_t n = read(mInotifyFd, raw, sizeof(raw));
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                error("inotify read 错误: {}", strerror(errno));
                fatalError = true;
            }
            break;
        }
        if (n == 0) break;
        anyEvent = true;
        size_t offset = 0;
        while (offset < static_cast<size_t>(n)) {
            auto* event = reinterpret_cast<struct inotify_event*>(raw + offset);
            if (event->mask & IN_DELETE_SELF) {
                dirDeleted = true;
            }
            offset += sizeof(struct inotify_event) + event->len;
        }
    }

    if (anyEvent) {
        if (dirDeleted) {
            info("inotify 监控目录被删除，重新创建并添加 watch");
            QDir().mkpath(mWakeLockDir);
            if (mInotifyWd >= 0) {
                inotify_rm_watch(mInotifyFd, mInotifyWd);
            }
            auto dirPath = mWakeLockDir.toStdString();
            mInotifyWd = inotify_add_watch(
                mInotifyFd,
                dirPath.c_str(),
                IN_CREATE | IN_DELETE | IN_DELETE_SELF | IN_MOVED_FROM | IN_MOVED_TO
            );
            if (mInotifyWd < 0) {
                error("重新添加 inotify watch 失败: {}", strerror(errno));
            }
        }
        _scheduleWakeLockCheck();
    } else if (fatalError) {
        // 严重的 inotify 错误，重建整个 inotify 实例
        if (mInotifyNotifier) {
            delete mInotifyNotifier;
            mInotifyNotifier = nullptr;
        }
        if (mInotifyFd >= 0) {
            close(mInotifyFd);
            mInotifyFd  = -1;
            mInotifyWd  = -1;
        }
        info("重新初始化 inotify");
        _initInotify();
    }
    // n == 0 或 EAGAIN：无事可做，忽略
}

void AudioDaemon::_onWakeLockChange(bool refreshExternalOutput) {
    int fileLocks = _countWakeLocks();
    const bool active = fileLocks > 0 || mRefCount > 0 || mState != AudioDaemonState::IDLE;
    if (active) {
        info("wake lock 目录变更: fileLocks={}, refCount={}, state={}",
             fileLocks, mRefCount, stateToString(mState));
        if (!mCleanupTimer->isActive()) mCleanupTimer->start(15000);
    } else {
        debug("wake lock 空闲检查: fileLocks=0, refCount=0, state={}", stateToString(mState));
        mCleanupTimer->stop();
    }

    if (fileLocks > 0 || mRefCount > 0) {
        // 有新的唤醒锁创建（外部进程 touch 了锁文件），需要确保音频输出已打开
        if (mState == AudioDaemonState::IDLE) {
            info("检测到新的唤醒锁，主动打开音频输出");
            auto result = PEN_CALL(uint64, "_ZN12YSoundCenter15openAudioOutputEv", void*)(YPointer<YSoundCenter>::getInstance());
            info("_onWakeLockDirChanged: openAudioOutput 主动打开完成, ret={}", result);
            return;
        }

        if (mState == AudioDaemonState::CLOSE_DELAY) {
            // 取消延迟关闭，回到 PLAYING
            mCloseDelayTimer->stop();
            _transitionTo(AudioDaemonState::PLAYING);
        }

        // 底层输出可能在静默期间自行休眠；定期扫描到外部锁时强制重新打开。
        if (refreshExternalOutput && fileLocks > 0 && mRefCount == 0) {
            mPendingForceOpen = true;
            auto result = PEN_CALL(uint64, "_ZN12YSoundCenter15openAudioOutputEv", void*)(YPointer<YSoundCenter>::getInstance());
            info("外部唤醒锁输出刷新完成, ret={}", result);
        }
    } else if (mState == AudioDaemonState::PLAYING && mRefCount == 0) {
        // 所有文件锁已释放且 refCount 也为 0，进入延迟关闭
        info("所有唤醒锁已释放，进入延迟关闭");
        _transitionTo(AudioDaemonState::CLOSE_DELAY);
    }
}

// ========== 定时器回调 ==========

void AudioDaemon::_scheduleWakeLockCheck() {
    mInotifyDebounceTimer->start(50);
}

void AudioDaemon::_onCleanupTick() {
    // 定期重评估会清理孤儿锁，并为仍有效的外部锁刷新底层音频输出。
    _onWakeLockChange(true);
}

void AudioDaemon::_onCloseTimeout() {
    int fileLocks = _countWakeLocks();
    if (mState != AudioDaemonState::CLOSE_DELAY || mRefCount > 0 || fileLocks > 0) {
        info("延迟关闭超时取消（state={}, refCount={}, fileLocks={}）", stateToString(mState), mRefCount, fileLocks);
        if (mState == AudioDaemonState::CLOSE_DELAY) {
            _transitionTo(AudioDaemonState::PLAYING);
        }
        return;
    }

    info("延迟关闭超时已到期，执行 closeAudioOutput");
    // 先设置强制关闭标记，使得 PEN_HOOK detour 放行
    mPendingForceClose = true;
    // 直接通过 PEN_CALL 调用原始 closeAudioOutput（会经过 PEN_HOOK，但 mPendingForceClose 让其放行）
    // notifyCloseDone 由 hook 负责调用
    auto result = PEN_CALL(uint64, "_ZN12YSoundCenter16closeAudioOutputEv", void*)(YPointer<YSoundCenter>::getInstance());
    info("closeAudioOutput 直接关闭完成, ret={}", result);
}

void AudioDaemon::ensureOutput(const QString& reason) {
    if (!mEnabled) return;
    if (mState == AudioDaemonState::CLOSE_DELAY) mCloseDelayTimer->stop();
    // 强制放行：即使状态机仍认为设备处于 PLAYING，也要让原厂重新打开底层输出。
    mPendingForceOpen = true;
    auto result =
        PEN_CALL(uint64, "_ZN12YSoundCenter15openAudioOutputEv", void*)(YPointer<YSoundCenter>::getInstance());
    info("主动打开音频输出（{}），ret={}", reason.toStdString(), result);
}

void AudioDaemon::recoverOutput(const QString& reason) {
    if (!mEnabled) return;
    // 只有确实有音频活动（引用、外部锁，或状态机仍在播放/延迟关闭）才重建，
    // 避免空闲时插拔耳机产生多余的系统调用。
    if (mRefCount <= 0 && _countWakeLocks() <= 0 && mState == AudioDaemonState::IDLE) return;
    mRecoverReason = reason;
    mRecoverTimer->start(150);
}

void AudioDaemon::_performOutputRecovery() {
    if (!mEnabled || mRecoverReason.isEmpty()) return;
    const QString reason = std::exchange(mRecoverReason, QString{});
    const bool inUse = mRefCount > 0 || _countWakeLocks() > 0;
    if (!inUse && mState == AudioDaemonState::IDLE) return;
    if (inUse) {
        // 内部引用与外部播放锁都表示仍有会话，只刷新输出。
        ensureOutput(reason);
        return;
    }

    info("重建音频输出（{}）：state={}, refCount={}", reason.toStdString(), stateToString(mState), mRefCount);
    mCloseDelayTimer->stop();
    mPendingForceClose = true;
    auto closeResult =
        PEN_CALL(uint64, "_ZN12YSoundCenter16closeAudioOutputEv", void*)(YPointer<YSoundCenter>::getInstance());
    info("重建音频输出：closeAudioOutput ret={}", closeResult);
    ensureOutput(reason);
}

} // namespace mod

// ========== PEN_HOOK 定义 ==========

// Hook: openAudioOutput — 所有系统打开音频输出的请求都经由此处
PEN_HOOK(uint64, _ZN12YSoundCenter15openAudioOutputEv, void* self) {
    auto& daemon = mod::AudioDaemon::getInstance();

    // 询问 AudioDaemon 是否应该调用原始函数
    if (daemon.shouldOpenAudioOutput()) {
        auto result = origin(self);
        daemon.notifyOpenDone();
        return result;
    }

    // 被抑制，返回 0（表示成功，但未执行实际操作）
    return 0;
}

// Hook: closeAudioOutput — 所有系统关闭音频输出的请求都经由此处
PEN_HOOK(uint64, _ZN12YSoundCenter16closeAudioOutputEv, void* self) {
    auto& daemon = mod::AudioDaemon::getInstance();

    // 询问 AudioDaemon 是否应该调用原始函数
    if (daemon.shouldCloseAudioOutput()) {
        auto result = origin(self);
        daemon.notifyCloseDone();
        return result;
    }

    // 被抑制，返回 0
    return 0;
}
