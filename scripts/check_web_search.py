#!/usr/bin/env python3
"""Host-side unit tests for mod::chatbot::WebSearchService."""

import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

TEST_CPP = r"""
#include "chatbot/WebSearchService.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <cassert>
#include <iostream>

using namespace mod::chatbot;
using json = nlohmann::json;

namespace {

void testLegacyMigrationAndRoundTrip() {
    // 1. Legacy ai.tavily migrates once when ai.search is empty
    {
        json aiCfg = {
            {"tavily", {
                {"api_key", "tv-legacy-key"},
                {"search_depth", "basic"},
                {"max_results", 99},
                {"enabled", true},
            }}
        };
        bool migrated = false;
        const auto cfg = loadWebSearchConfig(aiCfg, &migrated);
        assert(migrated);
        assert(cfg.provider == "tavily");
        assert(cfg.enabled);
        assert(cfg.tavilyKey == "tv-legacy-key");
        assert(cfg.tavilyDepth == "basic");
        assert(cfg.count == 50); // clamped

        json written = json::object();
        writeWebSearchConfig(written, cfg);
        assert(written["search"]["provider"] == "tavily");
        assert(written["search"]["tavily_api_key"] == "tv-legacy-key");
        assert(written["tavily"]["api_key"] == "tv-legacy-key");
        assert(written["tavily"]["enabled"] == true);
        assert(written["tavily"]["max_results"] == 50);
    }

    // 2. Existing ai.search prevents legacy overwrite
    {
        json aiCfg = {
            {"search", {
                {"provider", "deepseek"},
                {"enabled", true},
                {"count", 0},
                {"max_chars", 100},
                {"deepseek_base_url", "   "},
            }},
            {"tavily", {
                {"api_key", "should-not-migrate"},
                {"enabled", true},
            }}
        };
        bool migrated = false;
        const auto cfg = loadWebSearchConfig(aiCfg, &migrated);
        assert(!migrated);
        assert(cfg.provider == "deepseek");
        assert(cfg.tavilyKey.isEmpty());
        assert(cfg.count == 1);
        assert(cfg.maxChars == 500);
        assert(cfg.deepseekBaseUrl == "https://api.deepseek.com");
    }

    // 3. Invalid provider falls back to off
    {
        json aiCfg = {{"search", {{"provider", "unknown_provider"}}}};
        const auto cfg = loadWebSearchConfig(aiCfg);
        assert(cfg.provider == "off");
    }
}

void testConfigJsonAndKeys() {
    WebSearchConfig cfg;
    assert(!applyWebSearchConfigJson("not json", cfg));
    assert(applyWebSearchConfigJson(
        R"({"nativeEnabled":false,"provider":"deepseek","enabled":true,"count":12,"needContent":true,"deepseekBaseUrl":"  "})",
        cfg));
    assert(!cfg.nativeEnabled);
    assert(cfg.provider == "deepseek");
    assert(cfg.enabled && cfg.count == 12 && cfg.needContent);
    assert(cfg.deepseekBaseUrl == "https://api.deepseek.com");

    // Fallback API key used when deepseekKey is empty
    assert(isWebSearchConfigured(cfg, "sk-main"));
    assert(!isWebSearchConfigured(cfg, ""));
    assert(resolveEffectiveSearchKey(cfg, "sk-main") == "sk-main");

    cfg.deepseekKey = "sk-search";
    assert(resolveEffectiveSearchKey(cfg, "sk-main") == "sk-search");

    const QString dumped = webSearchConfigToJson(cfg);
    assert(dumped.contains("deepseek"));
    assert(dumped.contains("sk-search"));

    // Legacy Tavily JSON update enables provider=tavily when previously off
    WebSearchConfig tv;
    assert(applyTavilyConfigJson(R"({"apiKey":"tv-1","searchDepth":"basic","maxResults":8,"enabled":true})", tv));
    assert(tv.provider == "tavily" && tv.enabled && tv.tavilyKey == "tv-1" && tv.count == 8);
    assert(isWebSearchConfigured(tv, ""));
    const QString tvJson = tavilyConfigToJson(tv);
    assert(tvJson.contains("tv-1"));
    assert(tvJson.contains("basic"));
}

void testUrlAndErrors() {
    assert(resolveDeepSeekSearchUrl("https://api.deepseek.com").toString() ==
           "https://api.deepseek.com/v1/tools/search");
    assert(resolveDeepSeekSearchUrl("https://api.deepseek.com///").toString() ==
           "https://api.deepseek.com/v1/tools/search");
    assert(resolveDeepSeekSearchUrl("https://proxy.example.com/v1").toString() ==
           "https://proxy.example.com/v1/tools/search");
    assert(resolveDeepSeekSearchUrl("https://proxy.example.com/v1/").toString() ==
           "https://proxy.example.com/v1/tools/search");

    assert(isRetryableSearchStatus(408));
    assert(isRetryableSearchStatus(429));
    assert(isRetryableSearchStatus(500));
    assert(isRetryableSearchStatus(503));
    assert(!isRetryableSearchStatus(400));
    assert(!isRetryableSearchStatus(401));
    assert(!isRetryableSearchStatus(404));

    assert(extractDeepSeekSearchError(400, R"({"error":{"message":"bad query"}})", "net err") == "bad query");
    assert(extractDeepSeekSearchError(401, "", "net err").contains("API Key"));
    assert(extractDeepSeekSearchError(402, "", "net err").contains("余额不足"));
    assert(extractDeepSeekSearchError(429, "", "net err").contains("频繁"));
    assert(extractDeepSeekSearchError(502, "not json", "Bad Gateway") == "Bad Gateway");
}

void testFormatSearchResults() {
    assert(formatSearchResults("empty", QJsonArray{}, true, 6000).isEmpty());
    assert(formatSearchResults("skip", QJsonArray{QJsonObject{{"title", "no url or body"}}}, true, 6000).isEmpty());

    QJsonArray results;
    results.append(QJsonObject{
        {"title", "First"},
        {"url", "https://example.com/1"},
        {"summary", QString("line1\nline2 ") + QString(900, 'a')},
        {"published_date", "2026-12-01"},
        {"site_name", "Example"},
        {"content", QString(1600, 'c')},
    });
    results.append(QJsonObject{
        {"url", "https://example.com/2"},
        {"snippet", "snippet text"},
        {"date", "2026-12-02"},
    });

    const QString out = formatSearchResults("qt test", results, true, 6000);
    assert(out.contains("qt test"));
    assert(out.contains("1. First"));
    assert(out.contains("2026-12-01 | Example"));
    assert(out.contains("line1 line2 "));
    assert(out.contains(QStringLiteral("…")));
    assert(out.contains("2. https://example.com/2"));
    assert(out.contains("snippet text"));

    // Without includeContent
    const QString noContent = formatSearchResults("qt test", results, false, 6000);
    assert(!noContent.contains(QString(100, 'c')));

    // Overall truncation
    const QString truncated = formatSearchResults("qt test", results, true, 200);
    assert(truncated.contains("（结果已按长度截断）"));
}

} // namespace

int main() {
    testLegacyMigrationAndRoundTrip();
    testConfigJsonAndKeys();
    testUrlAndErrors();
    testFormatSearchResults();
    std::cout << "PASS: WebSearchService config, migration, URL, error and formatting verified\n";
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
    with tempfile.TemporaryDirectory(prefix="penmods-web-search-") as tmp:
        tmp_path = Path(tmp)
        src = tmp_path / "test_web_search.cpp"
        bin_path = tmp_path / "test_web_search"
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
            str(ROOT / "src/chatbot/WebSearchService.cpp"),
            str(ROOT / "src/chatbot/HttpRequestRunner.cpp"),
            str(src),
            "-o",
            str(bin_path),
            *pkg_flags("--libs"),
        ]
        subprocess.run(cmd, check=True)
        subprocess.run([str(bin_path)], check=True)


if __name__ == "__main__":
    main()
