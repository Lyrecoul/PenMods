#pragma once

#include "shell/ShellCommandPolicy.h"

#include <QJsonArray>
#include <QJsonObject>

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

QJsonArray buildToolDefinitions(const ToolRegistryOptions& options);
void       injectToolDefinitions(QJsonObject& requestBody, const ToolRegistryOptions& options);

} // namespace mod::chatbot
