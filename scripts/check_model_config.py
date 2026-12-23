#!/usr/bin/env python3
"""Compile the production model config normalizer and verify defaults and legacy migrations.

Requires g++ and the xmake-installed nlohmann_json headers.
"""
import subprocess
import tempfile
from pathlib import Path

root = Path(__file__).resolve().parents[1]

source = r"""#include <cassert>
#include <cmath>
#include <iostream>
#include "chatbot/ModelConfig.h"

using json = nlohmann::json;
using namespace mod::chatbot;

int main() {
    // 1. Minimal/empty legacy model gets unified defaults
    {
        std::string warning;
        json m = normalizeModel(json::object(), "fallback-1", warning);
        assert(warning.empty());
        assert(m["id"] == "fallback-1");
        assert(m["name"] == "fallback-1");
        assert(m["apiProtocol"] == "chat_completions");
        assert(m["temperature"] == 0.7);
        assert(m["maxContextSize"] == 0);
        assert(m["reasoningEffort"] == "");
        assert(m["nativeWebSearchEnabled"] == false);
        assert(m["nativeWebSearchProvider"] == "auto");
        assert(m["deepseekAdapter"] == false);
        assert(m["proxyVisionPrompt"] == kDefaultProxyVisionPrompt);
        assert(m["capabilities"]["text"] == true);
        assert(m["capabilities"]["vision"] == false);
        assert(m["capabilities"]["nativeWebTools"] == false);
        assert(m["extraParams"] == json::object());
        // Idempotency
        assert(normalizeModel(m, "other", warning) == m);
    }

    // 2. Legacy capabilities array & unknown capability preserved
    {
        std::string warning;
        json raw{
            {"id", "legacy"},
            {"capabilities", json::array({"vision", "toolCall", "futureCap"})},
            {"webSearchEnabled", true},
            {"webSearchProvider", "xai"},
            {"temperature", 9.0},
            {"maxContextSize", -100},
            {"reasoningEffort", "invalid"},
            {"isNew", true},
            {"apiKeySet", true},
        };
        json m = normalizeModel(raw, "fb", warning);
        assert(m["capabilities"]["text"] == true);
        assert(m["capabilities"]["vision"] == true);
        assert(m["capabilities"]["toolCall"] == true);
        assert(m["capabilities"]["audio"] == false);
        assert(m["capabilities"]["futureCap"] == true);
        assert(m["nativeWebSearchEnabled"] == true);
        assert(m["nativeWebSearchProvider"] == "xai");
        assert(m["temperature"] == 2.0);
        assert(m["maxContextSize"] == 0);
        assert(m["reasoningEffort"] == "");
        assert(!m.contains("isNew") && !m.contains("apiKeySet"));
    }

    // 3. Temperature NaN/Inf clamping
    assert(clampTemperature(std::nan("")) == 0.7);
    assert(clampTemperature(std::numeric_limits<double>::infinity()) == 0.7);
    assert(clampTemperature(-1.5) == 0.0);
    assert(clampTemperature(3.5) == 2.0);

    // 4. extraParams: object, string, double-encoded string, invalid, oversized
    {
        json out;
        std::string err;
        assert(parseExtraParams(json{{"top_p", 0.9}}, out, err));
        assert(out["top_p"] == 0.9 && err.empty());

        assert(parseExtraParams(json(R"({"top_p":0.5})"), out, err));
        assert(out["top_p"] == 0.5 && err.empty());

        // Double-encoded string
        json dbl = json(R"({"a":1})").dump();
        assert(parseExtraParams(dbl, out, err));
        assert(out["a"] == 1);

        // Invalid JSON / non-object
        assert(!parseExtraParams(json("[1,2,3]"), out, err));
        assert(!err.empty());
        assert(!parseExtraParams(json("not-json"), out, err));
        assert(!err.empty());

        // Oversized
        json big{{"k", std::string(kModelExtraParamsMaxBytes + 10, 'x')}};
        assert(!parseExtraParams(big, out, err));
        assert(!err.empty());
    }

    // 5. normalizeModelsData: duplicate IDs, non-object entries, activeModelId fallback, warnings
    {
        json data{
            {"models", json::array({
                json{{"id", "dup"}, {"extraParams", "bad"}},
                "skip-me",
                json{{"id", "dup"}},
            })},
            {"activeModelId", "missing"}
        };
        std::map<std::string, std::string> warnings;
        normalizeModelsData(data, warnings);
        assert(data["models"].size() == 2);
        assert(data["models"][0]["id"] == "dup");
        assert(data["models"][1]["id"] == "dup-2");
        assert(data["activeModelId"] == "dup");
        assert(warnings.count("dup") == 1);
    }

    // 6. slugifyModelId
    assert(slugifyModelId("DeepSeek V4.1 Flash!!") == "deepseek-v4-1-flash");
    assert(slugifyModelId("中文") == "model");

    std::cout << "PASS: ModelConfig normalization, legacy migration, extraParams and ID deduplication verified\n";
    return 0;
}
"""

include = next(
    (Path.home() / ".xmake/packages/n/nlohmann_json").glob("**/include/nlohmann/json.hpp")
).parents[1]
with tempfile.TemporaryDirectory(prefix="penmods-model-config-test-") as directory:
    base = Path(directory)
    test_source = base / "test.cpp"
    executable = base / "test"
    test_source.write_text(source)
    subprocess.run(
        [
            "g++",
            "-std=c++17",
            "-O2",
            "-fPIC",
            f"-I{include}",
            f"-I{root / 'src'}",
            str(root / "src/chatbot/ModelConfig.cpp"),
            str(test_source),
            "-o",
            str(executable),
        ],
        check=True,
    )
    subprocess.run([str(executable)], check=True)
