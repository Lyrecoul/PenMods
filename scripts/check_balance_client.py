#!/usr/bin/env python3
"""Host-side unit tests for mod::chatbot::BalanceClient."""

import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

TEST_CPP = r"""
#include "chatbot/BalanceClient.h"

#include <QObject>
#include <cassert>
#include <iostream>
#include <vector>

using namespace mod::chatbot;

namespace {

struct FakeFetcher {
    struct Call {
        QUrl                                     url;
        HttpRequestOptions                       opts;
        std::function<void(const HttpResponse&)> cb;
        QNetworkReply*                           token = nullptr;
    };
    std::vector<Call> calls;
    int               dummyStorage[8] = {};

    QNetworkReply* operator()(
        QObject*,
        const QUrl&                              url,
        const HttpRequestOptions&                opts,
        std::function<void(const HttpResponse&)> cb
    ) {
        auto* tok = reinterpret_cast<QNetworkReply*>(&dummyStorage[calls.size() % 8]);
        calls.push_back({url, opts, std::move(cb), tok});
        return tok;
    }
};

void testEmptyEndpointOrKey() {
    QObject       owner;
    BalanceClient client;
    QString       ep, key;
    int           changes = 0;
    client.setCallbacks({
        [&]() { return ep; },
        [&]() { return key; },
        [&]() { ++changes; },
        {},
    });

    client.refresh(&owner);
    assert(client.text() == QStringLiteral("未获取到"));
    assert(!client.loading());
    assert(changes == 0); // idempotent invalidate

    ep = "https://api.deepseek.com/v1/chat/completions";
    client.refresh(&owner);
    assert(client.text() == QStringLiteral("未获取到"));
    assert(!client.loading());
    assert(changes == 0);
}

void testSuccessAndDedup() {
    QObject       owner;
    BalanceClient client;
    FakeFetcher   fetcher;
    QString       ep  = "https://api.deepseek.com/v1/chat/completions";
    QString       key = "sk-test";
    int           changes = 0;
    client.setCallbacks({
        [&]() { return ep; },
        [&]() { return key; },
        [&]() { ++changes; },
        {},
    });
    client.setFetcher([&](QObject* c, const QUrl& u, const HttpRequestOptions& o,
                          std::function<void(const HttpResponse&)> cb) { return fetcher(c, u, o, std::move(cb)); });

    client.refresh(&owner);
    assert(client.loading());
    assert(fetcher.calls.size() == 1);
    assert(fetcher.calls[0].opts.auxiliary);
    assert(fetcher.calls[0].opts.acceptJson);
    assert(fetcher.calls[0].opts.maxBytes == BalanceClient::kMaxBalanceBytes);
    assert(fetcher.calls[0].opts.timeoutMs == BalanceClient::kTimeoutMs);
    assert(fetcher.calls[0].opts.bearerToken == QByteArray("sk-test"));
    assert(fetcher.calls[0].url.toString() == "https://api.deepseek.com/user/balance");

    // Same account while in-flight -> deduped
    client.refresh(&owner);
    assert(fetcher.calls.size() == 1);

    HttpResponse resp;
    resp.body = R"({"balance_infos":[{"currency":"CNY","total_balance":"12.34"}]})";
    fetcher.calls[0].cb(resp);
    assert(!client.loading());
    assert(client.text().contains("12.34"));
    assert(changes == 2);
}

void testAccountSwitchDiscardsStale() {
    QObject       owner;
    BalanceClient client;
    FakeFetcher   fetcher;
    QString       ep  = "https://api.deepseek.com/v1/chat/completions";
    QString       key = "sk-1";
    client.setCallbacks({[&]() { return ep; }, [&]() { return key; }, {}, {}});
    client.setFetcher([&](QObject* c, const QUrl& u, const HttpRequestOptions& o,
                          std::function<void(const HttpResponse&)> cb) { return fetcher(c, u, o, std::move(cb)); });

    client.refresh(&owner);
    assert(fetcher.calls.size() == 1);

    // Switch key mid-flight and fire stale response directly
    key = "sk-2";
    HttpResponse resp;
    resp.body = R"({"balance_infos":[{"currency":"CNY","total_balance":"99.99"}]})";
    fetcher.calls[0].cb(resp);
    assert(!client.loading());
    assert(client.text() == QStringLiteral("未获取到"));
}

void testErrorsAndInvalidate() {
    QObject       owner;
    BalanceClient client;
    FakeFetcher   fetcher;
    QString       ep  = "https://api.deepseek.com/v1/chat/completions";
    QString       key = "sk-secret";
    std::vector<std::string> logs;
    client.setCallbacks({
        [&]() { return ep; },
        [&]() { return key; },
        {},
        [&](const std::string& msg) { logs.push_back(msg); },
    });
    client.setFetcher([&](QObject* c, const QUrl& u, const HttpRequestOptions& o,
                          std::function<void(const HttpResponse&)> cb) { return fetcher(c, u, o, std::move(cb)); });

    // tooLarge
    client.refresh(&owner);
    HttpResponse large;
    large.tooLarge = true;
    fetcher.calls.back().cb(large);
    assert(client.text() == QStringLiteral("未获取到"));
    assert(!logs.empty() && logs.back().find("sk-secret") == std::string::npos);

    // timeout
    client.refresh(&owner);
    HttpResponse timedOut;
    timedOut.timedOut    = true;
    timedOut.error       = QNetworkReply::TimeoutError;
    timedOut.errorString = "timeout";
    fetcher.calls.back().cb(timedOut);
    assert(client.text() == QStringLiteral("未获取到"));

    // onRepliesAborted clears matching in-flight reply
    client.refresh(&owner);
    assert(client.loading());
    client.onRepliesAborted({fetcher.calls.back().token});
    assert(!client.loading());

    // invalidate idempotency
    client.invalidate(&owner);
    assert(!client.loading());
    assert(client.text() == QStringLiteral("未获取到"));
}

} // namespace

int main() {
    testEmptyEndpointOrKey();
    testSuccessAndDedup();
    testAccountSwitchDiscardsStale();
    testErrorsAndInvalidate();
    std::cout << "PASS: BalanceClient dedup, account-switch, error fallback and abort handling verified\n";
    return 0;
}
"""


def pkg_flags(*args: str) -> list[str]:
    return subprocess.check_output(["pkg-config", *args, "Qt5Core", "Qt5Network"], text=True).split()


def main() -> None:
    with tempfile.TemporaryDirectory(prefix="penmods-balance-client-") as tmp:
        tmp_path = Path(tmp)
        src = tmp_path / "test_balance_client.cpp"
        bin_path = tmp_path / "test_balance_client"
        src.write_text(TEST_CPP, encoding="utf-8")

        cmd = [
            "g++",
            "-std=c++17",
            "-fPIC",
            "-Wall",
            "-Wextra",
            f"-I{ROOT / 'src'}",
            *pkg_flags("--cflags"),
            str(ROOT / "src/chatbot/BalanceClient.cpp"),
            str(ROOT / "src/chatbot/HttpRequestRunner.cpp"),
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
