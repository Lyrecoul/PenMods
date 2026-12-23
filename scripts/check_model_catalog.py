#!/usr/bin/env python3
"""Host-side unit tests for mod::chatbot::ModelCatalog."""

import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

TEST_CPP = r"""
#include "chatbot/ModelCatalog.h"

#include <cassert>
#include <iostream>
#include <string>

using namespace mod::chatbot;
using json = nlohmann::json;

namespace {

void testSeedAndRedaction() {
    ModelCatalog catalog;
    ModelCatalog::DefaultModelSeed seed;
    seed.id = "deepseek-flash";
    seed.endpoint = "https://api.deepseek.com/v1/chat/completions";
    seed.apiKey = "sk-super-secret";
    seed.modelId = "deepseek-flash";
    seed.temperature = 0.6;

    const bool created = catalog.initFromAiConfig(json::object(), seed);
    assert(created);
    assert(catalog.activeModelId() == "deepseek-flash");

    // Redaction across every read interface
    for (const std::string& view : {
             catalog.modelsJson(),
             catalog.modelSummariesJson(),
             catalog.modelDetailJson("deepseek-flash"),
             catalog.activeModelJson(),
         }) {
        assert(view.find("sk-super-secret") == std::string::npos);
        const json parsed = json::parse(view);
        if (parsed.contains("models")) {
            assert(parsed["models"][0]["apiKeySet"] == true);
            assert(!parsed["models"][0].contains("apiKey"));
        } else {
            assert(parsed["apiKeySet"] == true);
            assert(!parsed.contains("apiKey"));
        }
    }

    // Missing model detail returns missing=true
    const json missing = json::parse(catalog.modelDetailJson("does-not-exist"));
    assert(missing["missing"] == true);
    assert(missing["isActive"] == false);
    assert(missing["isNew"] == false);

    // New model template
    const json fresh = json::parse(catalog.modelDetailJson(""));
    assert(fresh["isNew"] == true);
    assert(fresh["isActive"] == false);
}

void testUpsertValidationAndPartialMerge() {
    ModelCatalog catalog;
    catalog.initFromAiConfig(json::object(), {"m1", "https://example.com/v1/chat/completions", "sk-keep", "gpt-4o", 0.7});

    // Reject oversized payload
    assert(!catalog.upsertModelJson(std::string(kModelJsonMaxBytes + 1, 'a')).ok);
    assert(!catalog.lastError().empty());

    // Reject invalid JSON
    assert(!catalog.upsertModelJson("{bad").ok);

    // Reject missing required fields
    assert(!catalog.upsertModelJson(R"({"name":"","endpoint":"https://x","modelId":"m"})").ok);
    assert(!catalog.upsertModelJson(R"({"name":"N","endpoint":"","modelId":"m"})").ok);
    assert(!catalog.upsertModelJson(R"({"name":"N","endpoint":"https://x","modelId":""})").ok);

    // Reject invalid extraParams
    assert(!catalog.upsertModelJson(R"({"name":"N","endpoint":"https://x","modelId":"m","extraParams":"[1,2]"})").ok);

    // Add new model with slug dedup
    const auto add1 = catalog.upsertModelJson(R"({
        "name": "My Model",
        "endpoint": "https://example.com/v1/chat/completions",
        "modelId": "my-model",
        "apiKey": "sk-2",
        "capabilities": {"vision": true, "pdf": true, "readUrl": true}
    })");
    assert(add1.ok && !add1.updated && !add1.activeAffected && add1.modelId == "my-model");

    const auto add2 = catalog.upsertModelJson(R"({
        "name": "My Model",
        "endpoint": "https://example.com/v1/chat/completions",
        "modelId": "my-model"
    })");
    assert(add2.ok && !add2.updated && add2.modelId == "my-model-2");

    // Partial update preserves stored apiKey and unsubmitted capabilities
    const auto upd = catalog.upsertModelJson(R"({
        "id": "my-model",
        "apiKey": "",
        "capabilities": {"vision": false, "toolCall": true}
    })");
    assert(upd.ok && upd.updated && !upd.activeAffected);
    const json* m = catalog.findModel("my-model");
    assert(m != nullptr);
    assert((*m)["apiKey"] == "sk-2");
    assert((*m)["capabilities"]["vision"] == false);
    assert((*m)["capabilities"]["toolCall"] == true);
    assert((*m)["capabilities"]["pdf"] == true);
    assert((*m)["capabilities"]["readUrl"] == true);

    // clearApiKey explicitly wipes stored key
    const auto cleared = catalog.upsertModelJson(R"({"id":"my-model","clearApiKey":true})");
    assert(cleared.ok && cleared.updated);
    assert((*catalog.findModel("my-model"))["apiKey"] == "");

    // Editing active model sets activeAffected=true
    const auto updActive = catalog.upsertModelJson(R"({"id":"m1","temperature":0.2})");
    assert(updActive.ok && updActive.updated && updActive.activeAffected);
    assert((*catalog.findModel("m1"))["apiKey"] == "sk-keep");
}

void testRemoveActiveAndProxyRefAndProjection() {
    ModelCatalog catalog;
    json aiCfg = {
        {"activeModelId", "a"},
        {"models", json::array({
            {{"id", "a"}, {"name", "A"}, {"endpoint", "https://e/a"}, {"modelId", "ma"}, {"proxyVisionModelId", "b"}},
            {{"id", "b"}, {"name", "B"}, {"endpoint", "https://e/b"}, {"modelId", "mb"}, {"proxyVisionModelId", "a"}},
        })},
    };
    assert(!catalog.initFromAiConfig(aiCfg, {}));

    // Active reasoningEffort update
    assert(catalog.setActiveReasoningEffort("high"));
    const auto proj = parseActiveModelConfig(*catalog.activeModel());
    assert(proj.modelId == "ma");
    assert(proj.reasoningEffort == "high");
    assert(proj.capText);

    // Removing missing model fails
    assert(!catalog.removeModel("nope").ok);

    // Removing active model switches to remaining model and clears dangling proxyVisionModelId
    const auto rem = catalog.removeModel("a");
    assert(rem.ok && rem.activeChanged && rem.hasNextActive && rem.clearedProxyVisionRef);
    assert(catalog.activeModelId() == "b");
    assert((*catalog.findModel("b"))["proxyVisionModelId"] == "");

    // Switch failure
    assert(!catalog.setActiveModel("missing"));
    assert(!catalog.lastError().empty());
}

} // namespace

int main() {
    testSeedAndRedaction();
    testUpsertValidationAndPartialMerge();
    testRemoveActiveAndProxyRefAndProjection();
    std::cout << "PASS: ModelCatalog CRUD, redaction, partial merge, proxy cleanup and projection verified\n";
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


def main() -> None:
    nlohmann_inc = find_nlohmann_include()
    with tempfile.TemporaryDirectory(prefix="penmods-model-catalog-") as tmp:
        tmp_path = Path(tmp)
        src = tmp_path / "test_model_catalog.cpp"
        bin_path = tmp_path / "test_model_catalog"
        src.write_text(TEST_CPP, encoding="utf-8")

        cmd = [
            "g++",
            "-std=c++17",
            "-O2",
            "-fPIC",
            "-Wall",
            "-Wextra",
            f"-I{ROOT / 'src'}",
            *nlohmann_inc,
            str(ROOT / "src/chatbot/ModelCatalog.cpp"),
            str(ROOT / "src/chatbot/ModelConfig.cpp"),
            str(src),
            "-o",
            str(bin_path),
        ]
        subprocess.run(cmd, check=True)
        subprocess.run([str(bin_path)], check=True)


if __name__ == "__main__":
    main()
