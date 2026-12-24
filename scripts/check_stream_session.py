#!/usr/bin/env python3
"""Host-side unit tests for mod::chatbot::StreamSession."""

import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

TEST_CPP = r"""
#include "chatbot/StreamSession.h"

#include <QJsonDocument>
#include <cassert>
#include <iostream>
#include <vector>

using namespace mod::chatbot;

namespace {

struct Harness {
    StreamSession        session;
    bool                 cancelled = false;
    QString              chunks;
    QString              reasoning;
    QString              lastTitle;
    QString              lastError;
    QString              lastToolCalls;
    QString              lastCommittedContent;
    QString              lastCommittedReasoning;
    QString              lastCommittedTools;
    int                  usageCommits      = 0;
    int                  streamEnds        = 0;
    int                  completedRounds   = 0;
    int                  partialPersists   = 0;
    int                  incompleteCleaned = 0;
    int                  generatedCount    = 0;
    int                  preparedTools     = 0;
    int                  serverUpdates     = 0;
    int                  messagesChanged   = 0;
    QString              receivedContent;
    std::vector<QString> eventOrder;
    std::vector<std::string> warnings;

    Harness() {
        StreamSession::Callbacks cb;
        cb.isCancelled        = [&]() { return cancelled; };
        cb.sanitizeAnswerText = [](const QString& s) { return s; };
        cb.onStreamChunk      = [&](const QString& t) { chunks += t; };
        cb.onReasoningChunk   = [&](const QString& t) { reasoning += t; };
        cb.onCommitUsage      = [&]() { ++usageCommits; };
        cb.onNativeTitle      = [&](const QString& t) { lastTitle = t; };
        cb.onPrepareTool      = [&](int, const QJsonObject&) { ++preparedTools; };
        cb.onUpdateServerTool = [&](const QJsonObject&, const QString&) { ++serverUpdates; };
        cb.onPersistGeneratedImages = [](const QJsonArray&, QStringList*) -> QVector<MessagePart> {
            MessagePart p;
            p.type      = "image_url";
            p.localPath = "/tmp/gen.png";
            return {p};
        };
        cb.onGeneratedImages = [&](const QVector<MessagePart>& imgs) { generatedCount = imgs.size(); };
        cb.onCommitAssistantMessage = [&](const QString& c, const QString& r, const QString& tc,
                                          const QVector<MessagePart>&, bool emitChanged) {
            lastCommittedContent   = c;
            lastCommittedReasoning = r;
            lastCommittedTools     = tc;
            if (emitChanged) ++messagesChanged;
        };
        cb.onPersistPartialResponse = [&]() { ++partialPersists; };
        cb.onDispatchToolCalls      = [&](const QString& tc) { lastToolCalls = tc; };
        cb.onCompletedRound         = [&]() { ++completedRounds; };
        cb.onMessageReceived        = [&](const QString& c, bool) { receivedContent = c; };
        cb.onMessagesChanged        = [&]() { ++messagesChanged; };
        cb.onFinishIncompleteTools  = [&]() { ++incompleteCleaned; };
        cb.onError                  = [&](const QString& e) {
            lastError = e;
            eventOrder.push_back("error");
        };
        cb.onStreamEnd = [&]() {
            ++streamEnds;
            eventOrder.push_back("streamEnd");
        };
        cb.logWarn = [&](const std::string& w) { warnings.push_back(w); };
        session.setCallbacks(std::move(cb));
    }
};

void testThinkTagSplitting() {
    Harness h;
    h.session.beginRequest(false);
    h.session.emitContentChunk("Hi <thi");
    h.session.emitContentChunk("nk>deep thought</th");
    h.session.emitContentChunk("ink> world");
    h.session.flushEmbeddedContent();
    assert(h.reasoning == "deep thought");
    assert(h.chunks == "Hi  world");

    // Standalone truncated open tag is discarded at flush
    Harness ht;
    ht.session.beginRequest(false);
    ht.session.emitContentChunk("<thi");
    ht.session.flushEmbeddedContent();
    assert(ht.chunks.isEmpty() && ht.reasoning.isEmpty());
}

void testReclassifyFinalAnswer() {
    Harness h;
    h.session.beginRequest(false);
    h.session.emitContentChunk("Answer");
    // Direct test via non-streaming embedded think
    StreamSession::ReplyOutcome out;
    out.isStream = false;
    out.body     = R"({"choices":[{"finish_reason":"stop","message":{"content":"<think>r</think>final"}}]})";
    h.session.handleFinished(out);
    assert(h.lastCommittedReasoning == "r");
    assert(h.lastCommittedContent == "final");
    assert(h.completedRounds == 1);
    assert(h.usageCommits == 1); // commits once even without usage field
    assert(h.receivedContent == "final");
}

void testChatCompletionsStreamAndErrorOrder() {
    Harness h;
    h.session.beginRequest(false);
    h.session.beginStream(false, true);
    h.session.feedChunk(
        "data: {\"choices\":[{\"delta\":{\"title\":\"My Title\",\"content\":\"Hel\"}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"content\":\"lo\",\"tool_calls\":[{\"index\":0,\"id\":\"c1\",\"type\":\"function\",\"function\":{\"name\":\"sh\",\"arguments\":\"{}\"}}]}}]}\n\n"
        "data: {\"choices\":[{\"finish_reason\":\"stop\",\"delta\":{}}]}\n\n"
        "data: [DONE]\n\n"
    );
    assert(h.lastTitle == "My Title");
    assert(h.preparedTools == 1);
    assert(h.lastCommittedContent == "Hello");
    assert(!h.lastToolCalls.isEmpty());
    assert(h.streamEnds == 1);
    assert(h.completedRounds == 1);
    assert(h.incompleteCleaned == 1);

    // FinishStream is idempotent
    h.session.finishStream(false);
    assert(h.streamEnds == 1);

    // Stream error fires onError BEFORE streamEnd
    Harness he;
    he.session.beginRequest(false);
    he.session.beginStream(false, false);
    he.session.feedChunk("data: {\"error\":{\"message\":\"boom\"}}\n\n");
    assert(he.eventOrder.size() == 2);
    assert(he.eventOrder[0] == "error" && he.eventOrder[1] == "streamEnd");
    assert(he.partialPersists == 1);
}

void testResponsesStreamCompletedWithImages() {
    Harness h;
    h.session.beginRequest(true);
    h.session.beginStream(true, false);
    h.session.feedChunk(
        "data: {\"type\":\"response.completed\",\"response\":{\"status\":\"completed\",\"output\":[{\"type\":\"image_generation_call\",\"id\":\"ig1\",\"status\":\"completed\"}]}}\n\n"
    );
    assert(h.serverUpdates == 1);
    assert(h.generatedCount == 1);
    assert(h.lastCommittedContent == QStringLiteral("已生成图片"));
    assert(h.streamEnds == 1);
}

void testNonStreamEdgeCasesAndHttpErrors() {
    // 200 with error body
    {
        Harness h;
        StreamSession::ReplyOutcome out;
        out.body = R"({"error":{"message":"upstream fail"}})";
        h.session.handleFinished(out);
        assert(h.lastError.contains("upstream fail"));
    }
    // Empty choices
    {
        Harness h;
        StreamSession::ReplyOutcome out;
        out.body = R"({"choices":[]})";
        h.session.handleFinished(out);
        assert(h.lastError.contains("choices"));
    }
    // Malformed JSON
    {
        Harness h;
        StreamSession::ReplyOutcome out;
        out.body = "{not json";
        h.session.handleFinished(out);
        assert(h.lastError.contains("JSON"));
    }
    // Responses incomplete
    {
        Harness h;
        StreamSession::ReplyOutcome out;
        out.usesResponsesApi = true;
        out.body             = R"({"status":"incomplete","incomplete_details":{"reason":"max_output_tokens"}})";
        h.session.handleFinished(out);
        assert(h.lastError.contains("max_output_tokens"));
    }
    // Cancelled OperationCanceledError -> silent
    {
        Harness h;
        h.cancelled = true;
        StreamSession::ReplyOutcome out;
        out.error = QNetworkReply::OperationCanceledError;
        h.session.handleFinished(out);
        assert(h.lastError.isEmpty());
    }
    // HTTP 400 logs lastRequestFacts
    {
        Harness h;
        h.session.setLastRequestFacts("msgs=3");
        StreamSession::ReplyOutcome out;
        out.error      = QNetworkReply::ProtocolInvalidOperationError;
        out.httpStatus = 400;
        out.body       = R"({"error":{"message":"bad request"}})";
        h.session.handleFinished(out);
        assert(!h.lastError.isEmpty());
        assert(!h.warnings.empty() && h.warnings[0].find("msgs=3") != std::string::npos);
    }
}

} // namespace

int main() {
    testThinkTagSplitting();
    testReclassifyFinalAnswer();
    testChatCompletionsStreamAndErrorOrder();
    testResponsesStreamCompletedWithImages();
    testNonStreamEdgeCasesAndHttpErrors();
    std::cout << "PASS: StreamSession think tags, streaming/non-streaming protocols and error handling verified\n";
    return 0;
}
"""


