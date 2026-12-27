// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "plugin/PluginHookRegistry.h"

#include <sys/mman.h>
#include <unistd.h>

#include <cstdint>
#include <cstring>

namespace mod {

namespace {

static_assert(sizeof(std::atomic<void*>) == sizeof(void*), "atomic<void*> size mismatch");
static_assert(alignof(std::atomic<void*>) == alignof(void*), "atomic<void*> alignment mismatch");
static_assert(std::atomic<void*>::is_always_lock_free, "atomic<void*> must be lock-free");

constexpr size_t kStubSize = 8;

size_t systemPageSize() {
    const long sz = ::sysconf(_SC_PAGESIZE);
    return sz > 0 ? static_cast<size_t>(sz) : 4096u;
}

bool emitStubs(uint8_t* codeBase, size_t pageSize, size_t count) {
#if defined(__aarch64__)
    const uint32_t imm19 = static_cast<uint32_t>(pageSize / 4u);
    if (imm19 >= (1u << 19)) return false;
    // LDR X16, #pageSize ; BR X16
    const uint32_t ldrInst = 0x58000000u | ((imm19 & 0x7ffffu) << 5) | 16u;
    const uint32_t brInst  = 0xd61f0200u;
    for (size_t i = 0; i < count; ++i) {
        uint8_t* dst = codeBase + i * kStubSize;
        std::memcpy(dst, &ldrInst, sizeof(ldrInst));
        std::memcpy(dst + 4, &brInst, sizeof(brInst));
    }
    __builtin___clear_cache(reinterpret_cast<char*>(codeBase), reinterpret_cast<char*>(codeBase + pageSize));
    return true;
#elif defined(__x86_64__)
    if (pageSize < 6 || pageSize - 6 > 0x7fffffffu) return false;
    const int32_t disp = static_cast<int32_t>(pageSize - 6);
    for (size_t i = 0; i < count; ++i) {
        uint8_t* dst = codeBase + i * kStubSize;
        // jmp qword ptr [rip + pageSize - 6]; nop; nop
        dst[0] = 0xFF;
        dst[1] = 0x25;
        std::memcpy(dst + 2, &disp, sizeof(disp));
        dst[6] = 0x90;
        dst[7] = 0x90;
    }
    return true;
#else
    (void)codeBase;
    (void)pageSize;
    (void)count;
    return false;
#endif
}

} // namespace

PluginHookRegistry::PluginHookRegistry() = default;

PluginHookRegistry& PluginHookRegistry::getInstance() {
    static PluginHookRegistry instance;
    return instance;
}

void PluginHookRegistry::setInstaller(InstallFn fn) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_installer = std::move(fn);
}

void PluginHookRegistry::registerPluginModule(const std::string& pluginId, void* moduleBase) {
    if (pluginId.empty() || !moduleBase) return;
    std::lock_guard<std::mutex> lock(m_mutex);
    auto                        oldIt = m_pluginToModule.find(pluginId);
    if (oldIt != m_pluginToModule.end()) {
        m_moduleToPlugin.erase(oldIt->second);
    }
    m_pluginToModule[pluginId]   = moduleBase;
    m_moduleToPlugin[moduleBase] = pluginId;
}

void PluginHookRegistry::unregisterPluginModule(const std::string& pluginId) {
    if (pluginId.empty()) return;
    std::lock_guard<std::mutex> lock(m_mutex);
    auto                        it = m_pluginToModule.find(pluginId);
    if (it == m_pluginToModule.end()) return;
    m_moduleToPlugin.erase(it->second);
    m_pluginToModule.erase(it);
}

std::string PluginHookRegistry::resolvePluginByModuleBase(void* moduleBase) const {
    if (!moduleBase) return {};
    std::lock_guard<std::mutex> lock(m_mutex);
    auto                        it = m_moduleToPlugin.find(moduleBase);
    return it != m_moduleToPlugin.end() ? it->second : std::string();
}

