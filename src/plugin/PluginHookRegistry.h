// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace mod {

/**
 * @brief 插件 Hook 调用链与生命周期注册表
 *
 * 为每个目标函数只安装一次底层 inline hook（指向固定的 entryStub），
 * 后续多个插件叠加与任意顺序撤销都在 W^X 双页间接跳转桩池里通过原子指针
 * 重链完成，从而：
 *   1. 支持按句柄 / 按 (target, detour) / 按 pluginId 安全撤销 Hook；
 *   2. 多个插件 Hook 同一函数时，撤销任意节点不会破坏其它插件的调用链；
 *   3. 卸载后保留透传 entryStub，重新启用插件时可直接重挂，无需 DobbyDestroy。
 *
 * 该类故意不依赖 Qt / spdlog / Dobby，便于在宿主 x86_64 上直接做单元测试。
 */
class PluginHookRegistry {
public:
    using InstallFn = std::function<int(void* target, void* replace, void** originOut)>;

    PluginHookRegistry();
    ~PluginHookRegistry() = default;

    PluginHookRegistry(const PluginHookRegistry&)            = delete;
    PluginHookRegistry& operator=(const PluginHookRegistry&) = delete;

    static PluginHookRegistry& getInstance();

    /// 设置底层 Hook 安装器（运行时由 PluginManager 注入 DobbyHook）
    void setInstaller(InstallFn fn);

    /// 记录插件动态库基址，用于通过 detour / 返回地址归属插件
    void        registerPluginModule(const std::string& pluginId, void* moduleBase);
    void        unregisterPluginModule(const std::string& pluginId);
    std::string resolvePluginByModuleBase(void* moduleBase) const;

    /// 安装 Hook，成功返回非 0 句柄，失败返回 0。
    uint64_t installHook(
        const std::string& pluginId,
        void*              targetAddr,
        void*              detourFunc,
        void**             originalFuncOut
    );

    /// 按句柄撤销单个 Hook；0 成功，非 0 失败。
    int unhookByHandle(uint64_t handle);

    /// 按 (targetAddr, detourFunc) 撤销 Hook；
    /// detourFunc == nullptr 时撤销 callerPluginId 在 targetAddr 上注册的全部 Hook。
    /// 0 表示至少撤销了一条，非 0 表示未找到。
    int unhookByTarget(const std::string& callerPluginId, void* targetAddr, void* detourFunc);

    /// 撤销指定插件注册的全部 Hook，返回撤销条数。
    size_t unhookAllForPlugin(const std::string& pluginId);

    /// 查询当前活跃 Hook 数量（targetAddr == nullptr 时统计所有目标）。
    size_t activeHookCount(void* targetAddr = nullptr) const;

private:
    struct StubSlot {
        void*               code   = nullptr;
        std::atomic<void*>* target = nullptr;
    };

    struct StubChunk {
        uint8_t* base     = nullptr;
        size_t   pageSize = 0;
        size_t   capacity = 0;
        size_t   used     = 0;
    };

    struct HookEntry {
        uint64_t    handle     = 0;
        std::string pluginId;
        void*       targetAddr = nullptr;
        void*       detourFunc = nullptr;
        StubSlot    nextStub;
    };

    struct TargetChain {
        StubSlot               entryStub;
        void*                  baseTrampoline = nullptr;
        std::vector<HookEntry> entries; // index 0 最先执行，末尾调用 baseTrampoline
    };

    StubSlot allocateStubLocked();
    void     unlinkEntryLocked(TargetChain& chain, size_t index);

    mutable std::mutex                               m_mutex;
    InstallFn                                        m_installer;
    std::vector<StubChunk>                           m_chunks;
    std::unordered_map<void*, TargetChain>           m_chains;
    std::unordered_map<uint64_t, void*>              m_handleIndex;
    std::unordered_map<void*, std::string>           m_moduleToPlugin;
    std::unordered_map<std::string, void*>           m_pluginToModule;
    uint64_t                                         m_nextHandle = 1;
};

} // namespace mod