def pkg_flags(*args: str) -> list[str]:
    return subprocess.check_output(["pkg-config", *args, "Qt5Core", "Qt5Network"], text=True).split()


def main() -> None:
    with tempfile.TemporaryDirectory(prefix="penmods-stream-session-") as tmp:
        tmp_path = Path(tmp)
        src = tmp_path / "test_stream_session.cpp"
        bin_path = tmp_path / "test_stream_session"
        src.write_text(TEST_CPP, encoding="utf-8")

        cmd = [
            "g++",
            "-std=c++17",
            "-fPIC",
            "-Wall",
            "-Wextra",
            f"-I{ROOT / 'src'}",
            *pkg_flags("--cflags"),
            str(ROOT / "src/chatbot/StreamSession.cpp"),
            str(ROOT / "src/chatbot/StreamParser.cpp"),
            str(ROOT / "src/chatbot/StreamText.cpp"),
            str(ROOT / "src/chatbot/RequestBuilder.cpp"),
            str(ROOT / "src/chatbot/MessageSanitizer.cpp"),
            str(ROOT / "src/chatbot/ToolRegistry.cpp"),
            str(ROOT / "src/shell/ShellCommandPolicy.cpp"),
            str(ROOT / "src/chatbot/ContextBudget.cpp"),
            str(src),
            "-o",
            str(bin_path),
            *pkg_flags("--libs"),
        ]
        subprocess.run(cmd, check=True)
        subprocess.run([str(bin_path)], check=True)


if __name__ == "__main__":
    main()