PluginHookRegistry::StubSlot PluginHookRegistry::allocateStubLocked() {
    if (m_chunks.empty() || m_chunks.back().used >= m_chunks.back().capacity) {
        const size_t pageSize = systemPageSize();
        const size_t capacity = pageSize / kStubSize;
        void*        mem      = ::mmap(
            nullptr,
            2 * pageSize,
            PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS,
            -1,
            0
        );
        if (mem == MAP_FAILED) return {};

        auto* codeBase = static_cast<uint8_t*>(mem);
        if (!emitStubs(codeBase, pageSize, capacity)) {
            ::munmap(mem, 2 * pageSize);
            return {};
        }
        std::memset(codeBase + pageSize, 0, pageSize);
        if (::mprotect(codeBase, pageSize, PROT_READ | PROT_EXEC) != 0) {
            ::munmap(mem, 2 * pageSize);
            return {};
        }
        m_chunks.push_back(StubChunk{codeBase, pageSize, capacity, 0});
    }

    StubChunk& chunk  = m_chunks.back();
    const size_t idx  = chunk.used++;
    uint8_t*   code   = chunk.base + idx * kStubSize;
    auto*      target = reinterpret_cast<std::atomic<void*>*>(code + chunk.pageSize);
    return StubSlot{code, target};
}

void PluginHookRegistry::unlinkEntryLocked(TargetChain& chain, size_t index) {
    void* successor = (index + 1 < chain.entries.size()) ? chain.entries[index + 1].detourFunc : chain.baseTrampoline;
    if (index == 0) {
        chain.entryStub.target->store(successor, std::memory_order_release);
    } else {
        chain.entries[index - 1].nextStub.target->store(successor, std::memory_order_release);
    }
    // 兜底：若某个线程已进入即将被移除的 detour，让它继续调用后续节点而非悬空指针。
    chain.entries[index].nextStub.target->store(successor, std::memory_order_release);
    m_handleIndex.erase(chain.entries[index].handle);
    chain.entries.erase(chain.entries.begin() + static_cast<ptrdiff_t>(index));
}

uint64_t PluginHookRegistry::installHook(
    const std::string& pluginId,
    void*              targetAddr,
    void*              detourFunc,
    void**             originalFuncOut
) {
    if (!targetAddr || !detourFunc || !originalFuncOut) return 0;

    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_installer) return 0;

    auto chainIt = m_chains.find(targetAddr);
    if (chainIt != m_chains.end()) {
        // 拒绝同一目标上的重复 active (target, detour)
        for (const auto& entry : chainIt->second.entries) {
            if (entry.detourFunc == detourFunc) return 0;
        }

        const StubSlot nextStub = allocateStubLocked();
        if (!nextStub.code) return 0;

        TargetChain& chain      = chainIt->second;
        void*        nextTarget = chain.entries.empty() ? chain.baseTrampoline : chain.entries.front().detourFunc;
        nextStub.target->store(nextTarget, std::memory_order_release);
        *originalFuncOut = nextStub.code;

        const uint64_t handle = m_nextHandle++;
        chain.entries.insert(chain.entries.begin(), HookEntry{handle, pluginId, targetAddr, detourFunc, nextStub});
        m_handleIndex[handle] = targetAddr;

        // 原子切换入口桩，不二次调用 DobbyHook。
        chain.entryStub.target->store(detourFunc, std::memory_order_release);
        return handle;
    }

    // 首次 Hook 该目标函数：分配 entryStub 与 nextStub，只调用一次底层安装器。
    const StubSlot entryStub = allocateStubLocked();
    const StubSlot nextStub  = allocateStubLocked();
    if (!entryStub.code || !nextStub.code) return 0;

    entryStub.target->store(detourFunc, std::memory_order_release);
    nextStub.target->store(nullptr, std::memory_order_relaxed);
    *originalFuncOut = nextStub.code;

    // 直接让 Dobby 把原函数 trampoline 写入 nextStub.target，确保在 targetAddr 被
    // 改写完成前，任何并发进入 entryStub 的线程都能看到有效后继。
    const int rc = m_installer(targetAddr, entryStub.code, reinterpret_cast<void**>(nextStub.target));
    if (rc != 0) {
        *originalFuncOut = nullptr;
        return 0;
    }

    void* const baseTrampoline = nextStub.target->load(std::memory_order_acquire);
    const uint64_t handle      = m_nextHandle++;

    TargetChain chain;
    chain.entryStub      = entryStub;
    chain.baseTrampoline = baseTrampoline;
    chain.entries.push_back(HookEntry{handle, pluginId, targetAddr, detourFunc, nextStub});

    m_chains.emplace(targetAddr, std::move(chain));
    m_handleIndex[handle] = targetAddr;
    return handle;
}

