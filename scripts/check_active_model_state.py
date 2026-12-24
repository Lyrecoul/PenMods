#!/usr/bin/env python3
"""Host-side unit tests for mod::chatbot::ActiveModelState."""

import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

TEST_CPP = r"""
#include "chatbot/ActiveModelState.h"

#include <cassert>
#include <iostream>

using namespace mod::chatbot;
using json = nlohmann::json;

namespace {

void testDefaultsAndReasoningEffort() {
    ActiveModelState state;
    assert(state.apiEndpoint() == "https://api.deepseek.com/v1/chat/completions");
    assert(state.model() == "deepseek-flash");
    assert(state.apiProtocol() == "chat_completions");
    assert(state.capText());
    assert(!state.capVision());
    assert(!state.usesResponsesApi());
    assert(!state.deepseekAdapterActive());

    assert(ActiveModelState::isValidReasoningEffort(""));
    assert(ActiveModelState::isValidReasoningEffort("xhigh"));
    assert(!ActiveModelState::isValidReasoningEffort("turbo"));
    assert(!state.setReasoningEffort("turbo"));
    assert(state.setReasoningEffort("high"));
    assert(state.reasoningEffort() == "high");
    assert(!state.setReasoningEffort("high")); // unchanged
}

void testDeepSeekGatingAndProxyFlags() {
    ActiveModelState state;
    const json official = {
        {"endpoint", "https://api.deepseek.com/v1/chat/completions"},
        {"apiKey", "sk-1"},
        {"modelId", "deepseek-flash"},
        {"apiProtocol", "chat_completions"},
        {"deepseekAdapter", true},
        {"proxyVisionModelId", "v1"},
        {"proxyVisionPrompt", "read it"},
        {"extraParams", {{"top_p", 0.9}}},
        {"capabilities", {
            {"text", true},
            {"audio", true},
            {"imageGeneration", true},
            {"toolCall", true},
            {"nativeWebTools", true},
            {"fileParsing", true},
            {"sessionTitle", true},
            {"metaMarker", true},
        }},
    };
    const auto r1 = state.applyModelConfig(official);
    assert(r1.accountChanged && r1.proxyVisionChanged);
    assert(state.deepseekAdapterActive());
    assert(state.deepseekWebToolsActive());
    assert(state.deepseekSessionTitleActive());
    assert(state.fileParsingActive());
    assert(state.deepseekCitationStrippingActive());
    assert(!state.capAudio());
    assert(!state.capImageGeneration());
    assert(state.nativeSearchActive());
    assert(!state.searchToolAvailable(true, true));
    assert(state.capPdf());

    // Build request options
    const auto opts = state.buildChatRequestOptions(
        true, true, true, true, true, false, mod::shell::ToolMode::Off, true, false
    );
    assert(opts.injectTools);
    assert(opts.deepseekAdapter);
    assert(opts.capMetaMarker);
    assert(opts.requestNativeTitle);
    assert(opts.extraParams.contains("top_p"));

    // Proxy endpoint disables DeepSeek adapter even with flag set
    json thirdParty = official;
    thirdParty["endpoint"] = "https://proxy.example.com/v1/chat/completions";
    const auto r2 = state.applyModelConfig(thirdParty);
    assert(r2.accountChanged && !r2.proxyVisionChanged);
    assert(!state.deepseekAdapterActive());
    assert(!state.deepseekWebToolsActive());
    assert(!state.deepseekSessionTitleActive());
    assert(!state.fileParsingActive());
    assert(state.capAudio());
    assert(state.capImageGeneration());
    assert(!state.nativeSearchActive());
    assert(state.searchToolAvailable(true, true));
    assert(state.sanitizeAnswerText("x[citation:1]") == "x[citation:1]");

    assert(!state.clearProxyVisionModelIdIfMatches("other"));
    assert(state.clearProxyVisionModelIdIfMatches("v1"));
    assert(state.proxyVisionModelId().isEmpty());
}

void testResponsesNativeSearch() {
    ActiveModelState state;
    state.applyModelConfig(json{
        {"endpoint", "https://api.openai.com/v1/responses"},
        {"apiKey", "sk-o"},
        {"modelId", "gpt-5"},
        {"apiProtocol", "responses"},
        {"nativeWebSearchEnabled", true},
        {"capabilities", {{"toolCall", true}, {"imageGeneration", true}}},
    });
    assert(state.usesResponsesApi());
    assert(state.nativeSearchActive());
    assert(!state.searchToolAvailable(true, true));

    const auto opts = state.buildChatRequestOptions(
        true, false, false, false, false, false, mod::shell::ToolMode::Off, false, false
    );
    assert(opts.injectTools); // imageGeneration on responses API
}

} // namespace

int main() {
    testDefaultsAndReasoningEffort();
    testDeepSeekGatingAndProxyFlags();
    testResponsesNativeSearch();
    std::cout << "PASS: ActiveModelState defaults, adapter gating, capability derivation and request options verified\n";
    return 0;
}
"""


def find_nlohmann_include() -> list[str]:
    candidates = [Path.home() / ".xmake" / "packages" / "n" / "nlohmann_json"]
    for base in candidates:
        if not base.exists():
            continue
        for inc in sorted(base.glob("*/*/include"), reverse=True):
            if (inc / "nlohmann" / "json.hpp").exists():
                return [f"-I{inc}"]
    if Path("/usr/include/nlohmann/json.hpp").exists():
        return []
    raise RuntimeError("nlohmann/json.hpp not found; install nlohmann-json or run xmake f first")


def pkg_flags(*args: str) -> list[str]:
    return subprocess.check_output(["pkg-config", *args, "Qt5Core", "Qt5Network"], text=True).split()


def main() -> None:
    nlohmann_inc = find_nlohmann_include()
    with tempfile.TemporaryDirectory(prefix="penmods-active-model-state-") as tmp:
        tmp_path = Path(tmp)
        src = tmp_path / "test_active_model_state.cpp"
        bin_path = tmp_path / "test_active_model_state"
        src.write_text(TEST_CPP, encoding="utf-8")

        cmd = [
            "g++",
            "-std=c++17",
            "-fPIC",
            "-Wall",
            "-Wextra",
            f"-I{ROOT / 'src'}",
            *nlohmann_inc,
            *pkg_flags("--cflags"),
            str(ROOT / "src/chatbot/ActiveModelState.cpp"),
            str(ROOT / "src/chatbot/ModelCatalog.cpp"),
            str(ROOT / "src/chatbot/ModelConfig.cpp"),
            str(ROOT / "src/chatbot/RequestBuilder.cpp"),
            str(ROOT / "src/chatbot/MessageSanitizer.cpp"),
            str(ROOT / "src/chatbot/ToolRegistry.cpp"),
            str(ROOT / "src/chatbot/ContextBudget.cpp"),
            str(ROOT / "src/chatbot/StreamParser.cpp"),
            str(ROOT / "src/chatbot/StreamText.cpp"),
            str(ROOT / "src/shell/ShellCommandPolicy.cpp"),
            str(src),
            "-o",
            str(bin_path),
            *pkg_flags("--libs"),
        ]
        subprocess.run(cmd, check=True)
        subprocess.run([str(bin_path)], check=True)


if __name__ == "__main__":
    main()
