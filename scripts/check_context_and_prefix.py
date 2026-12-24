#!/usr/bin/env python3
"""Compile ContextBudget.cpp and PromptPrefix.cpp with host Qt and verify JSON transforms.

Requires g++ and pkg-config + Qt5Core.
"""
import subprocess
import tempfile
from pathlib import Path

root = Path(__file__).resolve().parents[1]

source = r"""#include <QtCore>
#include <cassert>
#include <iostream>
#include "chatbot/ContextBudget.h"
#include "chatbot/PromptPrefix.h"

using namespace mod::chatbot;

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);

    // 1. Token estimation & fit check
    {
        const qint64 t = estimateContextTokens(QStringLiteral("hello world"));
        assert(t > 0);

        QJsonObject req{
            {"messages", QJsonArray{
                QJsonObject{{"role", "system"}, {"content", "You are helpful."}},
                QJsonObject{{"role", "user"}, {"content", "hi"}}
            }}
        };
        assert(contextRequestFits(req, false, 4096));
        assert(!contextRequestFits(req, false, 4));
    }

    // 2. prepareContext: Ready when under budget, Compact when over budget
    {
        QJsonObject small{
            {"messages", QJsonArray{
                QJsonObject{{"role", "system"}, {"content", "sys"}},
                QJsonObject{{"role", "user"}, {"content", "hi"}}
            }}
        };
        const ContextCompaction c = prepareContext(small, false, 4096, {});
        assert(c.status == ContextCompaction::Ready);
    }
    {
        QJsonArray msgs;
        msgs.append(QJsonObject{{"role", "system"}, {"content", "sys"}});
        for (int i = 0; i < 12; ++i) {
            msgs.append(QJsonObject{
                {"role", (i % 2 == 0) ? "user" : "assistant"},
                {"content", QString(1200, QLatin1Char('a' + (i % 26)))}
            });
        }
        QJsonObject big{{"messages", msgs}};
        const ContextCompaction c = prepareContext(big, false, 2000, {});
        assert(c.status == ContextCompaction::Compact);
        assert(!c.chunks.isEmpty());
        assert(c.insertAt >= 1);

        ContextCompaction withSummary = c;
        withSummary.summary.text = "summary of earlier turns";
        assert(applyContextSummary(big, false, 2000, withSummary));
        assert(big["messages"].toArray().size() < msgs.size());
    }

    // 3. Responses API fit check
    {
        QJsonObject resp{
            {"input", QJsonArray{
                QJsonObject{{"type", "message"}, {"role", "user"}, {"content", "ping"}}
            }}
        };
        assert(contextRequestFits(resp, true, 4096));
    }

    // 4. PromptPrefixTracker: first request, append-only, identical, middle edit, system change, reset
    {
        PromptPrefixTracker tracker;
        const QJsonArray tools{QJsonObject{{"type", "function"}, {"name", "search"}}};
        const QJsonArray m1{
            QJsonObject{{"role", "system"}, {"content", "sys"}},
            QJsonObject{{"role", "user"}, {"content", "q1"}}
        };
        const PrefixDiff d1 = tracker.observe("s1", "chat", m1, tools);
        assert(!d1.hasPrevious);

        QJsonArray m2 = m1;
        m2.append(QJsonObject{{"role", "assistant"}, {"content", "a1"}});
        m2.append(QJsonObject{{"role", "user"}, {"content", "q2"}});
        const PrefixDiff d2 = tracker.observe("s1", "chat", m2, tools);
        assert(d2.hasPrevious);
        assert(!d2.systemChanged && !d2.toolsChanged);
        assert(d2.appendOnly);
        assert(d2.reusableCount == 2);
        assert(d2.firstBreak == -1);

        const PrefixDiff d3 = tracker.observe("s1", "chat", m2, tools);
        assert(d3.identical);

        // Changing system prompt breaks prefix at index 0
        QJsonArray m4 = m2;
        m4[0] = QJsonObject{{"role", "system"}, {"content", "sys2"}};
        const PrefixDiff d4 = tracker.observe("s1", "chat", m4, tools);
        assert(d4.systemChanged);
        assert(!d4.appendOnly);

        // Changing session resets baseline
        const PrefixDiff d5 = tracker.observe("s2", "chat", m1, tools);
        assert(!d5.hasPrevious);

        tracker.reset();
        const PrefixDiff d6 = tracker.observe("s2", "chat", m1, tools);
        assert(!d6.hasPrevious);

        // 5. formatPrefixDiffLog covers all 7 branches
        {
            const auto lFirst = formatPrefixDiffLog(d1, false);
            assert(lFirst.level == PrefixLogLevel::Debug && lFirst.message.find("首次请求") != std::string::npos);

            const auto lRewrite = formatPrefixDiffLog(d2, true);
            assert(lRewrite.level == PrefixLogLevel::Info && lRewrite.message.find("预期") != std::string::npos);

            const auto lAppend = formatPrefixDiffLog(d2, false);
            assert(lAppend.level == PrefixLogLevel::Info && lAppend.message.find("尾部追加") != std::string::npos);

            const auto lIdentical = formatPrefixDiffLog(d3, false);
            assert(lIdentical.level == PrefixLogLevel::Info && lIdentical.message.find("完全一致") != std::string::npos);

            const auto lSys = formatPrefixDiffLog(d4, false);
            assert(lSys.level == PrefixLogLevel::Warn && lSys.message.find("system prompt") != std::string::npos);

            PrefixDiff toolsDiff;
            toolsDiff.hasPrevious       = true;
            toolsDiff.toolsChanged      = true;
            toolsDiff.previousToolsHash = "aaaaaaaa";
            toolsDiff.toolsHash         = "bbbbbbbb";
            const auto lTools = formatPrefixDiffLog(toolsDiff, false);
            assert(lTools.level == PrefixLogLevel::Warn && lTools.message.find("工具定义变化") != std::string::npos);

            PrefixDiff forkDiff;
            forkDiff.hasPrevious = true;
            forkDiff.firstBreak  = 3;
            forkDiff.totalTokens = 100;
            const auto lFork = formatPrefixDiffLog(forkDiff, false);
            assert(lFork.level == PrefixLogLevel::Warn && lFork.message.find("第 3 条") != std::string::npos);
        }
    }

    std::cout << "PASS: ContextBudget and PromptPrefixTracker JSON checks verified\n";
    return 0;
}
"""

flags = subprocess.check_output(["pkg-config", "--cflags", "--libs", "Qt5Core"], text=True).split()
with tempfile.TemporaryDirectory(prefix="penmods-context-prefix-test-") as directory:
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
            str(root / "src/chatbot/ContextBudget.cpp"),
            str(root / "src/chatbot/PromptPrefix.cpp"),
            str(test_source),
            "-o",
            str(executable),
            *flags,
        ],
        check=True,
    )
    subprocess.run([str(executable)], check=True)
