#!/usr/bin/env python3
"""Compile the production chat message sanitizer with host Qt and exercise its rules.

Requires g++ and pkg-config + Qt5Core. Compiles src/chatbot/MessageSanitizer.cpp
directly; no device or vendor binary needed.
"""
import subprocess
import tempfile
from pathlib import Path

root = Path(__file__).resolve().parents[1]

source = r"""#include <QtCore>
#include <cassert>
#include <iostream>
#include "chatbot/MessageSanitizer.h"

using namespace mod::chatbot;

static QJsonObject call(const QString& id, const QString& name, const QJsonValue& args) {
    return QJsonObject{{"id", id}, {"type", "function"},
                       {"function", QJsonObject{{"name", name}, {"arguments", args}}}};
}

static QJsonArray sampleCalls() {
    QJsonArray calls;
    calls.append(call("call_1", "shell_exec", QStringLiteral("{\"command\":\"ls\"}")));
    calls.append(call("call_2", "web_search", QStringLiteral("{\"query\":\"x\"}")));
    return calls;
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);

    // --- normalizedToolArguments ---
    {
        bool repaired = false;
        assert(normalizedToolArguments(QJsonValue(QStringLiteral("{\"a\": 1}")), &repaired) == "{\"a\":1}");
        assert(!repaired);
        repaired = false;
        assert(normalizedToolArguments(QJsonValue(QStringLiteral("not json")), &repaired) == "{}");
        assert(repaired);
        repaired = false;
        assert(normalizedToolArguments(QJsonValue(), &repaired) == "{}");
        assert(repaired);
        repaired = false;
        assert(normalizedToolArguments(QJsonValue(QJsonObject{{"a", 1}}), &repaired) == "{\"a\":1}");
        assert(repaired);
    }

    // --- normalizedToolCalls ---
    {
        QJsonObject dirty = call(" call_1 ", " shell_exec ", QJsonValue(QStringLiteral("{bad")));
        dirty["index"] = 0;
        QJsonArray input;
        input.append(dirty);
        input.append(call("", "x", QStringLiteral("{}")));
        input.append(call("call_2", "", QStringLiteral("{}")));
        input.append(call("call_1", "dup", QStringLiteral("{}")));
        int repaired = 0;
        const QJsonArray out = normalizedToolCalls(input, &repaired);
        assert(out.size() == 1);
        assert(out[0].toObject()["id"].toString() == "call_1");
        assert(out[0].toObject()["function"].toObject()["name"].toString() == "shell_exec");
        assert(out[0].toObject()["function"].toObject()["arguments"].toString() == "{}");
        assert(!out[0].toObject().contains("index"));
        assert(repaired > 0);
    }

    // --- normalizedToolContent ---
    {
        bool repaired = false;
        assert(normalizedToolContent(QJsonValue(QString()), &repaired) == QStringLiteral("[工具没有返回内容]"));
        assert(!repaired);
        repaired = false;
        QJsonArray parts;
        parts.append(QJsonObject{{"type", "text"}, {"text", "a"}});
        parts.append(QJsonObject{{"type", "text"}, {"text", "b"}});
        assert(normalizedToolContent(QJsonValue(parts), &repaired) == "ab");
        assert(repaired);
    }

    // --- normalizeToolMessageSequence: missing tool result gets a placeholder ---
    {
        QJsonArray messages;
        messages.append(QJsonObject{{"role", "user"}, {"content", "hi"}});
        messages.append(QJsonObject{{"role", "assistant"}, {"content", ""}, {"tool_calls", sampleCalls()}});
        normalizeToolMessageSequence(messages);
        assert(messages.size() == 4);
        assert(messages[2].toObject()["role"].toString() == "tool");
        assert(messages[2].toObject()["tool_call_id"].toString() == "call_1");
        assert(messages[3].toObject()["tool_call_id"].toString() == "call_2");
        assert(messages[2].toObject()["content"].toString() == pendingToolResultText());
        assert(validateRequestMessages(messages).isEmpty());
    }

    // --- normalizeToolMessageSequence: orphan tool results dropped, duplicate ids remapped ---
    {
        QJsonArray messages;
        messages.append(QJsonObject{{"role", "tool"}, {"tool_call_id", "ghost"}, {"content", "x"}});
        messages.append(QJsonObject{{"role", "assistant"}, {"content", ""}, {"tool_calls", sampleCalls()}});
        messages.append(QJsonObject{{"role", "tool"}, {"tool_call_id", "call_1"}, {"content", "r1"}});
        messages.append(QJsonObject{{"role", "tool"}, {"tool_call_id", "call_2"}, {"content", "r2"}});
        messages.append(QJsonObject{{"role", "assistant"}, {"content", ""}, {"tool_calls", sampleCalls()}});
        messages.append(QJsonObject{{"role", "tool"}, {"tool_call_id", "call_1"}, {"content", "r3"}});
        messages.append(QJsonObject{{"role", "tool"}, {"tool_call_id", "call_2"}, {"content", "r4"}});
        normalizeToolMessageSequence(messages);
        assert(validateRequestMessages(messages).isEmpty());
        // Two assistant calls remain, each followed by two results, all ids unique.
        QSet<QString> ids;
        int assistants = 0;
        for (const auto& value : messages) {
            const QJsonObject message = value.toObject();
            if (message["role"] == "assistant") {
                ++assistants;
                for (const auto& c : message["tool_calls"].toArray()) {
                    const QString id = c.toObject()["id"].toString();
                    assert(!ids.contains(id));
                    ids.insert(id);
                }
            }
        }
        assert(assistants == 2);
        assert(ids.size() == 4);
        assert(messages.size() == 6);
    }

    // --- normalizeToolMessageSequence: empty assistant shell dropped, plain messages kept ---
    {
        QJsonArray messages;
        messages.append(QJsonObject{{"role", "user"}, {"content", "hi"}});
        messages.append(QJsonObject{{"role", "assistant"}, {"content", ""}});
        normalizeToolMessageSequence(messages);
        assert(messages.size() == 1);
        assert(messages[0].toObject()["role"].toString() == "user");
    }

    // --- sanitizeRequestMessages ---
    {
        QJsonArray messages;
        messages.append(QJsonObject{{"role", "bogus"}, {"content", "x"}});
        messages.append(QJsonObject{{"role", "user"}, {"content", "   "}});
        messages.append(QJsonObject{{"role", "assistant"}, {"content", ""}});
        messages.append(QJsonObject{{"role", "user"}, {"content", "hi"}});
        QJsonArray emptyParts;
        emptyParts.append(QJsonObject{{"type", "text"}, {"text", ""}});
        messages.append(QJsonObject{{"role", "user"}, {"content", emptyParts}});
        messages.append(QJsonObject{{"role", "tool"}, {"tool_call_id", "c1"}, {"content", ""}});
        QStringList issues;
        const int repaired = sanitizeRequestMessages(messages, &issues);
        assert(repaired > 0);
        assert(messages.size() == 3);
        assert(messages[0].toObject()["content"].toString() == "hi");
        assert(messages[1].toObject()["content"].toString() == QStringLiteral("[附件内容已失效]"));
        assert(messages[2].toObject()["content"].toString() == QStringLiteral("[工具没有返回内容]"));
        assert(!issues.isEmpty());
    }

    // --- validateRequestMessages ---
    {
        QJsonArray valid;
        valid.append(QJsonObject{{"role", "user"}, {"content", "hi"}});
        valid.append(QJsonObject{{"role", "assistant"}, {"content", ""}, {"tool_calls", sampleCalls()}});
        valid.append(QJsonObject{{"role", "tool"}, {"tool_call_id", "call_1"}, {"content", "a"}});
        valid.append(QJsonObject{{"role", "tool"}, {"tool_call_id", "call_2"}, {"content", "b"}});
        assert(validateRequestMessages(valid).isEmpty());

        QJsonArray missing = valid;
        missing.removeLast();
        assert(validateRequestMessages(missing).contains(QStringLiteral("还缺")));

        QJsonArray mismatched = valid;
        mismatched[2] = QJsonObject{{"role", "tool"}, {"tool_call_id", "call_2"}, {"content", "a"}};
        assert(validateRequestMessages(mismatched).contains(QStringLiteral("不对应")));

        QJsonArray duplicate;
        QJsonArray dupCalls;
        dupCalls.append(call("same", "a", QStringLiteral("{}")));
        dupCalls.append(call("same", "b", QStringLiteral("{}")));
        duplicate.append(QJsonObject{{"role", "assistant"}, {"content", "x"}, {"tool_calls", dupCalls}});
        assert(validateRequestMessages(duplicate).contains(QStringLiteral("重复")));
    }

    // --- validateResponsesInput ---
    {
        QJsonArray ok;
        ok.append(QJsonObject{{"type", "message"}, {"role", "user"}, {"content", "hi"}});
        ok.append(QJsonObject{{"type", "function_call"}, {"call_id", "c1"}, {"name", "f"}, {"arguments", "{}"}});
        ok.append(QJsonObject{{"type", "function_call_output"}, {"call_id", "c1"}, {"output", "ok"}});
        assert(validateResponsesInput(ok).isEmpty());

        QJsonArray missingOutput = ok;
        missingOutput.removeLast();
        assert(validateResponsesInput(missingOutput).contains(QStringLiteral("缺少结果")));

        QJsonArray badOrder;
        badOrder.append(QJsonObject{{"type", "function_call"}, {"call_id", "c1"}, {"name", "f"}, {"arguments", "{}"}});
        badOrder.append(QJsonObject{{"type", "message"}, {"role", "user"}, {"content", "hi"}});
        assert(validateResponsesInput(badOrder).contains(QStringLiteral("打断")));

        QJsonArray badArgs;
        badArgs.append(QJsonObject{{"type", "function_call"}, {"call_id", "c1"}, {"name", "f"}, {"arguments", "[]"}});
        assert(validateResponsesInput(badArgs).contains(QStringLiteral("合法 JSON 对象")));
    }

    std::cout << "PASS: tool argument/call/content normalization, sequence repair, request sanitize and validation verified\n";
    return 0;
}
"""

flags = subprocess.check_output(["pkg-config", "--cflags", "--libs", "Qt5Core"], text=True).split()
with tempfile.TemporaryDirectory(prefix="penmods-sanitizer-test-") as directory:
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
            str(root / "src/chatbot/MessageSanitizer.cpp"),
            str(test_source),
            "-o",
            str(executable),
            *flags,
        ],
        check=True,
    )
    subprocess.run([str(executable)], check=True)
