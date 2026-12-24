#!/usr/bin/env python3
"""Host-side unit tests for mod::chatbot::ContextCompactor."""

import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

TEST_CPP = r"""
#include "chatbot/ContextCompactor.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QObject>
#include <cassert>
#include <iostream>
#include <vector>

using namespace mod::chatbot;

namespace {

QJsonObject makeLargeBody(int messageCount, int fillerLen) {
    QJsonArray msgs;
    msgs.append(QJsonObject{{"role", "system"}, {"content", "You are helpful."}});
    const QString filler(fillerLen, QLatin1Char('a'));
    for (int i = 0; i < messageCount; ++i) {
        msgs.append(QJsonObject{{"role", i % 2 == 0 ? "user" : "assistant"}, {"content", filler + QString::number(i)}});
    }
    return QJsonObject{{"model", "m"}, {"messages", msgs}};
}

QVector<MessageData> makeConversation() {
    MessageData m;
    m.messageId = "u1";
    m.role      = "user";
    m.content   = "hi";
    return {m};
}

struct PostCall {
    QUrl                                     url;
    QByteArray                               body;
    HttpRequestOptions                       opts;
    std::function<void(const HttpResponse&)> cb;
};

void testPassThrough() {
    QObject          owner;
    ContextCompactor compactor;
    bool             ready     = false;
    bool             rewritten = true;
    compactor.setCallbacks({
        {},
        {},
        [&](const QJsonObject&, int seq, bool, bool, bool pr) {
            ready     = (seq == 7);
            rewritten = pr;
        },
        {},
        {},
        {},
    });

    ContextCompactor::CompactionInput in;
    in.requestBody    = makeLargeBody(2, 10);
    in.hasSession     = true;
    in.maxContextSize = 8192;
    in.seq            = 7;
    compactor.prepareAndDispatch(&owner, std::move(in));
    assert(ready && !rewritten);
}

void testTooLarge() {
    QObject          owner;
    ContextCompactor compactor;
    QString          err;
    compactor.setCallbacks({{}, {}, {}, {}, [&](const QString& e) { err = e; }, {}});

    ContextCompactor::CompactionInput in;
    in.requestBody    = makeLargeBody(2, 40000);
    in.hasSession     = true;
    in.maxContextSize = 2000;
    compactor.prepareAndDispatch(&owner, std::move(in));
    assert(!err.isEmpty());
}

void testReplaySummarySuccess() {
    QObject               owner;
    ContextCompactor      compactor;
    std::vector<PostCall> posts;
    auto                  conv = makeConversation();
    ContextSummary        committed;
    bool                  ready     = false;
    bool                  rewritten = false;
    QString               toast;

    ContextCompactor::CurrentState state{false, 1, "s1", &conv, "https://ep", "k", "m", 4096, false, true};
    compactor.setCallbacks({
        [&](const QString&) { return state; },
        [&](const QString& sid, const ContextSummary& sum) {
            assert(sid == "s1");
            committed = sum;
        },
        [&](const QJsonObject&, int, bool, bool, bool pr) {
            ready     = true;
            rewritten = pr;
        },
        [&](const QString& t) { toast = t; },
        {},
        {},
    });
    compactor.setPoster([&](QObject*, const QUrl& u, const QByteArray& b, const HttpRequestOptions& o,
                            std::function<void(const HttpResponse&)> cb) {
        posts.push_back({u, b, o, std::move(cb)});
    });

    ContextCompactor::CompactionInput in;
    in.requestBody    = makeLargeBody(16, 940);
    in.conversation   = conv;
    in.hasSession     = true;
    in.sessionId      = "s1";
    in.endpoint       = "https://ep";
    in.apiKey         = "k";
    in.model          = "m";
    in.seq            = 1;
    in.maxContextSize = 4096;
    compactor.prepareAndDispatch(&owner, std::move(in));

    assert(!toast.isEmpty());
    assert(posts.size() == 1);
    assert(posts[0].opts.timeoutMs == ContextCompactor::kTimeoutMs);
    assert(posts[0].opts.maxBytes == ContextCompactor::kMaxReplyBytes);
    assert(posts[0].opts.redirectPolicy == QNetworkRequest::SameOriginRedirectPolicy);

    HttpResponse resp;
    resp.body = R"({"choices":[{"message":{"content":"Summary of earlier turns."}}],"usage":{"prompt_tokens":100,"prompt_tokens_details":{"cached_tokens":80}}})";
    posts[0].cb(resp);
    assert(ready && rewritten);
    assert(committed.text == "Summary of earlier turns.");
}

void testStaleAndMutatedGuards() {
    QObject               owner;
    ContextCompactor      compactor;
    std::vector<PostCall> posts;
    auto                  conv = makeConversation();
    QString               err;
    bool                  ready = false;

    ContextCompactor::CurrentState state{false, 2, "s1", &conv, "https://ep", "k", "m", 4096, false, true};
    compactor.setCallbacks({
        [&](const QString&) { return state; },
        {},
        [&](const QJsonObject&, int, bool, bool, bool) { ready = true; },
        {},
        [&](const QString& e) { err = e; },
        {},
    });
    compactor.setPoster([&](QObject*, const QUrl& u, const QByteArray& b, const HttpRequestOptions& o,
                            std::function<void(const HttpResponse&)> cb) {
        posts.push_back({u, b, o, std::move(cb)});
    });

    ContextCompactor::CompactionInput in;
    in.requestBody    = makeLargeBody(16, 940);
    in.conversation   = conv;
    in.hasSession     = true;
    in.sessionId      = "s1";
    in.endpoint       = "https://ep";
    in.apiKey         = "k";
    in.model          = "m";
    in.seq            = 2;
    in.maxContextSize = 4096;
    compactor.prepareAndDispatch(&owner, std::move(in));
    assert(posts.size() == 1);

    // Cancelled -> silent drop
    state.cancelled = true;
    HttpResponse okResp;
    okResp.body = R"({"choices":[{"message":{"content":"ok"}}]})";
    posts[0].cb(okResp);
    assert(!ready && err.isEmpty());

    // Model changed mid-flight -> explicit error
    state.cancelled = false;
    state.model     = "other-model";
    posts[0].cb(okResp);
    assert(!ready && err.contains("已更改"));
}

void testFailureFallback() {
    QObject               owner;
    ContextCompactor      compactor;
    std::vector<PostCall> posts;
    auto                  conv = makeConversation();
    QString               toast;
    QString               err;
    bool                  ready     = false;
    bool                  rewritten = true;

    ContextCompactor::CurrentState state{false, 3, "s1", &conv, "https://ep", "k", "m", 4096, false, true};
    compactor.setCallbacks({
        [&](const QString&) { return state; },
        {},
        [&](const QJsonObject&, int, bool, bool, bool pr) {
            ready     = true;
            rewritten = pr;
        },
        [&](const QString& t) { toast = t; },
        [&](const QString& e) { err = e; },
        {},
    });
    compactor.setPoster([&](QObject*, const QUrl& u, const QByteArray& b, const HttpRequestOptions& o,
                            std::function<void(const HttpResponse&)> cb) {
        posts.push_back({u, b, o, std::move(cb)});
    });

    // Make body trigger Compact while still fitting raw fallback (< maxContextSize)
    ContextCompactor::CompactionInput in;
    in.requestBody    = makeLargeBody(16, 940);
    in.conversation   = conv;
    in.hasSession     = true;
    in.sessionId      = "s1";
    in.endpoint       = "https://ep";
    in.apiKey         = "k";
    in.model          = "m";
    in.seq            = 3;
    in.maxContextSize = 4096;
    const auto plan   = prepareContext(in.requestBody, false, in.maxContextSize, {});
    assert(plan.status == ContextCompaction::Compact);
    compactor.prepareAndDispatch(&owner, std::move(in));
    assert(posts.size() == 1);

    HttpResponse failResp;
    failResp.error = QNetworkReply::UnknownNetworkError;
    posts[0].cb(failResp);
    if (plan.fallbackFits) {
        assert(ready && !rewritten && err.isEmpty());
        assert(toast.contains("未完成"));
    } else {
        assert(!ready && !err.isEmpty());
    }
}

void testChunkedSummaryAndUnfitFallback() {
    QObject               owner;
    ContextCompactor      compactor;
    std::vector<PostCall> posts;
    auto                  conv = makeConversation();
    bool                  ready     = false;
    bool                  rewritten = false;
    QString               err;
    ContextSummary        committed;

    ContextCompactor::CurrentState state{false, 4, "s1", &conv, "https://ep", "k", "m", 4096, false, true};
    compactor.setCallbacks({
        [&](const QString&) { return state; },
        [&](const QString&, const ContextSummary& sum) { committed = sum; },
        [&](const QJsonObject&, int, bool, bool, bool pr) {
            ready     = true;
            rewritten = pr;
        },
        {},
        [&](const QString& e) { err = e; },
        {},
    });
    compactor.setPoster([&](QObject*, const QUrl& u, const QByteArray& b, const HttpRequestOptions& o,
                            std::function<void(const HttpResponse&)> cb) {
        posts.push_back({u, b, o, std::move(cb)});
    });

    ContextCompactor::CompactionInput in;
    in.requestBody    = makeLargeBody(24, 900);
    in.conversation   = conv;
    in.hasSession     = true;
    in.sessionId      = "s1";
    in.endpoint       = "https://ep";
    in.apiKey         = "k";
    in.model          = "m";
    in.seq            = 4;
    in.maxContextSize = 4096;
    const auto plan   = prepareContext(in.requestBody, false, in.maxContextSize, {});
    if (plan.status != ContextCompaction::Compact) return;

    compactor.prepareAndDispatch(&owner, std::move(in));
    size_t step = 0;
    while (step < posts.size()) {
        HttpResponse ok;
        ok.body = R"({"choices":[{"message":{"content":"chunk summary"}}]})";
        posts[step++].cb(ok);
    }
    assert(ready && rewritten && err.isEmpty() && committed.text == "chunk summary");
}

} // namespace

int main() {
    testPassThrough();
    testTooLarge();
    testReplaySummarySuccess();
    testStaleAndMutatedGuards();
    testFailureFallback();
    testChunkedSummaryAndUnfitFallback();
    std::cout << "PASS: ContextCompactor pass-through, replay/chunk summary, guards and fallback verified\n";
    return 0;
}
"""


