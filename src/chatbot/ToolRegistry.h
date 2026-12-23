#pragma once

#include "shell/ShellCommandPolicy.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QString>

namespace mod::chatbot {

struct ToolRegistryOptions {
    bool                 usesResponsesApi    = false;
    bool                 deepseekAdapter     = false;
    bool                 anthropicEndpoint   = false;
    bool                 capNativeWebTools   = false;
    bool                 nativeSearchEnabled = false;
    bool                 nativeSearchActive  = false;
    bool                 capReadUrl          = false;
    bool                 capImageGeneration  = false;
    bool                 searchToolAvailable = false;
    bool                 toolsEnabled        = false;
    bool                 capToolCall         = false;
    mod::shell::ToolMode shellMode           = mod::shell::ToolMode::Off;
};

struct ToolCallDispatchContext {
    bool                     toolsEnabled        = true;
    bool                     capToolCall         = false;
    bool                     searchToolAvailable = false;
    bool                     shellToolEnabled    = false;
    mod::shell::PolicyConfig shellPolicy;
};

enum class ToolCallDispatchAction {
    Reject,
    WebSearch,
    ShellConfirm,
    ShellAutoEnqueue,
};

struct ToolCallDispatchDecision {
    ToolCallDispatchAction action = ToolCallDispatchAction::Reject;
    QString                id;
    QString                name;
    QString                rawArguments;
    QString                argument;
    QString                failure;
    bool                   isShell = false;
    mod::shell::Decision   shellDecision;
};

QJsonArray               buildToolDefinitions(const ToolRegistryOptions& options);
void                     injectToolDefinitions(QJsonObject& requestBody, const ToolRegistryOptions& options);
ToolCallDispatchDecision evaluateToolCallDispatch(
    const ToolCallDispatchContext& ctx,
    const QJsonObject&             call,
    bool                           idWasInvalid
);

} // namespace mod::chatbot
