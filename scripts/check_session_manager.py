#!/usr/bin/env python3
"""Host-side unit tests for mod::chatbot::SessionManager."""

import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

LOGGER_STUB = """
#pragma once
#include <string>
namespace mod {
class Logger {
public:
    explicit Logger(const std::string& = "") {}
protected:
    template <typename... Args> void debug(Args&&...) const {}
    template <typename... Args> void info(Args&&...) const {}
    template <typename... Args> void warn(Args&&...) const {}
    template <typename... Args> void error(Args&&...) const {}
};
}
"""

TEST_CPP = r"""
#include "chatbot/SessionManager.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <cassert>
#include <iostream>

using namespace mod::chatbot;

namespace {

void testCrudAndPersistence() {
    QTemporaryDir dir;
    assert(dir.isValid());
    const QString storePath = dir.path() + "/sessions.json";

    SessionManager mgr;
    const auto load1 = mgr.load(storePath);
    assert(load1.ok && load1.sessionCount == 0); // missing file on first launch -> empty store
    assert(!mgr.currentSessionId().isEmpty());

    // Reuses empty current session
    const QString firstId = mgr.currentSessionId();
    const auto reused = mgr.createSession("ignored");
    assert(reused.reusedEmpty && reused.id == firstId);

    // Add a conversation turn and check timestamp tracking
    MessageData u;
    u.messageId = "u1";
    u.role      = "user";
    u.content   = "hello";
    MessageData a;
    a.messageId = "a1";
    a.role      = "assistant";
    a.content   = "hi there";
    mgr.currentMessages().append(u);
    mgr.currentMessages().append(a);
    assert(mgr.markDirtyAndTrackTimestamps());
    assert(!mgr.currentSession()->lastConversationAt.isEmpty());
    assert(!mgr.markDirtyAndTrackTimestamps()); // unchanged second check

    // Creating a second session works now that the first is non-empty
    const auto s2 = mgr.createSession("Second");
    assert(!s2.reusedEmpty && s2.id != firstId);

    // Switching back keeps empty session alive
    const auto sw = mgr.switchSession(firstId);
    assert(sw.ok && sw.changed);
    assert(mgr.contains(s2.id));

    // Preview title does not bump lastConversationAt; manual rename overrides
    assert(mgr.setPreviewTitle(firstId, "Preview"));
    assert(mgr.currentSession()->previewTitle);
    assert(!mgr.setPreviewTitle(firstId, "Second Preview")); // already preview
    assert(mgr.renameSession(firstId, "Manual"));
    assert(mgr.currentSession()->manualTitle && mgr.currentSession()->title == "Manual");
    assert(!mgr.setPreviewTitle(firstId, "Blocked"));

    // Write + reload round-trip
    assert(mgr.writeCurrentSync(storePath));
    assert(!mgr.isDirty());

    SessionManager reloaded;
    const auto load2 = reloaded.load(storePath);
    assert(load2.ok && load2.sessionCount == 1); // empty s2 omitted from index
    assert(reloaded.currentSessionId() == firstId);
    assert(reloaded.currentSession()->title == "Manual");
    assert(reloaded.currentMessages().size() == 2);

    // Deleting current session ensures a new session exists
    const auto del = reloaded.deleteSession(firstId);
    assert(del.ok && del.wasCurrent && !del.newCurrentId.isEmpty() && del.newCurrentId != firstId);
}

void testHistoryAndProjections() {
    QTemporaryDir dir;
    assert(dir.isValid());
    SessionManager mgr;
    mgr.load(dir.path() + "/sessions.json");

    MessageData u;
    u.messageId = "u1";
    u.role      = "user";
    u.content   = "q1";
    MessagePart img;
    img.type      = "image_url";
    img.localPath = "/tmp/pic.png";
    u.parts.append(img);

    MessageData toolOnly;
    toolOnly.messageId     = "t1";
    toolOnly.role          = "assistant";
    toolOnly.toolCallsJson = R"([{"id":"c1"}])";

    MessageData toolRes;
    toolRes.messageId  = "tr1";
    toolRes.role       = "tool";
    toolRes.toolCallId = "c1";
    toolRes.content    = "res";

    MessageData a;
    a.messageId = "a1";
    a.role      = "assistant";
    a.content   = "ans1";
    a.reasoning = "think";

    mgr.currentMessages() = {u, toolOnly, toolRes, a};
    assert(conversationMessageCount(mgr.currentMessages()) == 2);

    const auto listDoc = QJsonDocument::fromJson(mgr.sessionsJson().toUtf8()).object();
    assert(listDoc["sessions"].toArray()[0].toObject()["messageCount"].toInt() == 2);

    const auto fullVars = mgr.currentMessagesVariant();
    assert(fullVars.size() == 4);
    assert(fullVars[0].toMap()["parts"].toList()[0].toMap()["source"].toString() == "file:///tmp/pic.png");

    const auto summaryVars = mgr.sessionMessagesVariant(mgr.currentSessionId());
    assert(summaryVars.size() == 4 && summaryVars[3].toMap()["content"].toString() == "ans1");

    const QString md = formatSessionMessagesMarkdown(mgr.currentMessages(), "2026-12-24 12:00:00");
    assert(md.contains("[多模态消息]") && md.contains("ans1"));

    // Tool-state lookup/sync helpers
    int ansLen = -1, rsnLen = -1;
    assert(mgr.findMessageOffsets(mgr.currentSessionId(), "a1", &ansLen, &rsnLen));
    assert(ansLen == 4 && rsnLen == 5);
    assert(mgr.updateMessageToolStates(mgr.currentSessionId(), "a1", {QVariantMap{{"key", "k1"}}}));
    assert(mgr.currentMessages()[3].toolStates.size() == 1);

    // Regenerate index & mutations
    assert(mgr.findRegenerateUserIndex(3) == 0);
    assert(mgr.findRegenerateUserIndex(0) == -1);
    assert(mgr.deleteMessage(2));
    assert(mgr.currentMessages().size() == 3);
    assert(mgr.truncateHistory(1));
    assert(mgr.currentMessages().size() == 1);
    mgr.clearCurrentMessages();
    assert(mgr.currentMessages().isEmpty());
}

} // namespace

int main() {
    testCrudAndPersistence();
    testHistoryAndProjections();
    std::cout << "PASS: SessionManager CRUD, persistence, history mutations and projections verified\n";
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
    with tempfile.TemporaryDirectory(prefix="penmods-session-manager-") as tmp:
        base = Path(tmp)
        stub = base / "stubs/common/service"
        stub.mkdir(parents=True)
        (stub / "Logger.h").write_text(LOGGER_STUB, encoding="utf-8")
        src = base / "test_session_manager.cpp"
        bin_path = base / "test_session_manager"
        src.write_text(TEST_CPP, encoding="utf-8")

        cmd = [
            "g++",
            "-std=c++17",
            "-fPIC",
            "-Wall",
            "-Wextra",
            *nlohmann_inc,
            f"-I{stub.parent.parent}",
            f"-I{ROOT / 'src'}",
            *pkg_flags("--cflags"),
            str(ROOT / "src/chatbot/SessionManager.cpp"),
            str(ROOT / "src/chatbot/SessionStore.cpp"),
            str(ROOT / "src/chatbot/SessionCodec.cpp"),
            str(ROOT / "src/chatbot/MessageSanitizer.cpp"),
            str(ROOT / "src/chatbot/RequestBuilder.cpp"),
            str(ROOT / "src/chatbot/ToolRegistry.cpp"),
            str(ROOT / "src/shell/ShellCommandPolicy.cpp"),
            str(ROOT / "src/chatbot/ContextBudget.cpp"),
            str(ROOT / "src/chatbot/StreamParser.cpp"),
            str(ROOT / "src/chatbot/StreamText.cpp"),
            str(src),
            "-o",
            str(bin_path),
            *pkg_flags("--libs"),
        ]
        subprocess.run(cmd, check=True)
        subprocess.run([str(bin_path)], check=True)


if __name__ == "__main__":
    main()
