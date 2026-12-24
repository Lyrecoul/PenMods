#!/usr/bin/env python3
"""Host-side unit tests for mod::chatbot::PromptCatalog."""

import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

TEST_CPP = r"""
#include "chatbot/PromptCatalog.h"

#include <cassert>
#include <iostream>

using mod::chatbot::PromptCatalog;
using json = nlohmann::json;

namespace {

void testDefaultAndWrite() {
    PromptCatalog catalog;
    assert(catalog.initFromAiConfig(json::object(), "default text"));

    std::string active;
    assert(catalog.findActiveContent(&active));
    assert(active == "default text");

    const json activeJson = json::parse(catalog.activePromptJson());
    assert(activeJson["id"] == "default");
    assert(activeJson["name"] == "通用助手");
    assert(activeJson["content"] == "default text");
    assert(activeJson["isActive"] == true);

    json out = json::object();
    out["streaming"] = true;
    catalog.writeToAiConfig(out);
    assert(out["streaming"] == true);
    assert(out["activePromptId"] == "default");
    assert(out["prompts"].is_array() && out["prompts"].size() == 1);
}

void testLoadExistingConfig() {
    PromptCatalog catalog;
    const json aiCfg = {
        {"activePromptId", "tutor"},
        {"prompts", json::array({
            {{"id", "default"}, {"name", "A"}, {"content", "cA"}},
            {{"id", "tutor"}, {"name", "B"}, {"content", "cB"}},
        })},
    };
    assert(!catalog.initFromAiConfig(aiCfg, "ignored"));
    std::string active;
    assert(catalog.findActiveContent(&active));
    assert(active == "cB");
}

void testUpsertSelectRemove() {
    PromptCatalog catalog;
    catalog.initFromAiConfig(json::object(), "base");

    // Invalid inputs
    assert(!catalog.upsertPromptJson("{bad").ok);
    assert(!catalog.upsertPromptJson("[]").ok);
    assert(!catalog.upsertPromptJson(R"({"id":"","name":"x","content":"y"})").ok);
    assert(!catalog.upsertPromptJson(R"({"id":"p1","name":"","content":"y"})").ok);
    assert(!catalog.upsertPromptJson(R"({"id":123,"name":"x","content":"y"})").ok);

    // Add with non-string content -> empty string
    const auto added = catalog.upsertPromptJson(R"({"id":"p1","name":"Coder","content":42})");
    assert(added.ok && !added.updated && added.promptId == "p1");

    // Update in place
    const auto updated = catalog.upsertPromptJson(R"({"id":"p1","name":"Coder2","content":"code help"})");
    assert(updated.ok && updated.updated && updated.promptId == "p1");

    // Adding/updating does not change active prompt
    std::string active;
    assert(catalog.findActiveContent(&active));
    assert(active == "base");

    // Select missing vs existing
    assert(!catalog.setActivePrompt("missing").ok);
    const auto selected = catalog.setActivePrompt("p1");
    assert(selected.ok && selected.activeContent == "code help");
    assert(catalog.findActiveContent(&active) && active == "code help");

    // Remove missing
    assert(!catalog.removePrompt("missing").ok);

    // Remove non-active
    assert(catalog.upsertPromptJson(R"({"id":"p2","name":"Writer","content":"write"})").ok);
    const auto rmNonActive = catalog.removePrompt("p2");
    assert(rmNonActive.ok && !rmNonActive.activeChanged);

    // Remove active falls back to first remaining ("default")
    const auto rmActive = catalog.removePrompt("p1");
    assert(rmActive.ok && rmActive.activeChanged && rmActive.newActiveContent == "base");
    assert(catalog.findActiveContent(&active) && active == "base");

    // Remove last item leaves no active match
    const auto rmLast = catalog.removePrompt("default");
    assert(rmLast.ok && !rmLast.activeChanged);
    assert(catalog.activePromptJson() == "{}");
    assert(!catalog.findActiveContent(&active));
}

} // namespace

int main() {
    testDefaultAndWrite();
    testLoadExistingConfig();
    testUpsertSelectRemove();
    std::cout << "PASS: PromptCatalog init/write/upsert/select/remove verified\n";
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
    with tempfile.TemporaryDirectory(prefix="penmods-prompt-catalog-") as tmp:
        tmp_path = Path(tmp)
        src = tmp_path / "test_prompt_catalog.cpp"
        bin_path = tmp_path / "test_prompt_catalog"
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
            str(ROOT / "src/chatbot/PromptCatalog.cpp"),
            str(src),
            "-o",
            str(bin_path),
        ]
        subprocess.run(cmd, check=True)
        subprocess.run([str(bin_path)], check=True)


if __name__ == "__main__":
    main()
