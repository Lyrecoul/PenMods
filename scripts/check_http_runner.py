#!/usr/bin/env python3
"""Compile HttpRequestRunner.cpp with host Qt5Core + Qt5Network and verify validity & request helpers.

Requires g++, pkg-config, Qt5Core and Qt5Network.
"""
import subprocess
import tempfile
from pathlib import Path

root = Path(__file__).resolve().parents[1]

source = r"""#include <QtCore>
#include <QtNetwork>
#include <cassert>
#include <iostream>
#include "chatbot/HttpRequestRunner.h"

using namespace mod::chatbot;

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);

    // 1. evaluateReplyValidity covers every rejection reason in priority order
    {
        ReplyValidityInput ok;
        ok.checkSeq = true;
        ok.expectedSeq = 3;
        ok.currentSeq = 3;
        ok.checkSession = true;
        ok.expectedSession = "s1";
        ok.currentSession = "s1";
        assert(evaluateReplyValidity(ok) == ReplyValidity::Valid);

        ReplyValidityInput untracked = ok;
        untracked.tracked = false;
        assert(evaluateReplyValidity(untracked) == ReplyValidity::Untracked);

        ReplyValidityInput cancelled = ok;
        cancelled.cancelled = true;
        assert(evaluateReplyValidity(cancelled) == ReplyValidity::Cancelled);

        ReplyValidityInput stale = ok;
        stale.currentSeq = 4;
        assert(evaluateReplyValidity(stale) == ReplyValidity::StaleSeq);

        ReplyValidityInput switched = ok;
        switched.currentSession = "s2";
        assert(evaluateReplyValidity(switched) == ReplyValidity::SessionChanged);

        ReplyValidityInput timedOut = ok;
        timedOut.timedOut = true;
        assert(evaluateReplyValidity(timedOut) == ReplyValidity::TimedOut);

        ReplyValidityInput tooLarge = ok;
        tooLarge.tooLarge = true;
        assert(evaluateReplyValidity(tooLarge) == ReplyValidity::TooLarge);

        ReplyValidityInput netErr = ok;
        netErr.networkOk = false;
        assert(evaluateReplyValidity(netErr) == ReplyValidity::NetworkError);
    }

    // 2. buildRequest headers & redirect policy
    {
        HttpRequestOptions opts;
        opts.contentType = "application/json";
        opts.bearerToken = "tok123";
        opts.acceptJson = true;
        opts.redirectPolicy = QNetworkRequest::SameOriginRedirectPolicy;
        const QNetworkRequest req = HttpRequestRunner::buildRequest(QUrl("https://example.com/v1"), opts);
        assert(req.header(QNetworkRequest::ContentTypeHeader).toString() == "application/json");
        assert(req.rawHeader("Authorization") == "Bearer tok123");
        assert(req.rawHeader("Accept") == "application/json");
        assert(req.rawHeader("User-Agent") == "PenMods ChatBot/1.0");
        assert(req.attribute(QNetworkRequest::RedirectPolicyAttribute).toInt() == QNetworkRequest::SameOriginRedirectPolicy);
    }
    {
        HttpRequestOptions opts;
        opts.anthropicApiKey = "ant-key";
        const QNetworkRequest req = HttpRequestRunner::buildRequest(QUrl("https://example.com/messages"), opts);
        assert(req.rawHeader("x-api-key") == "ant-key");
        assert(req.rawHeader("anthropic-version") == "2023-06-01");
        assert(req.rawHeader("Authorization").isEmpty());
    }

    // 3. track / untrack / hasForegroundReplies with auxiliary flag
    {
        HttpRequestRunner runner;
        auto* r1 = reinterpret_cast<QNetworkReply*>(0x1001);
        auto* r2 = reinterpret_cast<QNetworkReply*>(0x1002);
        assert(!runner.hasForegroundReplies());
        assert(runner.activeCount() == 0);

        runner.track(r1, true); // auxiliary (e.g. balance/title)
        assert(runner.activeCount() == 1);
        assert(!runner.hasForegroundReplies());

        runner.track(r2, false); // foreground
        assert(runner.activeCount() == 2);
        assert(runner.hasForegroundReplies());

        assert(runner.untrack(r2));
        assert(!runner.untrack(r2)); // single-shot
        assert(!runner.hasForegroundReplies());
        assert(runner.activeCount() == 1);

        assert(runner.untrack(r1));
        assert(runner.activeCount() == 0);
    }

    std::cout << "PASS: HttpRequestRunner validity, header construction and foreground/auxiliary tracking verified\n";
    return 0;
}
"""

flags = subprocess.check_output(["pkg-config", "--cflags", "--libs", "Qt5Core", "Qt5Network"], text=True).split()
with tempfile.TemporaryDirectory(prefix="penmods-http-runner-test-") as directory:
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
            f"-I{root / 'src'}",
            str(root / "src/chatbot/HttpRequestRunner.cpp"),
            str(test_source),
            "-o",
            str(executable),
            *flags,
        ],
        check=True,
    )
    subprocess.run([str(executable)], check=True)
