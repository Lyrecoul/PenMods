#!/usr/bin/env python3
"""Host-side unit tests for mod::chatbot::ShellToolExecutor."""

import os
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

TEST_CPP = r"""
#include "chatbot/ShellToolExecutor.h"

#include <QCoreApplication>
#include <QEventLoop>
#include <QTimer>
#include <cassert>
#include <iostream>

using namespace mod::chatbot;
using mod::shell::ToolMode;

namespace {

void testPureHelpers() {
    assert(decideShellEnqueue(false, 0, 2, 0, 8) == ShellEnqueueAction::DropStale);
    assert(decideShellEnqueue(true, 0, 2, 0, 8) == ShellEnqueueAction::Start);
    assert(decideShellEnqueue(true, 1, 2, 0, 8) == ShellEnqueueAction::Start);
    assert(decideShellEnqueue(true, 2, 2, 0, 8) == ShellEnqueueAction::Queue);
    assert(decideShellEnqueue(true, 2, 2, 7, 8) == ShellEnqueueAction::Queue);
    assert(decideShellEnqueue(true, 2, 2, 8, 8) == ShellEnqueueAction::RejectFull);

    assert(clampShellTimeoutMs(-5) == 0);
    assert(clampShellTimeoutMs(5000) == 5000);
    assert(clampShellTimeoutMs(999999) == 120000);
    assert(clampShellMaxOutput(0) == 4096);
    assert(clampShellMaxOutput(100) == 256);
    assert(clampShellMaxOutput(999999) == 64 * 1024);
    assert(clampShellConcurrent(0) == 2);
    assert(clampShellConcurrent(10) == 4);

    // Output truncation
    QString buf;
    int stored = 0;
    bool truncated = false;
    appendShellOutput(buf, stored, truncated, 5, QByteArray("abc"));
    assert(buf == "abc" && stored == 3 && !truncated);
    appendShellOutput(buf, stored, truncated, 5, QByteArray("defg"));
    assert(buf == "abcde" && stored == 5 && truncated);
    appendShellOutput(buf, stored, truncated, 5, QByteArray("xyz"));
    assert(buf == "abcde" && stored == 5 && truncated);

    const QString formatted = formatShellResultText(buf, truncated, "err", true);
    assert(formatted.contains("stdout:\nabcde\n"));
    assert(formatted.contains("stdout 输出已截断"));
    assert(formatted.contains("stderr:\nerr\n"));
    assert(formatted.contains("stderr 输出已截断"));

    // Config fail-closed & legacy enabled -> confirm
    QString failClosed;
    QString warning;
    auto cfg = loadShellToolConfig(ShellJson::object(), &failClosed, &warning);
    assert(!failClosed.isEmpty());
    assert(cfg.mode == ToolMode::Off);

    ShellJson legacy = ShellJson{{"shell_tool", {{"enabled", true}, {"timeout_ms", 200000}}}};
    cfg = loadShellToolConfig(legacy, &failClosed, &warning);
    assert(failClosed.isEmpty());
    assert(cfg.mode == ToolMode::Confirm);
    assert(cfg.timeoutMs == 120000);
}

void testConcurrencyQueueFullApproveDeny() {
    ShellToolExecutor exec;
    ShellToolConfig cfg;
    cfg.mode = ToolMode::Confirm;
    cfg.maxConcurrent = 1;
    cfg.queueLimit = 1;
    cfg.timeoutMs = 0;
    exec.setConfig(cfg);

    QString currentSession = "s1";
    int currentSeq = 1;
    QStringList started;
    QStringList rejected;
    QStringList results;
    QStringList finishedSummaries;

    ShellToolExecutor::Callbacks cb;
    cb.isRequestCurrent = [&](const QueuedShellExec& r) {
        return r.sessionId == currentSession && r.requestSeq == currentSeq && r.batchId == "b1";
    };
    cb.onStarted = [&](const QString& id, const QString&) { started.append(id); };
    cb.submitToolResult = [&](const QString& id, const QString& res) { results.append(id + ":" + res); };
    cb.onFinished = [&](const QString& id, bool ok, const QString& summary, const QString&) {
        if (!ok && summary.contains("已满")) rejected.append(id);
        finishedSummaries.append(id + ":" + summary);
    };
    exec.setCallbacks(cb);
    exec.setProcessLauncher([](ActiveShellExec*, const QString&, bool, bool, QString*) { return true; });

    exec.enqueue({"t1", "echo 1", "s1", "b1", 1, false});
    assert(exec.activeCount() == 1 && exec.queuedCount() == 0);
    exec.enqueue({"t2", "echo 2", "s1", "b1", 1, false});
    assert(exec.activeCount() == 1 && exec.queuedCount() == 1);
    exec.enqueue({"t3", "echo 3", "s1", "b1", 1, false});
    assert(exec.activeCount() == 1 && exec.queuedCount() == 1);
    assert(rejected == QStringList{"t3"});

    // Finalizing t1 drains t2.
    exec.finalize("t1", "ok1", true, "执行成功", 0);
    assert(started == (QStringList{"t1", "t2"}));
    assert(exec.activeCount() == 1 && exec.queuedCount() == 0);
    exec.finalize("t2", "ok2", true, "执行成功", 0);
    assert(exec.activeCount() == 0);

    // Approve & Deny flow.
    exec.addPending("p1", "ls");
    exec.addPending("p2", "pwd");
    assert(exec.pendingCount() == 2);
    assert(exec.deny("p1"));
    assert(exec.pendingCount() == 1);
    assert(!exec.deny("missing"));
    assert(exec.approve("p2", "s1", "b1", 1));
    assert(exec.pendingCount() == 0);
    assert(exec.activeCount() == 1);
    exec.finalize("p2", "okp2", true, "执行成功", 0);
}

void testTimeoutAndTruncation() {
    ShellToolExecutor exec;
    ShellToolConfig cfg;
    cfg.mode = ToolMode::Automatic;
    cfg.maxConcurrent = 2;
    cfg.maxOutput = 256;
    cfg.timeoutMs = 50;
    exec.setConfig(cfg);

    QString finishedId;
    bool finishedOk = true;
    QString finishedSummary;
    QString finishedResult;
    QEventLoop loop;

    ShellToolExecutor::Callbacks cb;
    cb.onFinished = [&](const QString& id, bool ok, const QString& summary, const QString& res) {
        finishedId = id;
        finishedOk = ok;
        finishedSummary = summary;
        finishedResult = res;
        loop.quit();
    };
    exec.setCallbacks(cb);
    exec.setProcessLauncher([&](ActiveShellExec*, const QString&, bool, bool, QString*) {
        return true;
    });

    exec.enqueue({"to1", "sleep 5", "s1", "b1", 1, true});
    assert(exec.activeCount() == 1);
    exec.appendStdout("to1", QByteArray(400, 'A'));
    exec.appendStderr("to1", QByteArray(600, 'B'));

    QTimer::singleShot(1000, &loop, &QEventLoop::quit);
    loop.exec();

    assert(finishedId == "to1");
    assert(!finishedOk);
    assert(finishedSummary == "执行超时");
    assert(finishedResult.contains("命令超时（50ms）"));
    assert(finishedResult.contains("stdout 输出已截断"));
    assert(finishedResult.contains("stderr 输出已截断"));
    assert(exec.activeCount() == 0);
}

void testSessionSwitchAndAbortAutomatic() {
    ShellToolExecutor exec;
    ShellToolConfig cfg;
    cfg.mode = ToolMode::Confirm;
    cfg.maxConcurrent = 1;
    cfg.queueLimit = 4;
    cfg.timeoutMs = 0;
    exec.setConfig(cfg);

    QString currentSession = "s1";
    int currentSeq = 1;
    QStringList submitted;
    QStringList started;

    ShellToolExecutor::Callbacks cb;
    cb.isRequestCurrent = [&](const QueuedShellExec& r) {
        return r.sessionId == currentSession && r.requestSeq == currentSeq;
    };
    cb.submitToolResult = [&](const QString& id, const QString&) { submitted.append(id); };
    cb.onStarted = [&](const QString& id, const QString&) { started.append(id); };
    exec.setCallbacks(cb);
    exec.setProcessLauncher([](ActiveShellExec*, const QString&, bool, bool, QString*) { return true; });

    // Stale result dropped after session switch.
    exec.enqueue({"a1", "echo", "s1", "b1", 1, true});
    currentSession = "s2";
    currentSeq = 2;
    exec.finalize("a1", "late", true, "ok", 0);
    assert(submitted.isEmpty());

    // abortAutomatic cancels automatic active/queued and promotes queued confirm request.
    exec.enqueue({"auto1", "curl https://example.com", "s2", "b2", 2, true});
    exec.enqueue({"auto2", "curl https://example.org", "s2", "b2", 2, true});
    exec.enqueue({"conf1", "echo ok", "s2", "b2", 2, false});
    assert(exec.activeCount() == 1 && exec.queuedCount() == 2);

    exec.abortAutomatic("mode switched");
    assert(exec.activeCount() == 1 && exec.queuedCount() == 0);
    assert(started.last() == "conf1");
    assert(submitted.contains("auto1") && submitted.contains("auto2"));

    exec.abortAll("reset");
    assert(exec.activeCount() == 0 && exec.queuedCount() == 0 && exec.pendingCount() == 0);
}

} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    testPureHelpers();
    testConcurrencyQueueFullApproveDeny();
    testTimeoutAndTruncation();
    testSessionSwitchAndAbortAutomatic();
    std::cout << "check_shell_executor: PASS\n";
    return 0;
}
"""


