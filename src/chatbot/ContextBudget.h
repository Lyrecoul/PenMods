// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include <QByteArray>
#include <QJsonArray>
#include <QStringList>

class QJsonObject;

namespace mod::chatbot {

struct ContextSummary {
    int        coveredItems = 0;
    QByteArray digest;
    QString    text;
};

struct ContextCompaction {
    enum Status { Ready, Compact, TooLarge };

    Status         status       = Ready;
    bool           fallbackFits = false;
    int            insertAt     = 0;
    int            outputTokens = 0;
    QStringList    chunks;
    QJsonArray     retainedInput;
    ContextSummary summary;
};

ContextCompaction prepareContext(QJsonObject& request, bool responses, int maxTokens, const ContextSummary& saved);
QString           contextSummaryPrompt();
bool applyContextSummary(QJsonObject& request, bool responses, int maxTokens, const ContextCompaction& plan);

} // namespace mod::chatbot
