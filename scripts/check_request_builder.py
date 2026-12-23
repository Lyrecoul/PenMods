#!/usr/bin/env python3
"""Host-side unit tests for mod::chatbot::RequestBuilder."""

import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

TEST_CPP = r"""
#include "chatbot/RequestBuilder.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <cassert>
#include <iostream>

using namespace mod::chatbot;
using mod::shell::ToolMode;

namespace {

void testStripInlineCitationMarkers() {
    assert(stripInlineCitationMarkers("事实 [citation:1]。").trimmed() == "事实。");
    assert(stripInlineCitationMarkers("Fact [2].") == "Fact.");
    assert(stripInlineCitationMarkers("中文。【3】结束") == "中文。结束");
    assert(stripInlineCitationMarkers("中文【3】结束") == "中文【3】结束");
    assert(stripInlineCitationMarkers("[1] leading") == " leading");

    // Preserve newline when marker starts a line
    assert(stripInlineCitationMarkers("line1\n[1] line2") == "line1\n line2");

    // Protected regions & non-citation brackets must stay untouched
    const QString fenced = "```cpp\nint a = x[1]; // [2]\n```\n正文 [3]。";
    assert(stripInlineCitationMarkers(fenced) == "```cpp\nint a = x[1]; // [2]\n```\n正文。");

    const QString tilde = "~~~\nkeep [1]\n~~~\nafter [2]";
    assert(stripInlineCitationMarkers(tilde) == "~~~\nkeep [1]\n~~~\nafter");

    const QString inlineCode = "use `arr [1]` here [2].";
    assert(stripInlineCitationMarkers(inlineCode) == "use `arr [1]` here.");

    const QString math = R"($$x[1] = 0$$ and $\frac{1}{2} [1]$ and \[a [1]\] and \(b [1]\) ok [2].)";
    assert(stripInlineCitationMarkers(math) == R"($$x[1] = 0$$ and $\frac{1}{2} [1]$ and \[a [1]\] and \(b [1]\) ok.)");

    assert(stripInlineCitationMarkers("foo[1] bar") == "foo[1] bar");
    assert(stripInlineCitationMarkers("array [1,2]") == "array [1,2]");
    assert(stripInlineCitationMarkers("[1]: https://example.com") == "[1]: https://example.com");
    assert(stripInlineCitationMarkers("价格 $5 到 $10 [1]") == "价格 $5 到 $10");
}

void testLatestReminderAndTitle() {
    assert(buildLatestReminderContent(QDate(2026, 11, 22)) == QStringLiteral("2026-11-22,星期日,,App,中文"));
    assert(buildLatestReminderContent(QDate(2026, 11, 23)) == QStringLiteral("2026-11-23,星期一,,App,中文"));
    assert(isPlaceholderSessionTitle(""));
    assert(isPlaceholderSessionTitle("新对话"));
    assert(isPlaceholderSessionTitle("新对话 2"));
    assert(isPlaceholderSessionTitle("未命名对话"));
    assert(!isPlaceholderSessionTitle("关于量子力学的讨论"));
}

void testSelectPdfTransport() {
    PdfTransportOptions o;
    o.apiEndpoint = "https://api.deepseek.com/v1/chat/completions";
    o.model = "deepseek-flash";
    o.deepseekAdapter = true;
    o.capFileParsing = true;
    assert(selectPdfTransport(o) == PdfTransport::DeepSeek);

    o.model = "deepseek-chat";
    assert(selectPdfTransport(o) == PdfTransport::Unsupported);

    o.model = "deepseek-flash";
    o.apiEndpoint = "https://api.deepseek.com/custom/path";
    assert(selectPdfTransport(o) == PdfTransport::Unsupported);

    o.apiEndpoint = "https://api.openai.com/v1/responses";
    o.usesResponsesApi = true;
    o.deepseekAdapter = false;
    o.capFileParsing = false;
    o.capVision = true;
    assert(selectPdfTransport(o) == PdfTransport::Inline);

    o.apiEndpoint = "https://proxy.example.com/v1/chat/completions";
    o.capVision = false;
    o.capPdf = true;
    assert(selectPdfTransport(o) == PdfTransport::Inline);

    o.apiEndpoint = "http://proxy.example.com/v1/chat/completions";
    assert(selectPdfTransport(o) == PdfTransport::Unsupported);
}

void testMessagesToResponsesInput() {
    QJsonArray messages{
        QJsonObject{{"role", "system"}, {"content", "sys"}},
        QJsonObject{
            {"role", "user"},
            {"content", QJsonArray{
                QJsonObject{{"type", "text"}, {"text", "hi"}},
                QJsonObject{{"type", "image_url"}, {"image_url", QJsonObject{{"url", "https://img"}}}},
                QJsonObject{{"type", "file"}, {"file", QJsonObject{{"filename", "a.pdf"}, {"file_data", "data"}}}},
            }},
        },
        QJsonObject{
            {"role", "user"},
            {"content", QJsonArray{QJsonObject{{"type", "input_audio"}, {"data", "abc"}}}},
        },
        QJsonObject{
            {"role", "assistant"},
            {"content", "calling"},
            {"tool_calls", QJsonArray{QJsonObject{
                {"id", "c1"},
                {"type", "function"},
                {"function", QJsonObject{{"name", "web_search"}, {"arguments", R"({"query":"x"})"}}},
            }}},
        },
        QJsonObject{{"role", "tool"}, {"tool_call_id", "c1"}, {"content", "result"}},
    };

    const auto input = messagesToResponsesInput(messages);
    assert(input.size() == 6);
    assert(input[1].toObject()["content"].toArray()[0].toObject()["type"] == "input_text");
    assert(input[1].toObject()["content"].toArray()[1].toObject()["type"] == "input_image");
    assert(input[1].toObject()["content"].toArray()[2].toObject()["type"] == "input_file");
    assert(input[2].toObject()["content"].toArray()[0].toObject()["text"] == "[不支持的媒体输入]");
    assert(input[4].toObject()["type"] == "function_call");
    assert(input[5].toObject()["type"] == "function_call_output");
    assert(input[5].toObject()["call_id"] == "c1");
}

void testBuildChatRequestAndFacts() {
    QJsonArray messages{
        QJsonObject{{"role", "system"}, {"content", "sys"}},
        QJsonObject{{"role", "user"}, {"content", "first"}},
        QJsonObject{{"role", "assistant"}, {"content", "reply"}},
        QJsonObject{{"role", "user"}, {"content", "second"}},
    };

    ChatRequestOptions opts;
    opts.model = "deepseek-flash";
    opts.temperature = 0.5;
    opts.isStreaming = true;
    opts.usesResponsesApi = false;
    opts.capReasoning = true;
    opts.reasoningEffort = "medium";
    opts.deepseekAdapter = true;
    opts.capMetaMarker = true;
    opts.requestNativeTitle = true;
    opts.hasPdf = true;
    opts.toolsEnabled = false;
    opts.reminderDate = QDate(2026, 11, 22);
    opts.extraParams = QJsonObject{
        {"messages", "evil"},
        {"model", "override-blocked"},
        {"title", "override-blocked"},
        {"top_p", 0.9},
        {"tools", QJsonArray{
            QJsonObject{{"type", "function"}, {"function", QJsonObject{{"name", "shell_exec"}}}},
            QJsonObject{{"type", "function"}, {"function", QJsonObject{{"name", "web_search"}}}},
        }},
        {"tool_choice", QJsonObject{{"type", "function"}, {"function", QJsonObject{{"name", "shell_exec"}}}}},
    };

    const auto built = buildChatRequest(opts, messages);
    assert(built.ok);
    assert(built.metaMarkerInjected);
    assert(built.metaMarkerInsertAt == 3);
    assert(built.metaMarkerNextRole == "user");
    assert(built.metaMarkerContent == "2026-11-22,星期日,,App,中文");

    const auto wire = built.body["messages"].toArray();
    assert(wire[3].toObject()["role"] == "latest_reminder");
    assert(wire[4].toObject()["role"] == "user");
    assert(built.body["model"] == "deepseek-flash");
    assert(built.body["title"].toObject()["enabled"] == true);
    assert(built.body["top_p"].toDouble() == 0.9);
    assert(built.body["reasoning_effort"] == "medium");
    assert(built.body["stream_options"].toObject()["include_usage"] == true);

    // shell_exec stripped while web_search kept; shell_exec tool_choice removed
    const auto tools = built.body["tools"].toArray();
    assert(tools.size() == 1);
    assert(tools[0].toObject()["function"].toObject()["name"] == "web_search");
    assert(!built.body.contains("tool_choice"));

    // Responses skips latest_reminder
    opts.usesResponsesApi = true;
    opts.capReasoning = true;
    const auto respBuilt = buildChatRequest(opts, messages);
    assert(respBuilt.ok);
    assert(respBuilt.metaMarkerRouteUnsupported);
    assert(!respBuilt.metaMarkerInjected);
    assert(respBuilt.body["reasoning"].toObject()["effort"] == "medium");
    assert(!respBuilt.body.contains("stream_options"));

    // Facts never include message content
    const QString facts = buildRequestFacts(built.body, "deepseek-flash", false, 512, 1);
    assert(facts.contains("model=deepseek-flash"));
    assert(facts.contains("payload=512B"));
    assert(facts.contains("latest_reminder"));
    assert(!facts.contains("second"));
}

void testSummaryHelpers() {
    ContextCompaction plan;
    plan.outputTokens = 256;
    plan.replayInput = QJsonArray{
        QJsonObject{{"role", "system"}, {"content", "sys"}},
        QJsonObject{{"role", "user"}, {"content", "hello"}},
    };

    // Client-only tools are reused with tool_choice=none
    {
        QJsonObject mainBody{
            {"model", "gpt-4o"},
            {"tools", QJsonArray{QJsonObject{{"type", "function"}, {"function", QJsonObject{{"name", "calc"}}}}}},
        };
        const auto res = buildContextSummaryReplayRequest(mainBody, plan, false, 8192);
        assert(res.ok && res.replayUsed && !res.skippedServerTools);
        assert(res.body["tool_choice"] == "none");
        assert(res.body["tools"].toArray().size() == 1);
        assert(res.body["max_tokens"] == 256);
    }

    // Server tools are skipped
    {
        QJsonObject mainBody{
            {"model", "o3-mini"},
            {"tools", QJsonArray{QJsonObject{{"type", "web_search"}}}},
        };
        const auto res = buildContextSummaryReplayRequest(mainBody, plan, false, 8192);
        assert(res.ok && res.replayUsed && res.skippedServerTools && res.skippedToolsCount == 1);
        assert(!res.body.contains("tools"));
        assert(res.body["max_completion_tokens"] == 256);
    }

    // Over-budget replay returns ok=false
    {
        QJsonObject mainBody{{"model", "gpt-4o"}};
        const auto res = buildContextSummaryReplayRequest(mainBody, plan, false, 10);
        assert(!res.ok && !res.replayUsed);
    }

    // Chunk request & response extraction
    QJsonObject chunkBody;
    assert(buildContextSummaryChunkRequest(
        QJsonObject{{"model", "gpt-4o"}}, "prev", "new chunk", 256, false, 8192, &chunkBody));
    assert(chunkBody["messages"].toArray()[1].toObject()["content"].toString().contains("prev"));

    const QJsonObject chatResp{
        {"choices", QJsonArray{QJsonObject{
            {"finish_reason", "stop"},
            {"message", QJsonObject{{"content", "<think>secret</think>摘要内容"}}},
        }}},
    };
    assert(extractContextSummaryText(chatResp, false) == "摘要内容");
    assert(extractContextSummaryText(QJsonObject{{"status", "incomplete"}}, true).isEmpty());
}

void testAutoTitleHelpers() {
    QVector<MessageData> msgs;
    MessageData u1; u1.role = "user"; u1.content = "你好，帮我解释 C++ 智能指针";
    MessageData bad; bad.role = "user"; bad.content = "data:image/png;base64,AAAA";
    MessageData a1; a1.role = "assistant"; a1.content = "智能指针包括 unique_ptr 和 shared_ptr";
    msgs << u1 << bad << a1;
    const QString prompt = buildAutoTitlePrompt(msgs);
    assert(prompt.contains("智能指针"));
    assert(!prompt.contains("data:image"));

    const QJsonObject extra{
        {"tools", QJsonArray{}},
        {"messages", QJsonArray{}},
        {"temperature", 0.3},
    };
    const auto reasoningBody = buildAutoTitleRequestBody("deepseek-reasoner", extra, prompt, false, false);
    assert(!reasoningBody.contains("tools"));
    assert(reasoningBody["temperature"].toDouble() == 0.3);
    assert(reasoningBody["max_tokens"] == 128);

    const auto o3Body = buildAutoTitleRequestBody("o3-mini", extra, prompt, false, false);
    assert(o3Body["max_completion_tokens"] == 128);

    const auto respBody = buildAutoTitleRequestBody("gpt-4o-mini", extra, prompt, true, false);
    assert(respBody["max_output_tokens"] == 64);
    assert(respBody["store"] == false);

    assert(extractAutoTitleResponse(
               R"({"choices":[{"finish_reason":"stop","message":{"content":"<think>x</think> C++ 智能指针"}}]})",
               false, false) == "C++ 智能指针");
    assert(extractAutoTitleResponse(
               R"({"stop_reason":"end_turn","content":[{"type":"text","text":"标题"}]})",
               false, true) == "标题");
    assert(extractAutoTitleResponse(
               R"({"status":"completed","output":[{"type":"message","content":[{"type":"output_text","text":"Resp 标题"}]}]})",
               true, false) == "Resp 标题");
    const QByteArray longTitle =
        QByteArray(R"({"choices":[{"finish_reason":"stop","message":{"content":")") + QByteArray(90, 'x') + QByteArray(R"("}}]})");
    assert(extractAutoTitleResponse(longTitle, false, false).isEmpty());
}

void testFormatApiHttpError() {
    QString detail;
    const QString e401 = formatApiHttpError(401, QNetworkReply::AuthenticationRequiredError, "unauth", R"({"error":{"message":"bad key"}})", 0, &detail);
    assert(detail == "bad key");
    assert(e401.contains("401") && e401.contains("bad key") && e401.contains("密钥"));

    const QString e400 = formatApiHttpError(400, QNetworkReply::ProtocolInvalidOperationError, "bad", "", 3);
    assert(e400.contains("400") && e400.contains("已自动清洗 3 处"));

    assert(formatApiHttpError(429, QNetworkReply::UnknownNetworkError, "", "", 0).contains("频率过高"));
    assert(formatApiHttpError(502, QNetworkReply::UnknownNetworkError, "", "", 0).contains("服务端异常"));
    assert(formatApiHttpError(0, QNetworkReply::HostNotFoundError, "nf", "", 0).contains("无法连接"));
}

void testMessageSerializationAndAssembly() {
    MessageSerializeOptions opts;
    opts.capVision = true;
    opts.capAudio = false;
    opts.resolveImageUrl = [](const MessagePart& p) { return p.name == "missing" ? QString() : QStringLiteral("data:image/png;base64,OK"); };

    // Tool message
    MessageData toolMsg;
    toolMsg.role = "tool";
    toolMsg.toolCallId = " call-1 ";
    toolMsg.content = "ok";
    const auto toolJson = serializeMessageToJson(toolMsg, opts);
    assert(toolJson["tool_call_id"] == "call-1");
    assert(toolJson["content"] == "ok");

    // Empty tool_calls omitted
    MessageData assistantMsg;
    assistantMsg.role = "assistant";
    assistantMsg.content = "hi";
    assistantMsg.toolCallsJson = "[]";
    const auto assistantJson = serializeMessageToJson(assistantMsg, opts);
    assert(!assistantJson.contains("tool_calls"));

    // Multimodal gating: pdf -> penmods_pdf, text file skipped, audio gated off, missing image skipped
    MessageData userMsg;
    userMsg.role = "user";
    userMsg.content = "fallback";
    MessagePart pdf; pdf.type = "file"; pdf.mimeType = "application/pdf"; pdf.localPath = "/a.pdf"; pdf.name = "a.pdf";
    MessagePart txtFile; txtFile.type = "file"; txtFile.mimeType = "text/plain"; txtFile.localPath = "/a.txt";
    MessagePart audio; audio.type = "input_audio"; audio.data = "AA"; audio.format = "mp3";
    MessagePart imgOk; imgOk.type = "image_url"; imgOk.name = "ok.png";
    MessagePart imgMiss; imgMiss.type = "image_url"; imgMiss.name = "missing";
    userMsg.parts << pdf << txtFile << audio << imgOk << imgMiss;

    const auto userJson = serializeMessageToJson(userMsg, opts);
    const auto content = userJson["content"].toArray();
    assert(content.size() == 2);
    assert(content[0].toObject()["type"] == "penmods_pdf");
    assert(content[1].toObject()["image_url"].toObject()["url"] == "data:image/png;base64,OK");

    // Only missing image falls back to msg.content
    MessageData missOnly;
    missOnly.role = "user";
    missOnly.content = "fallback";
    missOnly.parts << imgMiss;
    assert(serializeMessageToJson(missOnly, opts)["content"].toString() == "fallback");

    // buildApiMessages skips empty assistant messages and prepends user text
    MessageData emptyAssistant; emptyAssistant.role = "assistant";
    const auto built = buildApiMessages({emptyAssistant, assistantMsg}, "SYS", opts, "hello", {imgOk});
    assert(built.size() == 3);
    assert(built[0].toObject()["role"] == "system");
    assert(built[1].toObject()["content"] == "hi");
    assert(built[2].toObject()["content"].toArray()[0].toObject()["text"] == "hello");

    const auto fromHist = buildApiMessagesFromHistory({emptyAssistant, assistantMsg}, "SYS", opts);
    assert(fromHist.size() == 2);
}

} // namespace

int main() {
    testStripInlineCitationMarkers();
    testLatestReminderAndTitle();
    testSelectPdfTransport();
    testMessagesToResponsesInput();
    testBuildChatRequestAndFacts();
    testSummaryHelpers();
    testAutoTitleHelpers();
    testFormatApiHttpError();
    testMessageSerializationAndAssembly();
    std::cout << "PASS: RequestBuilder pure helpers, conversion, summary, title and HTTP error formatting verified\n";
    return 0;
}
"""


def pkg_flags(*args: str) -> list[str]:
    return subprocess.check_output(["pkg-config", *args, "Qt5Core", "Qt5Network"], text=True).split()


def main() -> None:
    with tempfile.TemporaryDirectory(prefix="penmods-request-builder-") as tmp:
        tmp_path = Path(tmp)
        src = tmp_path / "test_request_builder.cpp"
        bin_path = tmp_path / "test_request_builder"
        src.write_text(TEST_CPP, encoding="utf-8")

        cmd = [
            "g++",
            "-std=c++17",
            "-fPIC",
            "-Wall",
            "-Wextra",
            f"-I{ROOT / 'src'}",
            *pkg_flags("--cflags"),
            str(ROOT / "src/chatbot/RequestBuilder.cpp"),
            str(ROOT / "src/chatbot/MessageSanitizer.cpp"),
            str(ROOT / "src/chatbot/ToolRegistry.cpp"),
            str(ROOT / "src/chatbot/ContextBudget.cpp"),
            str(ROOT / "src/chatbot/StreamParser.cpp"),
            str(ROOT / "src/chatbot/StreamText.cpp"),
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
