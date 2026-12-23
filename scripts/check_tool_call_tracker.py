#!/usr/bin/env python3
"""Host-side unit tests for mod::chatbot::ToolCallTracker."""

import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

TEST_CPP = r"""
#include "chatbot/ToolCallTracker.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonObject>
#include <cassert>
#include <iostream>

using namespace mod::chatbot;

namespace {

void testRepairToolCallIds() {
    QJsonArray calls{
        QJsonObject{{"id", "c1"}, {"function", QJsonObject{{"name", "web_search"}}}},
        QJsonObject{{"id", ""}, {"function", QJsonObject{{"name", "shell_exec"}}}},
        QJsonObject{{"id", "c1"}, {"function", QJsonObject{{"name", "shell_exec"}}}},
    };
    QSet<QString> invalidIds;
    const auto repaired = ToolCallTracker::repairToolCallIds(calls, "msg1", &invalidIds);
    assert(repaired.size() == 3);
    assert(repaired[0].toObject()["id"].toString() == "c1");
    assert(repaired[1].toObject()["id"].toString() == "msg1_invalid_1");
    assert(repaired[2].toObject()["id"].toString() == "msg1_invalid_2");
    assert(invalidIds.size() == 2);
    assert(invalidIds.contains("msg1_invalid_1"));
    assert(invalidIds.contains("msg1_invalid_2"));
}

void testPublishAnchorAndTerminalImmutability() {
    ToolCallTracker tracker;
    auto s1 = tracker.buildPreparedState(0, "c1", "web_search", "{}", "msg1", "sess1");
    QVariantMap out;
    bool terminal = false;
    assert(tracker.publishState(s1, 10, 5, &out, &terminal));
    assert(!terminal);
    assert(out["answerOffset"].toInt() == 10);
    assert(out["reasoningOffset"].toInt() == 5);

    // Second tool in same batch inherits the first tool's anchor.
    auto s2 = tracker.buildPreparedState(1, "c2", "shell_exec", "{}", "msg1", "sess1");
    assert(tracker.publishState(s2, 99, 88, &out, &terminal));
    assert(out["answerOffset"].toInt() == 10);
    assert(out["reasoningOffset"].toInt() == 5);

    assert(tracker.updateState("c1", "done", "ok", "res", 99, 88, &out, &terminal));
    assert(terminal);
    // Terminal state cannot be overwritten.
    assert(!tracker.updateState("c1", "error", "bad", "err", 99, 88, &out, &terminal));
    assert(tracker.hasActiveNonServerTool()); // c2 is still preparing

    bool anyTerminal = false;
    const auto finished = tracker.finishOutstanding("cancelled", "abort", 99, 88, &anyTerminal);
    assert(finished.size() == 1);
    assert(finished[0]["callId"].toString() == "c2");
    assert(anyTerminal);
    assert(!tracker.hasActiveNonServerTool());
}

void testBatchSubmitTakeAndResolvePending() {
    ToolCallTracker tracker;
    tracker.registerBatchEntry("c1", "web_search");
    tracker.registerBatchEntry("c2", "shell_exec");
    assert(tracker.hasBatch());
    assert(!tracker.isBatchReady());

    assert(tracker.submitResult("c1", "r1"));
    assert(!tracker.submitResult("c1", "duplicate"));
    assert(!tracker.submitResult("unknown", "rx"));
    assert(!tracker.isBatchReady());
    assert(tracker.takeReadyBatch().isEmpty());

    assert(tracker.submitResult("c2", "r2"));
    assert(tracker.isBatchReady());
    const auto ready = tracker.takeReadyBatch();
    assert(ready.size() == 2);
    assert(ready[0].id == "c1" && ready[0].result == "r1");
    assert(ready[1].id == "c2" && ready[1].result == "r2");
    assert(!tracker.hasBatch());

    // resolvePending fills missing results and keeps resolved ones.
    tracker.registerBatchEntry("c3", "shell_exec");
    tracker.registerBatchEntry("c4", "shell_exec");
    assert(tracker.submitResult("c3", "done3"));
    const auto resolved = tracker.resolvePending("cancelled");
    assert(resolved.size() == 2);
    assert(resolved[0].id == "c3" && resolved[0].result == "done3");
    assert(resolved[1].id == "c4" && resolved[1].result == "cancelled");
    assert(!tracker.hasBatch());
}

} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    testRepairToolCallIds();
    testPublishAnchorAndTerminalImmutability();
    testBatchSubmitTakeAndResolvePending();
    std::cout << "check_tool_call_tracker: PASS\n";
    return 0;
}
"""


def pkg_flags(*args: str) -> list[str]:
    return subprocess.check_output(["pkg-config", *args, "Qt5Core"], text=True).split()


def main() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        tmp_path = Path(tmp)
        src = tmp_path / "test_tool_call_tracker.cpp"
        bin_path = tmp_path / "test_tool_call_tracker"
        src.write_text(TEST_CPP, encoding="utf-8")

        cmd = [
            "g++",
            "-std=c++17",
            "-fPIC",
            "-Wall",
            "-Wextra",
            f"-I{ROOT / 'src'}",
            *pkg_flags("--cflags"),
            str(ROOT / "src/chatbot/ToolCallTracker.cpp"),
            str(src),
            "-o",
            str(bin_path),
            *pkg_flags("--libs"),
        ]
        subprocess.run(cmd, check=True)
        subprocess.run([str(bin_path)], check=True)


if __name__ == "__main__":
    main()
