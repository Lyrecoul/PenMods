// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include "common/service/Logger.h"
#include "common/service/Singleton.h"
#include "mod/Config.h"

#include <QObject>
#include <QThreadPool>

namespace mod {

/**
 * @brief 可选的 zram 交换分区（压缩内存 swap）
 *
 * 内核自带 zram（只有 lzo 压缩），默认关闭、不占任何内存。打开后：
 *  - 安装 /etc/init.d/S23PenModsZram 开机脚本（早于 UI、晚于 S21 挂载 swap 分区），
 *    重启后自动把 zram 挂成一个优先于 eMMC swap 的交换设备；
 *  - 立即在运行中创建并启用 zram（优先于 eMMC swap，不打断已换出的页）；
 *  - 关闭时移除开机脚本并 swapoff 掉 zram、释放它占用的内存。
 *
 * 配置：config.json 的 `zram` 段，`enabled`（默认 false）、`size_mb`（默认 192，
 * 限制在 64..512；只在下次启动/重新启用时生效）。
 */
class ZramSwap : public QObject, public Singleton<ZramSwap>, private Logger {
    Q_OBJECT

    Q_PROPERTY(bool enabled READ enabled WRITE setEnabled NOTIFY stateChanged)
    Q_PROPERTY(bool supported READ supported NOTIFY stateChanged)

public:
    ~ZramSwap() override;

    /// 配置开关（持久化意图），不代表此刻 zram 是否已经挂载
    [[nodiscard]] bool enabled() const;

    /// 内核是否提供 /dev/zram0 且当前有权限操作它
    [[nodiscard]] bool supported() const;

    void setEnabled(bool value);

signals:

    void stateChanged();

private:
    friend Singleton<ZramSwap>;
    explicit ZramSwap();

    /// 按配置对齐开机脚本与当前运行状态（启动时调用）
    void reconcile();

    [[nodiscard]] int  sizeMb() const;
    [[nodiscard]] QByteArray initScript(int sizeMb) const;

    bool installInitScript();
    bool removeInitScript();

    /// 异步应用 zram 状态；rollback 表示失败时回退配置（用户从 UI 切换时为 true）
    void scheduleApply(bool enable, bool rollback);

    json mCfg;

    std::string mClassName = "zram";

    QThreadPool m_pool;
    quint64     m_requestSeq = 0;
};

} // namespace mod