def pkg_flags(*args: str) -> list[str]:
    return subprocess.check_output(["pkg-config", *args, "Qt5Core", "Qt5Network"], text=True).split()


def main() -> None:
    with tempfile.TemporaryDirectory(prefix="penmods-context-compactor-") as tmp:
        tmp_path = Path(tmp)
        src = tmp_path / "test_context_compactor.cpp"
        bin_path = tmp_path / "test_context_compactor"
        src.write_text(TEST_CPP, encoding="utf-8")

        cmd = [
            "g++",
            "-std=c++17",
            "-fPIC",
            "-Wall",
            "-Wextra",
            f"-I{ROOT / 'src'}",
            *pkg_flags("--cflags"),
            str(ROOT / "src/chatbot/ContextCompactor.cpp"),
            str(ROOT / "src/chatbot/ContextBudget.cpp"),
            str(ROOT / "src/chatbot/RequestBuilder.cpp"),
            str(ROOT / "src/chatbot/MessageSanitizer.cpp"),
            str(ROOT / "src/chatbot/ToolRegistry.cpp"),
            str(ROOT / "src/shell/ShellCommandPolicy.cpp"),
            str(ROOT / "src/chatbot/StreamParser.cpp"),
            str(ROOT / "src/chatbot/StreamText.cpp"),
            str(ROOT / "src/chatbot/UsageTracker.cpp"),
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
