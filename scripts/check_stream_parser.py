#!/usr/bin/env python3
"""Compile the production SSE stream parser with host Qt and exercise its protocols.

Requires g++ and pkg-config + Qt5Core. Compiles StreamParser.cpp + StreamText.cpp directly.
"""
import subprocess
import tempfile
from pathlib import Path

root = Path(__file__).resolve().parents[1]

source = r"""#include <QtCore>
#include <cassert>
#include <iostream>
#include "chatbot/StreamParser.h"

using namespace mod::chatbot;

static QByteArray sse(const QString& json) {
    return ("data: " + json + "\n\n").toUtf8();
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);

    // 1. Helper functions
    assert(extractHttpErrorMessage(R"({"error":{"message":"bad key"}})") == "bad key");
    assert(extractHttpErrorMessage(R"({"error":"flat err"})") == "flat err");
    assert(extractHttpErrorMessage(R"({"message":"top msg"})") == "top msg");
    assert(extractHttpErrorMessage(R"({"detail":"detail msg"})") == "detail msg");
    assert(extractHttpErrorMessage("plain\n  error").toStdString() == "plain error");
    assert(extractHttpErrorMessage(QByteArray(300, 'a')).size() == 201); // 200 + ellipsis
    assert(extractHttpErrorMessage("").isEmpty());

    assert(extractSessionTitle(QJsonObject{
        {"choices", QJsonArray{QJsonObject{{"delta", QJsonObject{{"title", " Delta Title "}}}}}}
    }) == "Delta Title");
    assert(extractSessionTitle(QJsonObject{
        {"choices", QJsonArray{QJsonObject{{"message", QJsonObject{{"title", "Msg Title"}}}}}}
    }) == "Msg Title");
    assert(extractSessionTitle(QJsonObject{
        {"response", QJsonObject{{"title", "Resp Title"}}}
    }) == "Resp Title");
    assert(extractSessionTitle(QJsonObject{{"title", "Direct"}}) == "Direct");

    // 2. Chat Completions: truncated chunks, reasoning, content, tool calls, usage, title, [DONE]
    {
        StreamParser p(StreamProtocol::ChatCompletions, true);
        QByteArray chunk1 = "data: {\"choices\":[{\"delta\":{\"reasoning_content\":\"think\",\"content\":\"He";
        auto ev1 = p.feed(chunk1);
        assert(ev1.isEmpty());
        assert(!p.pendingBuffer().isEmpty());

        QByteArray chunk2 = "llo\"}}]}\n\n";
        auto ev2 = p.feed(chunk2);
        assert(ev2.size() == 2);
        assert(ev2[0].type == StreamEventType::ReasoningDelta && ev2[0].text == "think");
        assert(ev2[1].type == StreamEventType::ContentDelta && ev2[1].text == "Hello");

        // Tool call assembled across chunks
        auto ev3 = p.feed(sse(R"({"choices":[{"delta":{"tool_calls":[{"index":0,"id":"call_1","function":{"name":"sea","arguments":"{\"q\":"}}]}}]})"));
        assert(ev3.size() == 1 && ev3[0].type == StreamEventType::ToolCallUpdate);
        assert(ev3[0].toolIndex == 0);
        assert(ev3[0].payload["id"].toString() == "call_1");
        assert(ev3[0].payload["function"].toObject()["name"].toString() == "sea");

        auto ev4 = p.feed(sse(R"({"choices":[{"delta":{"tool_calls":[{"index":0,"function":{"name":"rch","arguments":"\"hi\"}"}}]}}]})"));
        assert(ev4.size() == 1 && ev4[0].type == StreamEventType::ToolCallUpdate);
        assert(ev4[0].payload["function"].toObject()["name"].toString() == "search");
        assert(ev4[0].payload["function"].toObject()["arguments"].toString() == "{\"q\":\"hi\"}");

        // Usage + native title + finish_reason + [DONE]
        auto ev5 = p.feed(sse(R"({"usage":{"prompt_tokens":10,"completion_tokens":5},"choices":[{"finish_reason":"stop","delta":{"title":"My Chat"}}]})"));
        assert(ev5.size() == 3);
        assert(ev5[0].type == StreamEventType::Usage && ev5[0].payload["prompt_tokens"].toInt() == 10);
        assert(ev5[1].type == StreamEventType::NativeTitle && ev5[1].text == "My Chat");
        assert(ev5[2].type == StreamEventType::FinishReason && ev5[2].flag == true);

        auto ev6 = p.feed("data: [DONE]\n");
        assert(ev6.size() == 1 && ev6[0].type == StreamEventType::Done);
    }

    // 3. Chat Completions: HTTP 200 wrapped error object
    {
        StreamParser p(StreamProtocol::ChatCompletions, false);
        auto ev = p.feed(sse(R"({"error":{"message":"rate limit exceeded"}})"));
        assert(ev.size() == 1);
        assert(ev[0].type == StreamEventType::Error);
        assert(ev[0].text == "rate limit exceeded");
    }

    // 4. Chat Completions: finish_reason != stop (e.g. tool_calls) & no [DONE]
    {
        StreamParser p(StreamProtocol::ChatCompletions, false);
        auto ev = p.feed(sse(R"({"choices":[{"finish_reason":"tool_calls","delta":{}}]})"));
        assert(ev.size() == 1 && ev[0].type == StreamEventType::FinishReason && ev[0].flag == false);
    }

    // 5. Chat Completions: trailing complete JSON without newline still parses
    {
        StreamParser p(StreamProtocol::ChatCompletions, false);
        auto ev = p.feed(R"(data: {"choices":[{"delta":{"content":"ok"}}]})");
        assert(ev.size() == 1 && ev[0].type == StreamEventType::ContentDelta && ev[0].text == "ok");
    }

    // 6. Responses API: text delta, reasoning delta & fallback, function call lifecycle, server tool, completed
    {
        StreamParser p(StreamProtocol::Responses, true);

        auto ev1 = p.feed(sse(R"({"type":"response.output_text.delta","delta":"hi"})"));
        assert(ev1.size() == 1 && ev1[0].type == StreamEventType::ContentDelta && ev1[0].text == "hi");

        auto ev2 = p.feed(sse(R"({"type":"response.reasoning_summary_text.delta","delta":"step1"})"));
        assert(ev2.size() == 1 && ev2[0].type == StreamEventType::ReasoningDelta && ev2[0].text == "step1");

        auto ev3 = p.feed(sse(R"({"type":"response.reasoning_text.done","text":"full"})"));
        assert(ev3.size() == 1 && ev3[0].type == StreamEventType::ReasoningFallback && ev3[0].text == "full");

        // Function call added -> arguments.delta -> done
        auto ev4 = p.feed(sse(R"({"type":"response.output_item.added","item":{"type":"function_call","id":"item_1","call_id":"call_9","name":"lookup","arguments":""}})"));
        assert(ev4.size() == 1 && ev4[0].type == StreamEventType::ToolCallUpdate && ev4[0].toolIndex == 0);
        assert(ev4[0].payload["id"].toString() == "call_9");

        auto ev5 = p.feed(sse(R"({"type":"response.function_call_arguments.delta","item_id":"item_1","delta":"{\"x\":1}"})"));
        assert(ev5.size() == 1 && ev5[0].type == StreamEventType::ToolCallUpdate && ev5[0].toolIndex == 0);
        assert(ev5[0].payload["function"].toObject()["arguments"].toString() == "{\"x\":1}");

        auto ev6 = p.feed(sse(R"({"type":"response.output_item.done","item":{"type":"function_call","id":"item_1","call_id":"call_9","name":"lookup","arguments":"{\"x\":1}"}})"));
        assert(ev6.size() == 1 && ev6[0].type == StreamEventType::ToolCallUpdate && ev6[0].toolIndex == 0);

        // Server tool state
        auto ev7 = p.feed(sse(R"({"type":"response.web_search_call.in_progress","item_id":"ws_1"})"));
        assert(ev7.size() == 1 && ev7[0].type == StreamEventType::ServerToolState && ev7[0].text == "running" && ev7[0].hasProgress && !ev7[0].flag);
        auto ev8 = p.feed(sse(R"({"type":"response.web_search_call.completed","item_id":"ws_1"})"));
        assert(ev8.size() == 1 && ev8[0].type == StreamEventType::ServerToolState && ev8[0].text == "done" && ev8[0].hasProgress && ev8[0].flag);

        // response.completed with usage + title + output
        auto ev9 = p.feed(sse(R"({"type":"response.completed","response":{"status":"completed","title":"Resp Chat","usage":{"input_tokens":7},"output":[{"type":"message","content":[{"type":"output_text","text":"done"}]}]}})"));
        assert(ev9.size() == 3);
        assert(ev9[0].type == StreamEventType::NativeTitle && ev9[0].text == "Resp Chat");
        assert(ev9[1].type == StreamEventType::Usage && ev9[1].payload["input_tokens"].toInt() == 7);
        assert(ev9[2].type == StreamEventType::ResponseCompleted);
        assert(responseOutputText(ev9[2].output) == "done");
    }

    // 7. Responses API: response.completed with non-completed status -> Error
    {
        StreamParser p(StreamProtocol::Responses, false);
        auto ev = p.feed(sse(R"({"type":"response.completed","response":{"status":"incomplete","incomplete_details":{"reason":"max_output_tokens"}}})"));
        assert(ev.size() == 1 && ev[0].type == StreamEventType::Error && ev[0].text == "max_output_tokens" && ev[0].flag);
    }

    // 8. Responses API: response.failed
    {
        StreamParser p(StreamProtocol::Responses, false);
        auto ev = p.feed(sse(R"({"type":"response.failed","response":{"error":{"message":"boom"}}})"));
        assert(ev.size() == 1 && ev[0].type == StreamEventType::Error && ev[0].text == "boom");
    }

    // 9. Responses API: output extractors
    {
        QJsonArray out{
            QJsonObject{{"type", "reasoning"},
                        {"summary", QJsonArray{QJsonObject{{"type", "summary_text"}, {"text", "sum"}}}},
                        {"content", QJsonArray{QJsonObject{{"type", "reasoning_text"}, {"text", "raw"}}}}},
            QJsonObject{{"type", "message"},
                        {"content", QJsonArray{QJsonObject{{"type", "output_text"}, {"text", "ans"}}}}},
            QJsonObject{{"type", "function_call"}, {"call_id", "c1"}, {"name", "f"}, {"arguments", "{}"}}
        };
        assert(responseOutputReasoning(out) == "raw");
        assert(responseOutputText(out) == "ans");
        auto tc = QJsonDocument::fromJson(responseOutputToolCalls(out).toUtf8()).array();
        assert(tc.size() == 1 && tc[0].toObject()["id"].toString() == "c1");
    }

    std::cout << "PASS: StreamParser (Chat Completions, Responses, chunking, errors, titles, usage, tool calls) verified\n";
    return 0;
}
"""

flags = subprocess.check_output(["pkg-config", "--cflags", "--libs", "Qt5Core"], text=True).split()
with tempfile.TemporaryDirectory(prefix="penmods-stream-parser-test-") as directory:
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
            str(root / "src/chatbot/StreamText.cpp"),
            str(root / "src/chatbot/StreamParser.cpp"),
            str(test_source),
            "-o",
            str(executable),
            *flags,
        ],
        check=True,
    )
    subprocess.run([str(executable)], check=True)