def find_nlohmann_include() -> list[str]:
    candidates = [
        Path.home() / ".xmake" / "packages" / "n" / "nlohmann_json",
    ]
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
    return subprocess.check_output(["pkg-config", *args, "Qt5Core"], text=True).split()


def main() -> None:
    nlohmann_inc = find_nlohmann_include()
    with tempfile.TemporaryDirectory() as tmp:
        tmp_path = Path(tmp)
        moc_cpp = tmp_path / "moc_ShellToolExecutor.cpp"
        src = tmp_path / "test_shell_executor.cpp"
        bin_path = tmp_path / "test_shell_executor"
        src.write_text(TEST_CPP, encoding="utf-8")

        subprocess.run(
            ["moc", str(ROOT / "src/chatbot/ShellToolExecutor.h"), "-o", str(moc_cpp)],
            check=True,
        )

        cmd = [
            "g++",
            "-std=c++17",
            "-fPIC",
            "-Wall",
            "-Wextra",
            f"-I{ROOT / 'src'}",
            *nlohmann_inc,
            *pkg_flags("--cflags"),
            str(ROOT / "src/chatbot/ShellToolExecutor.cpp"),
            str(ROOT / "src/shell/ShellCommandPolicy.cpp"),
            str(moc_cpp),
            str(src),
            "-o",
            str(bin_path),
            *pkg_flags("--libs"),
        ]
        subprocess.run(cmd, check=True)
        subprocess.run([str(bin_path)], check=True)


if __name__ == "__main__":
    main()
