#!/usr/bin/env python3
"""Compile the production streaming-text parser with host Qt and exercise its rules.

Requires g++ and pkg-config + Qt5Core. Compiles src/chatbot/StreamText.cpp directly.
"""
import subprocess
import tempfile
from pathlib import Path

root = Path(__file__).resolve().parents[1]

source = r"""#include <QtCore>
#include <cassert>
#include <iostream>
#include "chatbot/StreamText.h"

using namespace mod::chatbot;

static QString thinkOpen() { return "<think>"; }
static QString thinkClose() { return "</think>"; }

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);

    // --- normalizeThinkTags (aliases -> canonical think tags) ---
    assert(normalizeThinkTags("<|think|>r<|/think|>") == thinkOpen() + "r" + thinkClose());
    assert(normalizeThinkTags("<think >x") == thinkOpen() + "x");
    assert(normalizeThinkTags("plain") == "plain");

    // --- splitEmbeddedContent ---
    {
        const EmbeddedContent c = splitEmbeddedContent("pre" + thinkOpen() + "reason" + thinkClose() + "post");
        assert(c.reasoning == "reason");
        assert(c.answer == "prepost");
    }
    {
        const EmbeddedContent c = splitEmbeddedContent("<|think|>r<|/think|>a");
        assert(c.reasoning == "r");
        assert(c.answer == "a");
    }
    {
        // 没有结束标签：其后整段都算思维链
        const EmbeddedContent c = splitEmbeddedContent("pre" + thinkOpen() + "rest");
        assert(c.reasoning == "rest");
        assert(c.answer == "pre");
    }
    {
        // 只有结束标签：之前整段算思维链
        const EmbeddedContent c = splitEmbeddedContent("r" + thinkClose() + "a");
        assert(c.reasoning == "r");
        assert(c.answer == "a");
    }
    {
        const EmbeddedContent c = splitEmbeddedContent("plain answer");
        assert(c.reasoning.isEmpty());
        assert(c.answer == "plain answer");
    }

    // --- extractReasoningField ---
    assert(extractReasoningField(QJsonObject{{"reasoning_content", "abc"}}) == "abc");
    assert(extractReasoningField(QJsonObject{{"reasoning", QJsonObject{{"content", "nested"}}}}) == "nested");
    {
        QJsonArray details;
        details.append(QJsonObject{{"type", "reasoning.text"}, {"text", "a"}});
        details.append(QJsonObject{{"type", ""}, {"text", "b"}});
        details.append(QJsonObject{{"type", "other"}, {"text", "c"}});
        assert(extractReasoningField(QJsonObject{{"reasoning_details", details}}) == "ab");
    }
    assert(extractReasoningField(QJsonObject{}).isEmpty());

    // --- streaming tag helpers ---
    {
        const TagMatch open = findEarliestThinkTag("xx" + thinkOpen() + "y", false);
        assert(open.pos == 2 && open.length == thinkOpen().size());
        const TagMatch close = findEarliestThinkTag("xx" + thinkClose() + "y", true);
        assert(close.pos == 2 && close.length == thinkClose().size());
    }
    assert(retainForPossibleTag("abc<") == 4);
    assert(retainForPossibleTag("abc") == 0);
    assert(couldExtendThinkTag(thinkOpen().left(5)));
    assert(couldExtendThinkTag(thinkOpen()));
    assert(!couldExtendThinkTag(thinkOpen() + "x"));
    assert(isTruncatedThinkTag(thinkOpen().left(5)));
    assert(!isTruncatedThinkTag(thinkOpen()));

    std::cout << "PASS: think-tag normalization, embedded reasoning split and streaming helpers verified\n";
    return 0;
}
"""

flags = subprocess.check_output(["pkg-config", "--cflags", "--libs", "Qt5Core"], text=True).split()
with tempfile.TemporaryDirectory(prefix="penmods-stream-text-test-") as directory:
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
            str(test_source),
            "-o",
            str(executable),
            *flags,
        ],
        check=True,
    )
    subprocess.run([str(executable)], check=True)
