#!/usr/bin/env python3
"""Host-side unit tests for mod::chatbot::ToolCoordinator."""

import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

TEST_CPP = r"""
#include "chatbot/ToolCoordinator.h"

#include <QCoreApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <cassert>
#include <iostream>
#include <vector>

using namespace mod::chatbot;

namespace {

struct Harness {
    ToolCoordinator            coord;
    bool                       cancelled = false;
    QString                    sessionId = "s1";
    QString                    respSession = "s1";
    QString                    respMsg = "m1";
    int                        seq = 1;
    int                        saved = 0;
    int                        toolStateSignals = 0;
    int                        toolStatesSignals = 0;
    int                        batchFlushed = 0;
    int                        followUpCount = 0;
    QString                    lastError;
    QString                    lastReceivedJson;
    QString                    syncedCallsJson;
    QVariantList               syncedStates;
    QVector<ToolCallEntry>     committed;
    std::vector<QString>       searches;
    std::vector<QString>       confirms;
    std::vector<QString>       autoEnqueues;
    std::vector<QString>       shellRejects;

    Harness() {
        ToolCoordinator::Callbacks cb;
        cb.isCancelled           = [&]() { return cancelled; };
        cb.currentSessionId      = [&]() { return sessionId; };
        cb.responseSessionId     = [&]() { return respSession; };
        cb.responseMessageId     = [&]() { return respMsg; };
        cb.requestSeq            = [&]() { return seq; };
        cb.streamBufferLength    = []() { return 10; };
        cb.reasoningBufferLength = []() { return 4; };
        cb.syncMessageToolStates = [&](const QString&, const QString&, const QVariantList& st) {
            syncedStates = st;
            return true;
        };
        cb.syncMessageToolCallsAndStates = [&](const QString&, const QString&, const QString& json,
                                               const QVariantList& st) {
            syncedCallsJson = json;
            syncedStates    = st;
            return true;
        };
        cb.commitToolResults = [&](const QVector<ToolCallEntry>& entries, bool flushed, bool followUp) {
            committed = entries;
            if (flushed) ++batchFlushed;
            if (followUp) ++followUpCount;
        };
        cb.saveSessions         = [&]() { ++saved; };
        cb.onToolStateChanged   = [&](const QVariantMap&) { ++toolStateSignals; };
        cb.onToolStatesChanged  = [&]() { ++toolStatesSignals; };
        cb.onToolCallReceived   = [&](const QString& json) { lastReceivedJson = json; };
        cb.onError              = [&](const QString& err) { lastError = err; };
        cb.onExecuteWebSearch   = [&](const QString& id, const QString& q) { searches.push_back(id + ":" + q); };
        cb.onShellAddPending    = [&](const QString& id, const QString& c) { confirms.push_back(id + ":" + c); };
        cb.onShellAutoEnqueue   = [&](const QString& id, const QString& c, const QString&, const QString&, int) {
            autoEnqueues.push_back(id + ":" + c);
        };
        cb.onShellCommandFinished = [&](const QString& id, bool, const QString&, const QString&) {
            shellRejects.push_back(id);
        };
        coord.setCallbacks(std::move(cb));
    }
};

void testCollectAndServerTools() {
    Harness h;
    h.coord.beginRequest();
    h.coord.updateServerTool(
        QJsonObject{{"id", "ig1"}, {"type", "image_generation_call"}, {"result", "HUGE_BASE64"}},
        "done"
    );
    assert(h.saved == 1); // terminal state persisted
    assert(h.coord.states().size() == 1);
    const QString resultJson = h.coord.states()[0].toMap()["result"].toString();
    assert(!resultJson.contains("HUGE_BASE64"));

    // Deduplication in collectToolStates
    MessageData m;
    m.toolStates = h.coord.states();
    const auto collected = h.coord.collectToolStates({m}, true);
    assert(collected.size() == 1);

    // finishIncompleteStreamTools turns preparing & running server tools into error
    h.coord.updateServerTool(QJsonObject{{"id", "ws1"}, {"type", "web_search_call"}}, "running");
    h.coord.prepareTool(0, QJsonObject{{"id", "c1"}, {"function", QJsonObject{{"name", "sh"}, {"arguments", "{}"}}}});
    h.coord.finishIncompleteStreamTools();
    for (const auto& v : h.coord.states()) {
        const auto st = v.toMap()["state"].toString();
        assert(st == "done" || st == "error");
    }
}

void testDispatchAndBatch() {
    Harness h;
    h.coord.beginRequest();

    ToolCallDispatchContext ctx;
    ctx.toolsEnabled        = true;
    ctx.capToolCall         = true;
    ctx.searchToolAvailable = true;
    ctx.shellToolEnabled    = true;
    ctx.shellPolicy.mode    = mod::shell::ToolMode::Confirm;

    // Invalid JSON
    h.coord.dispatchToolCalls(nullptr, "{bad", ctx, "confirm");
    assert(!h.lastError.isEmpty());
    h.lastError.clear();

    // Empty array
    h.coord.dispatchToolCalls(nullptr, "[]", ctx, "confirm");
    assert(!h.lastError.isEmpty());
    h.lastError.clear();

    // Duplicate ID repair rejects the duplicate; valid distinct IDs dispatch cleanly
    const QString callsJson = R"([
        {"id":"dup","type":"function","function":{"name":"web_search","arguments":"{\"query\":\"cat\"}"}},
        {"id":"dup","type":"function","function":{"name":"shell_exec","arguments":"{\"command\":\"ls\"}"}},
        {"id":"s2","type":"function","function":{"name":"shell_exec","arguments":"{\"command\":\"ls\"}"}}
    ])";
    h.coord.dispatchToolCalls(nullptr, callsJson, ctx, "confirm");
    assert(h.searches.size() == 1 && h.searches[0] == "dup:cat");
    assert(h.shellRejects.size() == 1 && h.shellRejects[0] == "m1_invalid_1");
    assert(h.confirms.size() == 1 && h.confirms[0] == "s2:ls");
    assert(h.syncedCallsJson.contains("m1_invalid_1"));

    // Submit remaining two results (duplicate was already auto-rejected) and flush
    h.coord.submitResultBatched(nullptr, "dup", "search-res");
    h.coord.tryFlushBatch();
    assert(h.batchFlushed == 0); // waiting for s2
    h.coord.submitResultBatched(nullptr, "s2", "shell-res");
    h.coord.tryFlushBatch();
    assert(h.batchFlushed == 1 && h.followUpCount == 1 && h.committed.size() == 3);

    // Shell reject + automatic scheduled flush via context
    QObject timerCtx;
    ctx.toolsEnabled = false;
    h.coord.dispatchToolCalls(
        &timerCtx,
        R"([{"id":"r1","type":"function","function":{"name":"shell_exec","arguments":"{\"command\":\"ls\"}"}}])",
        ctx,
        "confirm"
    );
    assert(h.shellRejects.size() == 2 && h.shellRejects[1] == "r1");
    assert(h.coord.hasBatch());
    QCoreApplication::processEvents();
    assert(h.batchFlushed == 2 && !h.coord.hasBatch());

    // ShellAutoEnqueue
    ctx.toolsEnabled     = true;
    ctx.shellPolicy.mode = mod::shell::ToolMode::Full;
    h.coord.dispatchToolCalls(
        nullptr,
        R"([{"id":"a1","type":"function","function":{"name":"shell_exec","arguments":"{\"command\":\"ls\"}"}}])",
        ctx,
        "full"
    );
    assert(h.autoEnqueues.size() == 1 && h.autoEnqueues[0] == "a1:ls");
    h.coord.resolvePending("cancelled");
    assert(h.committed.size() == 1 && h.committed[0].id == "a1");
}

} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    testCollectAndServerTools();
    testDispatchAndBatch();
    std::cout << "PASS: ToolCoordinator state publishing, server tool redaction, dispatch and batch flush verified\n";
    return 0;
}
"""


def pkg_flags(*args: str) -> list[str]:
    return subprocess.check_output(["pkg-config", *args, "Qt5Core"], text=True).split()


def main() -> None:
    with tempfile.TemporaryDirectory(prefix="penmods-tool-coordinator-") as tmp:
        tmp_path = Path(tmp)
        src = tmp_path / "test_tool_coordinator.cpp"
        bin_path = tmp_path / "test_tool_coordinator"
        src.write_text(TEST_CPP, encoding="utf-8")

        cmd = [
            "g++",
            "-std=c++17",
            "-fPIC",
            "-Wall",
            "-Wextra",
            f"-I{ROOT / 'src'}",
            *pkg_flags("--cflags"),
            str(ROOT / "src/chatbot/ToolCoordinator.cpp"),
            str(ROOT / "src/chatbot/ToolCallTracker.cpp"),
            str(ROOT / "src/chatbot/ToolRegistry.cpp"),
            str(ROOT / "src/shell/ShellCommandPolicy.cpp"),
            str(src),
            "-o",
            str(bin_path),
            *pkg_flags("--libs"),
        ]
        subprocess.run(cmd, check=True)
        subprocess.run([str(bin_path)], check=True)


if __name__ == "__main__":
    main()
