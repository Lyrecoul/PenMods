#!/usr/bin/env python3
"""Host-side unit tests for mod::chatbot::AutoTitleService."""

import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

TEST_CPP = r"""
#include "chatbot/AutoTitleService.h"

#include <QObject>
#include <cassert>
#include <iostream>
#include <vector>

using namespace mod::chatbot;
using json = nlohmann::json;

namespace {

SessionData makeSessionWithTurn(const QString& id, const QString& msgId, const QString& userText, const QString& reply) {
    SessionData s;
    s.id    = id;
    s.title = "新对话";
    MessageData u;
    u.messageId = "u1";
    u.role      = "user";
    u.content   = userText;
    MessageData a;
    a.messageId = msgId;
    a.role      = "assistant";
    a.content   = reply;
    s.messages  = {u, a};
    return s;
}

void testConfigAndDueHelpers() {
    assert(!autoTitleEnabledFromConfig(json::object()));
    assert(autoTitleEnabledFromConfig(json{{"enabled", true}}));
    assert(!autoTitleEnabledFromConfig(json{{"enabled", "true"}}));
    assert(autoTitleModelIdFromConfig(json{{"modelId", "m1"}}) == "m1");
    assert(autoTitleFrequencyFromConfig(json{{"frequency", 3}}) == 3);
    assert(autoTitleFrequencyFromConfig(json{{"frequency", 5}}) == 0);
    assert(normalizeAutoTitleFrequency(3) == 3);
    assert(normalizeAutoTitleFrequency(1) == 0);

    SessionData s;
    s.completedRounds = 1;
    assert(isAutoTitleDue(s, 0));
    assert(!isAutoTitleDue(s, 3));
    s.completedRounds = 3;
    assert(!isAutoTitleDue(s, 0));
    assert(isAutoTitleDue(s, 3));
    s.titleAttemptRound = 3;
    assert(!isAutoTitleDue(s, 3));
    s.completedRounds = 6;
    s.manualTitle     = true;
    assert(!isAutoTitleDue(s, 3));
}

void testRoundCompletionAndNativeTitles() {
    SessionData s = makeSessionWithTurn("s1", "a1", "Explain quantum entanglement clearly please", "Done.");

    // Skips when active tools exist
    assert(!recordCompletedRound(s, "a1", true, true, true).counted);

    // Counts once and applies fallback preview title
    const auto r1 = recordCompletedRound(s, "a1", false, true, true);
    assert(r1.counted && r1.completedRounds == 1 && r1.fallbackTitleApplied);
    assert(s.previewTitle && s.title == "Explain quantum ");

    // Deduped on repeat call
    assert(!recordCompletedRound(s, "a1", false, true, true).counted);

    // Native title rejects invalid values and overwrites previewTitle
    assert(!applyNativeSessionTitleToSession(s, "   "));
    assert(!applyNativeSessionTitleToSession(s, "data:text/html,x"));
    assert(!applyNativeSessionTitleToSession(s, QString(81, 'x')));
    assert(applyNativeSessionTitleToSession(s, "Quantum Entanglement"));
    assert(!s.previewTitle && s.title == "Quantum Entanglement");

    // Once real title is set, another native title cannot overwrite it
    assert(!applyNativeSessionTitleToSession(s, "Other Title"));
    assert(s.title == "Quantum Entanglement");

    // Manual title blocks both
    SessionData manual;
    manual.title       = "新对话";
    manual.manualTitle = true;
    assert(!applyNativeSessionTitleToSession(manual, "Nope"));

    // isNativeTitleWanted
    AutoTitleService svc;
    SessionData      fresh;
    fresh.title = "新对话";
    assert(!svc.isNativeTitleWanted("s2", fresh, false));
    assert(svc.isNativeTitleWanted("s2", fresh, true));
    svc.markNativeTitleRequested("s2");
    assert(svc.hasNativeTitleRequested("s2"));
    assert(!svc.isNativeTitleWanted("s2", fresh, true));
}

struct PostCall {
    QUrl                                     url;
    QByteArray                               body;
    HttpRequestOptions                       opts;
    std::function<void(const HttpResponse&)> cb;
};

void testRequestIfDueProtocolsAndGuards() {
    QObject               owner;
    AutoTitleService      svc;
    std::vector<PostCall> posts;
    json                  cfg = {{"enabled", true}, {"modelId", "m1"}, {"frequency", 0}};
    json                  model = {
        {"endpoint", "https://api.anthropic.com/v1/messages"},
        {"apiKey", "ak-1"},
        {"modelId", "claude"},
        {"apiProtocol", "chat_completions"},
    };
    SessionData session = makeSessionWithTurn("s1", "a1", "Hello", "World");
    session.completedRounds = 1;
    int saved   = 0;
    int changed = 0;
    bool current = true;

    svc.setCallbacks({
        [&]() { return cfg; },
        [&](const std::string& id) -> const json* { return id == "m1" ? &model : nullptr; },
        [&](int seq, const QString& sid) { return current && seq == 1 && sid == "s1"; },
        []() { return false; },
        []() { return false; },
        [&](const QString& sid) -> SessionData* { return sid == "s1" ? &session : nullptr; },
        [&]() { ++saved; },
        [&]() { ++changed; },
        {},
        {},
        {},
    });
    svc.setPoster([&](QObject*, const QUrl& u, const QByteArray& b, const HttpRequestOptions& o,
                      std::function<void(const HttpResponse&)> cb) -> QNetworkReply* {
        posts.push_back({u, b, o, std::move(cb)});
        return nullptr;
    });

    svc.requestIfDue(&owner, "s1", 1);
    assert(posts.size() == 1);
    assert(posts[0].opts.auxiliary);
    assert(posts[0].opts.anthropicApiKey == QByteArray("ak-1"));
    assert(posts[0].opts.timeoutMs == AutoTitleService::kTimeoutMs);
    assert(posts[0].opts.maxBytes == AutoTitleService::kMaxBytes);
    assert(session.titleAttemptRound == 1 && saved == 1);

    // Retry suppressed in same round
    svc.requestIfDue(&owner, "s1", 1);
    assert(posts.size() == 1);

    // Happy path updates title
    HttpResponse resp;
    resp.body = R"({"stop_reason":"end_turn","content":[{"type":"text","text":"Greeting"}]})";
    posts[0].cb(resp);
    assert(session.title == "Greeting" && saved == 2 && changed == 1);

    // Unchanged title suppresses sessionsChanged/save
    session.completedRounds   = 3;
    session.titleAttemptRound = 0;
    cfg["frequency"]          = 3;
    svc.requestIfDue(&owner, "s1", 1);
    assert(posts.size() == 2);
    posts[1].cb(resp);
    assert(saved == 3 && changed == 1);

    // Config change mid-flight rejects reply
    session.completedRounds   = 6;
    session.titleAttemptRound = 0;
    svc.requestIfDue(&owner, "s1", 1);
    assert(posts.size() == 3);
    cfg["enabled"] = false;
    HttpResponse r2;
    r2.body = R"({"stop_reason":"end_turn","content":[{"type":"text","text":"Should Ignore"}]})";
    posts[2].cb(r2);
    assert(session.title == "Greeting");
}

} // namespace

int main() {
    testConfigAndDueHelpers();
    testRoundCompletionAndNativeTitles();
    testRequestIfDueProtocolsAndGuards();
    std::cout << "PASS: AutoTitleService config, rounds, native titles, protocols and guards verified\n";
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
    with tempfile.TemporaryDirectory(prefix="penmods-auto-title-") as tmp:
        tmp_path = Path(tmp)
        src = tmp_path / "test_auto_title.cpp"
        bin_path = tmp_path / "test_auto_title"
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
            str(ROOT / "src/chatbot/AutoTitleService.cpp"),
            str(ROOT / "src/chatbot/RequestBuilder.cpp"),
            str(ROOT / "src/chatbot/MessageSanitizer.cpp"),
            str(ROOT / "src/chatbot/ToolRegistry.cpp"),
            str(ROOT / "src/shell/ShellCommandPolicy.cpp"),
            str(ROOT / "src/chatbot/ContextBudget.cpp"),
            str(ROOT / "src/chatbot/StreamParser.cpp"),
            str(ROOT / "src/chatbot/StreamText.cpp"),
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
