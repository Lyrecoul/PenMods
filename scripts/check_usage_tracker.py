#!/usr/bin/env python3
"""Host-side unit tests for mod::chatbot::UsageTracker and balance helpers."""

import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

TEST_CPP = r"""
#include "chatbot/UsageTracker.h"

#include <QJsonArray>
#include <QJsonObject>
#include <cassert>
#include <cmath>
#include <iostream>

using namespace mod::chatbot;

namespace {

bool approx(double a, double b, double eps = 1e-6) { return std::fabs(a - b) <= eps; }

void testParseUsageTokens() {
    // OpenAI Chat Completions
    {
        const QJsonObject u{
            {"prompt_tokens", 1000},
            {"completion_tokens", 200},
            {"prompt_tokens_details", QJsonObject{{"cached_tokens", 400}}},
        };
        const auto p = parseUsageTokens(u);
        assert(p.input == 1000);
        assert(p.output == 200);
        assert(p.cached == 400);
        assert(p.cacheHit == 400);
        assert(p.cacheMiss == 600);
    }

    // Responses API
    {
        const QJsonObject u{
            {"input_tokens", 500},
            {"output_tokens", 50},
            {"input_tokens_details", QJsonObject{{"cached_tokens", 125}}},
        };
        const auto p = parseUsageTokens(u);
        assert(p.input == 500);
        assert(p.output == 50);
        assert(p.cached == 125);
        assert(p.cacheHit == 125);
        assert(p.cacheMiss == 375);
    }

    // DeepSeek hit/miss overrides prompt_tokens
    {
        const QJsonObject u{
            {"prompt_tokens", 10},
            {"prompt_cache_hit_tokens", 300},
            {"prompt_cache_miss_tokens", 200},
            {"completion_tokens", 80},
        };
        const auto p = parseUsageTokens(u);
        assert(p.input == 500);
        assert(p.output == 80);
        assert(p.cached == 300);
        assert(p.cacheHit == 300);
        assert(p.cacheMiss == 200);
    }

    // Anthropic cache_read / cache_creation
    {
        const QJsonObject u{
            {"input_tokens", 100},
            {"cache_read_input_tokens", 250},
            {"cache_creation_input_tokens", 50},
            {"output_tokens", 40},
        };
        const auto p = parseUsageTokens(u);
        assert(p.input == 400);
        assert(p.output == 40);
        assert(p.cached == 250);
        assert(p.cacheHit == 250);
        assert(p.cacheMiss == 150);
    }

    // Output-only usage
    {
        const QJsonObject u{{"completion_tokens", 42}};
        const auto p = parseUsageTokens(u);
        assert(p.input == 0);
        assert(p.output == 42);
        assert(p.cached == 0);
    }

    // cached > input gets clamped up
    {
        const QJsonObject u{
            {"prompt_tokens", 10},
            {"prompt_tokens_details", QJsonObject{{"cached_tokens", 50}}},
        };
        const auto p = parseUsageTokens(u);
        assert(p.input == 50);
        assert(p.cached == 50);
        assert(p.cacheHit == 50);
        assert(p.cacheMiss == 0);
    }
}

void testUsageTrackerLifecycle() {
    UsageTracker tracker;

    // Empty session snapshot has exact expected keys
    const auto empty = tracker.usageStats("missing", 32768);
    assert(empty.size() == 15);
    assert(empty.value("inputTokens").toULongLong() == 0);
    assert(empty.value("outputTokens").toULongLong() == 0);
    assert(empty.value("maxContextSize").toInt() == 32768);
    assert(approx(empty.value("sessionCacheRate").toDouble(), 0.0));
    assert(approx(empty.value("tokPerSec").toDouble(), 0.0));

    // Latest staged snapshot wins; commit is idempotent
    tracker.beginRequest();
    tracker.stage(QJsonObject{{"prompt_tokens", 10}, {"completion_tokens", 1}});
    tracker.stage(QJsonObject{}); // ignored
    tracker.stage(QJsonObject{
        {"prompt_tokens", 1000},
        {"completion_tokens", 100},
        {"prompt_tokens_details", QJsonObject{{"cached_tokens", 250}}},
    });
    const auto c1 = tracker.commit("s1", 2500, 500);
    assert(c1.sessionUpdated && c1.cacheUpdated);
    assert(c1.input == 1000 && c1.cached == 250 && c1.sampleCount == 1);
    assert(approx(c1.lastRate, 25.0) && approx(c1.totalRate, 25.0));

    const auto dup = tracker.commit("s1", 3000, 500);
    assert(!dup.sessionUpdated && !dup.cacheUpdated);

    const auto s1 = tracker.usageStats("s1", 16384);
    assert(s1.value("inputTokens").toULongLong() == 1000);
    assert(s1.value("outputTokens").toULongLong() == 100);
    assert(s1.value("cachedTokens").toULongLong() == 250);
    assert(s1.value("cacheHitTokens").toULongLong() == 250);
    assert(s1.value("cacheMissTokens").toULongLong() == 750);
    assert(s1.value("contextTokens").toULongLong() == 1000);
    assert(s1.value("lastDurationMs").toLongLong() == 2500);
    // tokPerSec uses generation window = 2500 - 500 = 2000ms => 100 * 1000 / 2000 = 50
    assert(approx(s1.value("tokPerSec").toDouble(), 50.0));

    // Output-only request updates session but not cache sample count
    tracker.beginRequest();
    tracker.stage(QJsonObject{{"completion_tokens", 20}});
    const auto c2 = tracker.commit("s1", 1000, 0);
    assert(c2.sessionUpdated && !c2.cacheUpdated);
    assert(tracker.usageStats("s1", 16384).value("totalOutputTokens").toULongLong() == 120);
    assert(tracker.apiCacheStats().value("sampleCount").toULongLong() == 1);

    // Second session is isolated; global cache aggregates across sessions
    tracker.beginRequest();
    tracker.stage(QJsonObject{
        {"prompt_tokens", 1000},
        {"completion_tokens", 50},
        {"prompt_tokens_details", QJsonObject{{"cached_tokens", 750}}},
    });
    const auto c3 = tracker.commit("s2", 1000, -1);
    assert(c3.sampleCount == 2);
    assert(c3.totalInput == 2000 && c3.totalCached == 1000);
    assert(approx(c3.lastRate, 75.0) && approx(c3.totalRate, 50.0));
    assert(tracker.usageStats("s2", 8192).value("totalInputTokens").toULongLong() == 1000);
    assert(tracker.usageStats("s1", 8192).value("totalInputTokens").toULongLong() == 1000);

    const auto cache = tracker.apiCacheStats();
    assert(cache.size() == 7);
    assert(cache.value("sampleCount").toULongLong() == 2);
    assert(cache.value("lastInputTokens").toULongLong() == 1000);
    assert(cache.value("lastCachedTokens").toULongLong() == 750);

    tracker.removeSession("s1");
    assert(tracker.usageStats("s1", 0).value("totalInputTokens").toULongLong() == 0);
    assert(tracker.usageStats("s2", 0).value("totalInputTokens").toULongLong() == 1000);

    tracker.resetApiCacheStats();
    assert(tracker.apiCacheStats().value("sampleCount").toULongLong() == 0);
    assert(tracker.apiCacheStats().value("totalInputTokens").toULongLong() == 0);
}

void testBalanceHelpers() {
    assert(deriveBalanceEndpoint("https://api.deepseek.com/v1/chat/completions") ==
           "https://api.deepseek.com/user/balance");
    assert(deriveBalanceEndpoint("https://API.DEEPSEEK.COM/responses") ==
           "https://api.deepseek.com/user/balance");
    assert(deriveBalanceEndpoint("https://example.com/v1/chat/completions") ==
           "https://example.com/v1/user/balance");
    assert(deriveBalanceEndpoint("https://example.com:8443/api/v1/responses///") ==
           "https://example.com:8443/api/v1/user/balance");
    assert(deriveBalanceEndpoint("http://localhost:8080/messages") ==
           "http://localhost:8080/user/balance");
    assert(deriveBalanceEndpoint("https://example.com/v1/completions") ==
           "https://example.com/v1/user/balance");
    assert(deriveBalanceEndpoint("ftp://example.com/v1").isEmpty());
    assert(deriveBalanceEndpoint("not-a-url").isEmpty());

    assert(formatBalanceResponse(
               R"({"is_available":true,"balance_infos":[{"currency":"CNY","total_balance":"12.50"},{"currency":"USD","total_balance":"3.00"}]})") ==
           "12.50 CNY / 3.00 USD");
    assert(formatBalanceResponse(
               R"({"is_available":false,"balance_infos":[{"currency":"CNY","total_balance":"0.00"}]})") ==
           QStringLiteral("0.00 CNY（不可用）"));
    assert(formatBalanceResponse(R"({"data":{"balance":12.34,"currency":"USD"}})") == "12.34 USD");
    assert(formatBalanceResponse(R"({"balance":"99"})") == "99");
    assert(formatBalanceResponse("").isEmpty());
    assert(formatBalanceResponse("{bad json").isEmpty());
    assert(formatBalanceResponse("{}").isEmpty());
}

} // namespace

int main() {
    testParseUsageTokens();
    testUsageTrackerLifecycle();
    testBalanceHelpers();
    std::cout << "PASS: UsageTracker and balance helpers verified\n";
    return 0;
}
"""


def pkg_flags(*args: str) -> list[str]:
    return subprocess.check_output(["pkg-config", *args, "Qt5Core"], text=True).split()


def main() -> None:
    with tempfile.TemporaryDirectory(prefix="penmods-usage-tracker-") as tmp:
        tmp_path = Path(tmp)
        src = tmp_path / "test_usage_tracker.cpp"
        bin_path = tmp_path / "test_usage_tracker"
        src.write_text(TEST_CPP, encoding="utf-8")

        cmd = [
            "g++",
            "-std=c++17",
            "-fPIC",
            "-Wall",
            "-Wextra",
            f"-I{ROOT / 'src'}",
            *pkg_flags("--cflags"),
            str(ROOT / "src/chatbot/UsageTracker.cpp"),
            str(src),
            "-o",
            str(bin_path),
            *pkg_flags("--libs"),
        ]
        subprocess.run(cmd, check=True)
        subprocess.run([str(bin_path)], check=True)


if __name__ == "__main__":
    main()
