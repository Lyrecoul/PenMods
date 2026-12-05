// SPDX-License-Identifier: GPL-3.0-only

#include "chatbot/ContextBudget.h"

#include <QJsonObject>
#include <QString>

#include <cassert>
#include <iostream>

using mod::chatbot::applyContextSummary;
using mod::chatbot::ContextCompaction;
using mod::chatbot::prepareContext;

namespace {

QJsonObject message(const QString& role, const QString& content) {
    return {
        {"role",    role   },
        {"content", content}
    };
}

QString text(int length) { return QString(length, QChar(0x4e00)); }

void keepLongHistoryWithinBudget() {
    QJsonArray history{message("system", "Answer in Chinese.")};
    for (int i = 0; i < 65; ++i) {
        history.append(message("user", "请求"));
        history.append(message("assistant", "回答"));
    }
    QJsonObject request{
        {"messages", history}
    };
    assert(prepareContext(request, false, 0, {}).status == ContextCompaction::Ready);
    assert(prepareContext(request, false, 5000, {}).status == ContextCompaction::Ready);
    assert(request.value("messages").toArray() == history);
}

void compactBeforeOverflowAndReuseSummary() {
    const auto       system   = message("system", "Stay on topic.");
    const auto       older    = message("user", "Find an article.");
    const auto       answer   = message("assistant", "Source https://example.com/article\n" + text(1700));
    const auto       recent   = message("user", "What did it conclude?");
    const auto       reminder = message("latest_reminder", "2026-12-05,星期六,,App,中文");
    const QJsonArray history{system, older, answer, reminder, recent};
    QJsonObject      request{
        {"messages", history}
    };

    auto plan = prepareContext(request, false, 2000, {});
    assert(plan.status == ContextCompaction::Compact && plan.fallbackFits);
    assert(plan.chunks.join(QString()).contains("https://example.com/article"));
    assert(plan.retainedInput == (QJsonArray{system, reminder, recent}));
    assert(request.value("messages").toArray() == history);

    plan.summary.text = text(2100);
    assert(!applyContextSummary(request, false, 2000, plan));
    assert(request.value("messages").toArray() == history);
    plan.summary.text = "Article at https://example.com/article discussed caching.";
    assert(applyContextSummary(request, false, 2000, plan));
    const auto compacted = request.value("messages").toArray();
    assert(compacted.size() == 4 && compacted[0] == system && compacted[2] == reminder && compacted[3] == recent);

    // latest_reminder is now attached to the new user turn.
    const auto  next = message("user", "What was its URL?");
    QJsonObject continuation{
        {"messages", QJsonArray{system, older, answer, recent, reminder, next}}
    };
    assert(prepareContext(continuation, false, 2000, plan.summary).status == ContextCompaction::Ready);
    assert(continuation.value("messages").toArray() == (QJsonArray{system, compacted[1], recent, reminder, next}));

    QJsonObject newOverflow{
        {"messages", QJsonArray{system, older, answer, recent, message("assistant", "New facts. " + text(1680)), next}}
    };
    auto nextPlan = prepareContext(newOverflow, false, 2000, plan.summary);
    assert(nextPlan.status == ContextCompaction::Compact && nextPlan.summary.text == plan.summary.text);
    assert(!nextPlan.chunks.join(QString()).contains("https://example.com/article"));
    assert(nextPlan.chunks.join(QString()).contains("New facts."));
    assert(nextPlan.summary.coveredItems > plan.summary.coveredItems);

    QJsonArray edited = history;
    edited.replace(1, message("user", "Changed question."));
    QJsonObject changed{
        {"messages", edited}
    };
    auto invalidated = prepareContext(changed, false, 2000, plan.summary);
    assert(invalidated.status == ContextCompaction::Compact && invalidated.summary.text.isEmpty());
    assert(invalidated.summary.digest != plan.summary.digest);
    assert(changed.value("messages").toArray() == edited);

    QJsonObject disabled{
        {"messages", history}
    };
    assert(prepareContext(disabled, false, 0, plan.summary).status == ContextCompaction::Ready);
    assert(disabled.value("messages").toArray() == history);
}

void keepActiveToolTurnWhileSummarizingResponses() {
    const auto system = message("system", "Summarize.");
    const auto media  = QJsonObject{
        {"type",      "input_file"      },
        {"file_data", "opaque-pdf-bytes"}
    };
    const auto older = QJsonObject{
        {"role",    "user"           },
        {"content", QJsonArray{media}}
    };
    const auto earlierResult = QJsonObject{
        {"type",   "function_call_output"       },
        {"output", "Earlier facts " + text(4200)}
    };
    const auto user = message("user", "Read the new page.");
    const auto call = QJsonObject{
        {"type",    "function_call"},
        {"call_id", "call_2"       }
    };
    const auto output = QJsonObject{
        {"type",    "function_call_output"},
        {"call_id", "call_2"              },
        {"output",  "Page text."          }
    };
    const QJsonArray input{system, older, earlierResult, user, call, output};
    QJsonObject      request{
        {"input",             input},
        {"max_output_tokens", 400  }
    };
    auto plan = prepareContext(request, true, 1600, {});
    assert(plan.status == ContextCompaction::Compact && !plan.fallbackFits);
    assert(plan.chunks.size() > 1);
    assert(plan.chunks.join(QString()).contains("Earlier facts " + text(4200)));
    assert(!plan.chunks.join(QString()).contains("opaque-pdf-bytes"));
    assert(plan.retainedInput == (QJsonArray{system, user, call, output}));
    assert(!applyContextSummary(request, true, 1600, plan));
    assert(request.value("input").toArray() == input);
    plan.summary.text = "Earlier findings recorded.";
    assert(applyContextSummary(request, true, 1600, plan));
    const auto compacted = request.value("input").toArray();
    assert(compacted.size() == 5 && compacted[1].toObject().value("type") == "message");
    assert(compacted[2] == user && compacted[3] == call && compacted[4] == output);
    assert(request.value("max_output_tokens").toInt() == 400);

    QJsonObject tooLarge{
        {"input", QJsonArray{system, user, call, message("tool", text(2200))}}
    };
    const auto before = tooLarge;
    assert(prepareContext(tooLarge, true, 1600, {}).status == ContextCompaction::TooLarge);
    assert(tooLarge == before);
}

} // namespace

int main() {
    keepLongHistoryWithinBudget();
    compactBeforeOverflowAndReuseSummary();
    keepActiveToolTurnWhileSummarizingResponses();
    std::cout << "Chat context compaction tests passed\n";
}
