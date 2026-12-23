#!/usr/bin/env python3
"""Host-side unit tests for mod::chatbot::ToolRegistry."""

import os
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

TEST_CPP = r"""
#include "chatbot/ToolRegistry.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonObject>
#include <cassert>
#include <iostream>

using namespace mod::chatbot;
using mod::shell::ToolMode;

namespace {

bool hasToolType(const QJsonArray& tools, const QString& type) {
    for (const auto& v : tools) {
        if (v.toObject().value("type").toString() == type) return true;
    }
    return false;
}

QJsonObject findFunction(const QJsonArray& tools, const QString& name, bool responses) {
    for (const auto& v : tools) {
        const auto obj = v.toObject();
        if (responses) {
            if (obj.value("type").toString() == "function" && obj.value("name").toString() == name) return obj;
        } else {
            const auto fn = obj.value("function").toObject();
            if (obj.value("type").toString() == "function" && fn.value("name").toString() == name) return fn;
        }
    }
    return {};
}

QJsonObject findByType(const QJsonArray& tools, const QString& type) {
    for (const auto& v : tools) {
        const auto obj = v.toObject();
        if (obj.value("type").toString() == type) return obj;
    }
    return {};
}

void testEmptyDoesNotInject() {
    ToolRegistryOptions opts;
    QJsonObject body;
    injectToolDefinitions(body, opts);
    assert(!body.contains("tools"));
    assert(!body.contains("tool_choice"));
}

void testChatCompletionsTools() {
    ToolRegistryOptions opts;
    opts.usesResponsesApi = false;
    opts.nativeSearchActive = true;
    opts.nativeSearchEnabled = true;
    opts.capImageGeneration = true; // responses-only, must not appear here
    opts.searchToolAvailable = true;
    opts.toolsEnabled = true;
    opts.capToolCall = true;
    opts.shellMode = ToolMode::Confirm;

    QJsonObject body;
    injectToolDefinitions(body, opts);
    assert(body.value("tool_choice").toString() == "auto");
    const auto tools = body.value("tools").toArray();
    assert(hasToolType(tools, "web_search"));
    assert(!hasToolType(tools, "image_generation"));

    const auto searchFn = findFunction(tools, "web_search", false);
    assert(!searchFn.isEmpty());
    assert(searchFn.value("parameters").toObject().value("required").toArray().at(0).toString() == "query");

    const auto shellFn = findFunction(tools, "shell_exec", false);
    assert(!shellFn.isEmpty());
    assert(shellFn.value("description").toString().contains("Requires user approval"));
}

void testResponsesApiFormat() {
    ToolRegistryOptions opts;
    opts.usesResponsesApi = true;
    opts.capImageGeneration = true;
    opts.searchToolAvailable = true;
    opts.toolsEnabled = true;
    opts.capToolCall = true;
    opts.shellMode = ToolMode::Full;

    const auto tools = buildToolDefinitions(opts);
    assert(hasToolType(tools, "image_generation"));
    const auto searchFn = findFunction(tools, "web_search", true);
    assert(!searchFn.isEmpty());
    const auto shellFn = findFunction(tools, "shell_exec", true);
    assert(!shellFn.isEmpty());
    assert(shellFn.value("description").toString().contains("full application privileges"));
}

void testDeepSeekAdapterMutualExclusionAndAnthropicNames() {
    ToolRegistryOptions opts;
    opts.usesResponsesApi = true;
    opts.deepseekAdapter = true;
    opts.anthropicEndpoint = false;
    opts.capNativeWebTools = true;
    opts.nativeSearchEnabled = true;
    opts.nativeSearchActive = true;
    opts.capReadUrl = true;
    opts.capImageGeneration = true;

    auto tools = buildToolDefinitions(opts);
    assert(tools.size() == 2);
    assert(!findByType(tools, "deepseek_web_search").isEmpty());
    assert(!findByType(tools, "deepseek_web_search").contains("name"));
    assert(!findByType(tools, "deepseek_read_url").isEmpty());
    assert(!findByType(tools, "deepseek_read_url").contains("name"));
    assert(!hasToolType(tools, "web_search"));
    assert(!hasToolType(tools, "image_generation"));

    opts.anthropicEndpoint = true;
    tools = buildToolDefinitions(opts);
    assert(findByType(tools, "deepseek_web_search").value("name").toString() == "deepseek_web_search");
    assert(findByType(tools, "deepseek_read_url").value("name").toString() == "deepseek_read_url");
}

void testShellModesAndGating() {
    ToolRegistryOptions opts;
    opts.toolsEnabled = false;
    opts.capToolCall = true;
    opts.shellMode = ToolMode::Confirm;
    opts.searchToolAvailable = true;
    auto tools = buildToolDefinitions(opts);
    // toolsEnabled only gates local shell_exec, not search.
    assert(!findFunction(tools, "web_search", false).isEmpty());
    assert(findFunction(tools, "shell_exec", false).isEmpty());

    opts.toolsEnabled = true;
    opts.capToolCall = false;
    assert(findFunction(buildToolDefinitions(opts), "shell_exec", false).isEmpty());

    opts.capToolCall = true;
    opts.shellMode = ToolMode::Off;
    assert(findFunction(buildToolDefinitions(opts), "shell_exec", false).isEmpty());

    opts.shellMode = ToolMode::Automatic;
    assert(findFunction(buildToolDefinitions(opts), "shell_exec", false)
               .value("description").toString().contains("read-only web-fetch policy"));

    opts.shellMode = ToolMode::Restricted;
    assert(findFunction(buildToolDefinitions(opts), "shell_exec", false)
               .value("description").toString().contains("UID 65533"));
}

void testEvaluateToolCallDispatch() {
    auto makeCall = [](const QString& id, const QString& name, const QString& args) {
        return QJsonObject{
            {"id", id},
            {"type", "function"},
            {"function", QJsonObject{{"name", name}, {"arguments", args}}},
        };
    };

    ToolCallDispatchContext ctx;
    ctx.toolsEnabled = true;
    ctx.capToolCall = true;
    ctx.searchToolAvailable = true;
    ctx.shellToolEnabled = true;
    ctx.shellPolicy.mode = ToolMode::Confirm;

    // Invalid ID / malformed JSON / empty arg
    assert(evaluateToolCallDispatch(ctx, makeCall("c1", "web_search", R"({"query":"x"})"), true).action ==
           ToolCallDispatchAction::Reject);
    assert(evaluateToolCallDispatch(ctx, makeCall("c1", "web_search", "bad"), false).action ==
           ToolCallDispatchAction::Reject);
    assert(evaluateToolCallDispatch(ctx, makeCall("c1", "web_search", R"({"query":"   "})"), false).action ==
           ToolCallDispatchAction::Reject);

    // toolsEnabled=false blocks shell_exec but allows web_search
    ctx.toolsEnabled = false;
    assert(evaluateToolCallDispatch(ctx, makeCall("c1", "web_search", R"({"query":"news"})"), false).action ==
           ToolCallDispatchAction::WebSearch);
    const auto shellOff = evaluateToolCallDispatch(ctx, makeCall("c2", "shell_exec", R"({"command":"ls"})"), false);
    assert(shellOff.action == ToolCallDispatchAction::Reject && shellOff.isShell && shellOff.failure.contains("已被用户关闭"));

    // Disabled search / shell
    ctx.toolsEnabled = true;
    ctx.searchToolAvailable = false;
    assert(evaluateToolCallDispatch(ctx, makeCall("c1", "web_search", R"({"query":"news"})"), false).action ==
           ToolCallDispatchAction::Reject);
    ctx.shellToolEnabled = false;
    assert(evaluateToolCallDispatch(ctx, makeCall("c2", "shell_exec", R"({"command":"ls"})"), false).action ==
           ToolCallDispatchAction::Reject);

    // Confirm mode asks user
    ctx.shellToolEnabled = true;
    ctx.shellPolicy.mode = ToolMode::Confirm;
    assert(evaluateToolCallDispatch(ctx, makeCall("c2", "shell_exec", R"({"command":"ls"})"), false).action ==
           ToolCallDispatchAction::ShellConfirm);

    // Automatic mode rejects arbitrary command
    ctx.shellPolicy.mode = ToolMode::Automatic;
    assert(evaluateToolCallDispatch(ctx, makeCall("c2", "shell_exec", R"({"command":"rm -rf /tmp/x"})"), false).action ==
           ToolCallDispatchAction::Reject);

    // Full mode auto-enqueues
    ctx.shellPolicy.mode = ToolMode::Full;
    assert(evaluateToolCallDispatch(ctx, makeCall("c2", "shell_exec", R"({"command":"ls"})"), false).action ==
           ToolCallDispatchAction::ShellAutoEnqueue);
}

} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    testEmptyDoesNotInject();
    testChatCompletionsTools();
    testResponsesApiFormat();
    testDeepSeekAdapterMutualExclusionAndAnthropicNames();
    testShellModesAndGating();
    testEvaluateToolCallDispatch();
    std::cout << "check_tool_registry: PASS\n";
    return 0;
}
"""


def pkg_flags(*args: str) -> list[str]:
    return subprocess.check_output(["pkg-config", *args, "Qt5Core"], text=True).split()


def main() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        tmp_path = Path(tmp)
        src = tmp_path / "test_tool_registry.cpp"
        bin_path = tmp_path / "test_tool_registry"
        src.write_text(TEST_CPP, encoding="utf-8")

        cmd = [
            "g++",
            "-std=c++17",
            "-fPIC",
            "-Wall",
            "-Wextra",
            f"-I{ROOT / 'src'}",
            *pkg_flags("--cflags"),
            str(ROOT / "src/chatbot/ToolRegistry.cpp"),
            str(ROOT / "src/shell/ShellCommandPolicy.cpp"),
            str(src),
            "-o",
            str(bin_path),
            *pkg_flags("--libs"),
        ]
        env = dict(os.environ)
        subprocess.run(cmd, check=True, env=env)
        subprocess.run([str(bin_path)], check=True, env=env)


if __name__ == "__main__":
    main()