int PluginHookRegistry::unhookByHandle(uint64_t handle) {
    if (handle == 0) return -1;
    std::lock_guard<std::mutex> lock(m_mutex);
    auto                        idxIt = m_handleIndex.find(handle);
    if (idxIt == m_handleIndex.end()) return -1;

    auto chainIt = m_chains.find(idxIt->second);
    if (chainIt == m_chains.end()) {
        m_handleIndex.erase(idxIt);
        return -1;
    }

    TargetChain& chain = chainIt->second;
    for (size_t i = 0; i < chain.entries.size(); ++i) {
        if (chain.entries[i].handle == handle) {
            unlinkEntryLocked(chain, i);
            return 0;
        }
    }
    m_handleIndex.erase(idxIt);
    return -1;
}

int PluginHookRegistry::unhookByTarget(const std::string& callerPluginId, void* targetAddr, void* detourFunc) {
    if (!targetAddr) return -1;
    std::lock_guard<std::mutex> lock(m_mutex);
    auto                        chainIt = m_chains.find(targetAddr);
    if (chainIt == m_chains.end()) return -1;

    TargetChain& chain = chainIt->second;
    if (detourFunc != nullptr) {
        // 优先匹配调用方属主，也兼容未知属主（旧插件或无法通过 dladdr 识别）的情况。
        for (size_t i = 0; i < chain.entries.size(); ++i) {
            if (chain.entries[i].detourFunc == detourFunc
                && (callerPluginId.empty() || chain.entries[i].pluginId == callerPluginId)) {
                unlinkEntryLocked(chain, i);
                return 0;
            }
        }
        for (size_t i = 0; i < chain.entries.size(); ++i) {
            if (chain.entries[i].detourFunc == detourFunc && chain.entries[i].pluginId.empty()) {
                unlinkEntryLocked(chain, i);
                return 0;
            }
        }
        return -1;
    }

    if (callerPluginId.empty()) return -1;
    size_t removed = 0;
    for (size_t i = chain.entries.size(); i > 0; --i) {
        if (chain.entries[i - 1].pluginId == callerPluginId) {
            unlinkEntryLocked(chain, i - 1);
            ++removed;
        }
    }
    return removed > 0 ? 0 : -1;
}

size_t PluginHookRegistry::unhookAllForPlugin(const std::string& pluginId) {
    if (pluginId.empty()) return 0;
    std::lock_guard<std::mutex> lock(m_mutex);
    size_t                      removed = 0;
    for (auto& kv : m_chains) {
        TargetChain& chain = kv.second;
        for (size_t i = chain.entries.size(); i > 0; --i) {
            if (chain.entries[i - 1].pluginId == pluginId) {
                unlinkEntryLocked(chain, i - 1);
                ++removed;
            }
        }
    }
    return removed;
}

size_t PluginHookRegistry::activeHookCount(void* targetAddr) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (targetAddr) {
        auto it = m_chains.find(targetAddr);
        return it != m_chains.end() ? it->second.entries.size() : 0;
    }
    size_t total = 0;
    for (const auto& kv : m_chains) {
        total += kv.second.entries.size();
    }
    return total;
}

} // namespace mod
