#include "chatbot/ToolRegistry.h"

#include <QJsonDocument>

namespace mod::chatbot {

QJsonArray buildToolDefinitions(const ToolRegistryOptions& options) {
    // 工具总开关只管“本地可执行工具”（shell_exec）：关闭后不再向模型声明 shell，
    // 但联网搜索（Tavily / DeepSeek 原生联网 / OpenAI web_search）和其它服务端工具
    // 仍由各自的开关决定，不能被这个开关连带关掉。历史里已有的 tool_calls/tool 结果
    // 保持原样，请求结构依然自洽。
    QJsonArray tools;

    if (options.deepseekAdapter && options.capNativeWebTools && options.nativeSearchEnabled) {
        QJsonObject tool{
            {QStringLiteral("type"), QStringLiteral("deepseek_web_search")}
        };
        // Anthropic Messages 兼容端点的服务端工具必须显式带 name（官方指南）
        if (options.anthropicEndpoint) tool[QStringLiteral("name")] = QStringLiteral("deepseek_web_search");
        tools.append(tool);
    }

    if (options.deepseekAdapter && options.capReadUrl) {
        QJsonObject tool{
            {QStringLiteral("type"), QStringLiteral("deepseek_read_url")}
        };
        if (options.anthropicEndpoint) tool[QStringLiteral("name")] = QStringLiteral("deepseek_read_url");
        tools.append(tool);
    }

    // 服务端工具互斥：DeepSeek 原生工具存在时不能再声明 web_search / image_generation（官方会 400）
    if (!options.deepseekAdapter && options.usesResponsesApi && options.capImageGeneration) {
        tools.append(
            QJsonObject{
                {QStringLiteral("type"), QStringLiteral("image_generation")}
            }
        );
    }

    if (!options.deepseekAdapter && options.nativeSearchActive && options.nativeSearchEnabled) {
        tools.append(
            QJsonObject{
                {QStringLiteral("type"), QStringLiteral("web_search")}
            }
        );
    }

    if (options.searchToolAvailable) {
        QJsonObject funcParam;
        funcParam[QStringLiteral("type")] = QStringLiteral("object");

        QJsonObject queryProp;
        queryProp[QStringLiteral("type")] = QStringLiteral("string");
        queryProp[QStringLiteral("description")] = QStringLiteral(
            "The search query in the user's language. Supports site:, -site:, lang:, after:, before: and quoted "
            "phrases."
        );

        QJsonObject properties;
        properties[QStringLiteral("query")] = queryProp;

        funcParam[QStringLiteral("properties")] = properties;
        funcParam[QStringLiteral("required")]   = QJsonArray({QStringLiteral("query")});

        QJsonObject func;
        func[QStringLiteral("name")]        = QStringLiteral("web_search");
        func[QStringLiteral("description")] = QStringLiteral(
            "Search the web for up-to-date information. Use when the user asks about current events, "
            "recent facts, anything after your training data, or when a fact needs verification. "
            "Returns titles, URLs, dates and summaries."
        );
        func[QStringLiteral("parameters")] = funcParam;

        if (options.usesResponsesApi) {
            func[QStringLiteral("type")] = QStringLiteral("function");
            tools.append(func);
        } else {
            QJsonObject tool;
            tool[QStringLiteral("type")]     = QStringLiteral("function");
            tool[QStringLiteral("function")] = func;
            tools.append(tool);
        }
    }

    if (options.toolsEnabled && options.capToolCall && options.shellMode != mod::shell::ToolMode::Off) {
        QJsonObject funcParam;
        funcParam[QStringLiteral("type")] = QStringLiteral("object");

        QJsonObject commandProp;
        commandProp[QStringLiteral("type")]        = QStringLiteral("string");
        commandProp[QStringLiteral("description")] = QStringLiteral("The shell command to execute (runs via /bin/sh -c)");

        QJsonObject properties;
        properties[QStringLiteral("command")] = commandProp;

        funcParam[QStringLiteral("properties")] = properties;
        funcParam[QStringLiteral("required")]   = QJsonArray({QStringLiteral("command")});

        QJsonObject func;
        func[QStringLiteral("name")] = QStringLiteral("shell_exec");
        if (options.shellMode == mod::shell::ToolMode::Automatic) {
            func[QStringLiteral("description")] = QStringLiteral(
                "Execute a shell command on the user's Linux device. Automatic mode only executes a strict "
                "read-only web-fetch policy: curl (http/https public URLs only) piped into head/tail/grep/cut/tr/"
                "sort/uniq/wc/cat reading stdin. Commands outside the policy are rejected. Use it to fetch web "
                "pages after web_search; do not try file/*nix admin operations."
            );
        } else if (options.shellMode == mod::shell::ToolMode::Restricted) {
            func[QStringLiteral("description")] = QStringLiteral(
                "Execute /bin/sh commands without per-command approval as unprivileged UID 65533. "
                "Working directory persists until app restart. No privilege escalation. "
                "Network and world-readable/writable files remain accessible. This is not a sandbox. "
                "Blocklist, timeout and output limits apply."
            );
        } else if (options.shellMode == mod::shell::ToolMode::Full) {
            func[QStringLiteral("description")] = QStringLiteral(
                "Execute /bin/sh commands without per-command approval with full application "
                "privileges (root on this device). Use only for the user requested task. "
                "Blocklist, timeout and output limits still apply."
            );
        } else {
            func[QStringLiteral("description")] = QStringLiteral(
                "Execute a shell command on the user's Linux device. Requires user approval. "
                "Use for file operations, system queries, diagnostics, package management, etc."
            );
        }
        func[QStringLiteral("parameters")] = funcParam;

        if (options.usesResponsesApi) {
            func[QStringLiteral("type")] = QStringLiteral("function");
            tools.append(func);
        } else {
            QJsonObject tool;
            tool[QStringLiteral("type")]     = QStringLiteral("function");
            tool[QStringLiteral("function")] = func;
            tools.append(tool);
        }
    }

    return tools;
}

void injectToolDefinitions(QJsonObject& requestBody, const ToolRegistryOptions& options) {
    const QJsonArray tools = buildToolDefinitions(options);
    if (!tools.isEmpty()) {
        requestBody[QStringLiteral("tools")]       = tools;
        requestBody[QStringLiteral("tool_choice")] = QStringLiteral("auto");
    }
}

ToolCallDispatchDecision evaluateToolCallDispatch(
    const ToolCallDispatchContext& ctx,
    const QJsonObject&             call,
    bool                           idWasInvalid
) {
    ToolCallDispatchDecision decision;
    const auto               fn = call[QLatin1String("function")].toObject();
    decision.id                 = call[QLatin1String("id")].toString();
    decision.name               = fn[QLatin1String("name")].toString();
    decision.rawArguments       = fn[QLatin1String("arguments")].toString();

    const bool search = decision.name == QLatin1String("web_search") || decision.name == QLatin1String("tavily_search")
                     || decision.name == QLatin1String("deepseek_search");
    const bool shell = decision.name == QLatin1String("shell_exec");
    decision.isShell = shell;

    const auto args     = QJsonDocument::fromJson(decision.rawArguments.toUtf8());
    const auto argument = args.object().value(search ? QLatin1String("query") : QLatin1String("command"));

    if (idWasInvalid || !args.isObject() || !argument.isString() || argument.toString().trimmed().isEmpty()) {
        decision.failure = QStringLiteral("工具调用参数无效或不完整，本次没有执行。");
        return decision;
    }
    if (shell && !ctx.toolsEnabled) {
        decision.failure = QStringLiteral("工具调用（Shell）已被用户关闭，本次没有执行。");
        return decision;
    }
    if (!(search && ctx.searchToolAvailable) && !(shell && ctx.capToolCall && ctx.shellToolEnabled)) {
        decision.failure = QStringLiteral("工具 ") + decision.name + QStringLiteral(" 当前不可用或未启用，本次没有执行。");
        return decision;
    }

    decision.argument = argument.toString();
    if (search) {
        decision.action = ToolCallDispatchAction::WebSearch;
        return decision;
    }

    decision.shellDecision = mod::shell::evaluateCommand(decision.argument.toStdString(), ctx.shellPolicy);
    if (!decision.shellDecision.allowed && !decision.shellDecision.needsConfirm) {
        decision.failure = QString::fromStdString(decision.shellDecision.reason);
        return decision;
    }
    decision.action = decision.shellDecision.needsConfirm ? ToolCallDispatchAction::ShellConfirm
                                                          : ToolCallDispatchAction::ShellAutoEnqueue;
    return decision;
}

} // namespace mod::chatbot
