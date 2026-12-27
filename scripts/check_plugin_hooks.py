#!/usr/bin/env python3
"""Host-side unit tests for PluginHookAPI v2 ABI layout and PluginHookRegistry.

Compiles src/plugin/PluginHookRegistry.cpp directly with host g++ (zero Qt/Dobby deps)
and exercises single hooks, 3-plugin chains, arbitrary-order unhook, re-hooking,
owner-scoped unhookByTarget, unhookAllForPlugin, and duplicate rejection.
"""
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

TEST_SOURCE = r"""#include <cassert>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

#include "plugin/PluginHookRegistry.h"
#include "plugin/PluginSDK.h"

// ABI v1 / v2 layout guarantees
static_assert(PLUGIN_HOOK_ABI_VERSION == 2u, "expected PLUGIN_HOOK_ABI_VERSION == 2");
static_assert(offsetof(PluginHookAPI, querySymbol) == 0, "querySymbol offset changed");
static_assert(offsetof(PluginHookAPI, hookFunction) == sizeof(void*), "hookFunction offset changed");
static_assert(offsetof(PluginHookAPI, structSize) == 2 * sizeof(void*), "structSize offset mismatch");
static_assert(offsetof(PluginHookAPI, abiVersion) == 2 * sizeof(void*) + 4, "abiVersion offset mismatch");

using IntFn = int (*)(int);

static std::vector<std::string> g_trace;

static int origTarget1(int x) {
    g_trace.push_back("orig1");
    return x + 1;
}

static int origTarget2(int x) {
    g_trace.push_back("orig2");
    return x + 100;
}

// Simulated inline-hook target dispatch slots (mirrors Dobby redirecting target -> replace).
static void* g_t1_entry = reinterpret_cast<void*>(&origTarget1);
static void* g_t2_entry = reinterpret_cast<void*>(&origTarget2);
static int   g_t1_installs = 0;
static int   g_t2_installs = 0;

static int callTarget1(int x) {
    return reinterpret_cast<IntFn>(g_t1_entry)(x);
}

static int callTarget2(int x) {
    return reinterpret_cast<IntFn>(g_t2_entry)(x);
}

static int mockInstaller(void* target, void* replace, void** originOut) {
    if (target == reinterpret_cast<void*>(&origTarget1)) {
        ++g_t1_installs;
        *originOut = g_t1_entry;
        g_t1_entry = replace;
        return 0;
    }
    if (target == reinterpret_cast<void*>(&origTarget2)) {
        ++g_t2_installs;
        *originOut = g_t2_entry;
        g_t2_entry = replace;
        return 0;
    }
    return -1;
}

static IntFn g_origA1 = nullptr;
static IntFn g_origB1 = nullptr;
static IntFn g_origC1 = nullptr;
static IntFn g_origA2 = nullptr;
static IntFn g_origB2 = nullptr;

static int detourA1(int x) {
    g_trace.push_back("A1");
    return g_origA1(x) + 10;
}
static int detourB1(int x) {
    g_trace.push_back("B1");
    return g_origB1(x) + 20;
}
static int detourC1(int x) {
    g_trace.push_back("C1");
    return g_origC1(x) + 30;
}
static int detourA2(int x) {
    g_trace.push_back("A2");
    return g_origA2(x) + 2;
}
static int detourB2(int x) {
    g_trace.push_back("B2");
    return g_origB2(x) + 3;
}

static void expectTrace(const std::vector<std::string>& expected, const char* label) {
    if (g_trace != expected) {
        std::cerr << "FAIL [" << label << "]: got [";
        for (size_t i = 0; i < g_trace.size(); ++i) {
            if (i) std::cerr << ", ";
            std::cerr << g_trace[i];
        }
        std::cerr << "] expected [";
        for (size_t i = 0; i < expected.size(); ++i) {
            if (i) std::cerr << ", ";
            std::cerr << expected[i];
        }
        std::cerr << "]\n";
        std::abort();
    }
    g_trace.clear();
}

int main() {
    mod::PluginHookRegistry reg;
    reg.setInstaller(&mockInstaller);

    void* t1 = reinterpret_cast<void*>(&origTarget1);
    void* t2 = reinterpret_cast<void*>(&origTarget2);

    // 1. Single hook install -> call -> unhook -> direct call
    uint64_t hA = reg.installHook("pluginA", t1, reinterpret_cast<void*>(&detourA1), reinterpret_cast<void**>(&g_origA1));
    assert(hA != 0 && g_t1_installs == 1 && reg.activeHookCount(t1) == 1);
    assert(callTarget1(5) == 16);
    expectTrace({"A1", "orig1"}, "single-hook");

    // Duplicate active (target, detour) must be rejected
    void* dummyOrig = nullptr;
    assert(reg.installHook("pluginA", t1, reinterpret_cast<void*>(&detourA1), &dummyOrig) == 0);
    assert(reg.activeHookCount(t1) == 1);

    assert(reg.unhookByHandle(hA) == 0);
    assert(reg.unhookByHandle(hA) != 0);
    assert(reg.activeHookCount(t1) == 0);
    assert(callTarget1(5) == 6);
    expectTrace({"orig1"}, "single-unhook");

    // 2. Re-hook after empty + 3-plugin chain: C -> B -> A -> orig
    hA = reg.installHook("pluginA", t1, reinterpret_cast<void*>(&detourA1), reinterpret_cast<void**>(&g_origA1));
    uint64_t hB = reg.installHook("pluginB", t1, reinterpret_cast<void*>(&detourB1), reinterpret_cast<void**>(&g_origB1));
    uint64_t hC = reg.installHook("pluginC", t1, reinterpret_cast<void*>(&detourC1), reinterpret_cast<void**>(&g_origC1));
    assert(hA != 0 && hB != 0 && hC != 0);
    assert(g_t1_installs == 1); // underlying hook installed exactly once
    assert(reg.activeHookCount(t1) == 3);
    assert(callTarget1(0) == 61);
    expectTrace({"C1", "B1", "A1", "orig1"}, "chain-ABC");

    // Unhook middle (B): C -> A -> orig
    assert(reg.unhookByHandle(hB) == 0);
    assert(callTarget1(0) == 41);
    expectTrace({"C1", "A1", "orig1"}, "chain-AC");

    // Unhook tail (A): C -> orig
    assert(reg.unhookByHandle(hA) == 0);
    assert(callTarget1(0) == 31);
    expectTrace({"C1", "orig1"}, "chain-C");

    // Unhook head (C): orig directly
    assert(reg.unhookByHandle(hC) == 0);
    assert(callTarget1(0) == 1);
    expectTrace({"orig1"}, "chain-empty");

    // 3. unhookAllForPlugin across multiple targets without breaking other plugins
    assert(reg.installHook("pluginA", t1, reinterpret_cast<void*>(&detourA1), reinterpret_cast<void**>(&g_origA1)) != 0);
    assert(reg.installHook("pluginB", t1, reinterpret_cast<void*>(&detourB1), reinterpret_cast<void**>(&g_origB1)) != 0);
    assert(reg.installHook("pluginA", t2, reinterpret_cast<void*>(&detourA2), reinterpret_cast<void**>(&g_origA2)) != 0);
    assert(reg.installHook("pluginB", t2, reinterpret_cast<void*>(&detourB2), reinterpret_cast<void**>(&g_origB2)) != 0);
    assert(g_t1_installs == 1 && g_t2_installs == 1);
    assert(reg.activeHookCount() == 4);

    assert(reg.unhookAllForPlugin("pluginA") == 2);
    assert(reg.activeHookCount() == 2);
    assert(callTarget1(0) == 21);
    expectTrace({"B1", "orig1"}, "after-unload-A-t1");
    assert(callTarget2(0) == 103);
    expectTrace({"B2", "orig2"}, "after-unload-A-t2");

    // 4. unhookByTarget: owner-scoped nullptr and explicit detour
    assert(reg.unhookByTarget("pluginA", t1, nullptr) != 0);
    assert(reg.unhookByTarget("pluginB", t1, nullptr) == 0);
    assert(reg.unhookByTarget("pluginB", t2, reinterpret_cast<void*>(&detourB2)) == 0);
    assert(reg.activeHookCount() == 0);
    assert(callTarget1(0) == 1);
    expectTrace({"orig1"}, "final-t1");
    assert(callTarget2(0) == 100);
    expectTrace({"orig2"}, "final-t2");

    // 5. Module base ownership registration
    int fakeBaseA = 0, fakeBaseB = 0;
    reg.registerPluginModule("pluginA", &fakeBaseA);
    reg.registerPluginModule("pluginB", &fakeBaseB);
    assert(reg.resolvePluginByModuleBase(&fakeBaseA) == "pluginA");
    assert(reg.resolvePluginByModuleBase(&fakeBaseB) == "pluginB");
    reg.unregisterPluginModule("pluginA");
    assert(reg.resolvePluginByModuleBase(&fakeBaseA).empty());

    std::cout << "check_plugin_hooks: OK (ABI v2, chain unhook, re-hook, owner cleanup)\n";
    return 0;
}
"""


def main():
    with tempfile.TemporaryDirectory(prefix="penmods-hook-test-") as tmp:
        base = Path(tmp)
        test_cpp = base / "test.cpp"
        binary = base / "test"
        test_cpp.write_text(TEST_SOURCE, encoding="utf-8")
        subprocess.run(
            [
                "g++",
                "-std=c++17",
                "-O2",
                "-Wall",
                "-Wextra",
                f"-I{ROOT / 'src'}",
                str(ROOT / "src/plugin/PluginHookRegistry.cpp"),
                str(test_cpp),
                "-o",
                str(binary),
            ],
            check=True,
        )
        subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    main()
