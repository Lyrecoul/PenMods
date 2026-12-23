// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "chatbot/RequestBuilder.h"

#include "chatbot/MessageSanitizer.h"
#include "chatbot/StreamParser.h"
#include "chatbot/StreamText.h"

#include <QJsonDocument>
#include <QRegularExpression>
#include <QSet>

#include <algorithm>

namespace mod::chatbot {

namespace {

struct TextSpan {
    int start = 0;
    int end   = 0;
};

QVector<TextSpan> protectedMarkupSpans(const QString& text) {
    QVector<TextSpan> spans;
    const int         size      = text.size();
    int               i         = 0;
    bool              lineStart = true;

    while (i < size) {
        const QChar c = text.at(i);

        if (lineStart && (c == '`' || c == '~')) {
            int j = i;
            while (j < size && text.at(j) == c) ++j;
            if (j - i >= 3) {
                const QChar fence  = c;
                const int   length = j - i;
                int         cursor = j;
                int         close  = size;
                while (cursor < size) {
                    int lineEnd = text.indexOf('\n', cursor);
                    if (lineEnd < 0) lineEnd = size;
                    int k = cursor;
                    while (k < lineEnd && (text.at(k) == ' ' || text.at(k) == '\t')) ++k;
                    int e = k;
                    while (e < lineEnd && text.at(e) == fence) ++e;
                    if (e - k >= length) {
                        close = lineEnd;
                        break;
                    }
                    cursor = lineEnd + 1;
                }
                spans.append(TextSpan{i, close});
                i         = close;
                lineStart = false;
                continue;
            }
        }

        if (c == '`') {
            const int pos = text.indexOf('`', i + 1);
            const int end = pos < 0 ? size : pos + 1;
            spans.append(TextSpan{i, end});
            i         = end;
            lineStart = false;
            continue;
        }

        if (c == '$') {
            if (i + 1 < size && text.at(i + 1) == '$') {
                const int pos = text.indexOf(QStringLiteral("$$"), i + 2);
                const int end = pos < 0 ? size : pos + 2;
                spans.append(TextSpan{i, end});
                i         = end;
                lineStart = false;
                continue;
            }
            const int pos = text.indexOf('$', i + 1);
            if (pos > i + 1 && text.mid(i + 1, pos - i - 1).contains('\\')) {
                spans.append(TextSpan{i, pos + 1});
                i         = pos + 1;
                lineStart = false;
                continue;
            }
        }

        if (c == '\\' && i + 1 < size) {
            const QChar next = text.at(i + 1);
            if (next == '[' || next == '(') {
                const QString terminator = next == '[' ? QStringLiteral("\\]") : QStringLiteral("\\)");
                const int     pos        = text.indexOf(terminator, i + 2);
                const int     end        = pos < 0 ? size : pos + 2;
                spans.append(TextSpan{i, end});
                i         = end;
                lineStart = false;
                continue;
            }
        }

        if (c == '\n') lineStart = true;
        else if (lineStart && c != ' ' && c != '\t') lineStart = false;
        ++i;
    }
    return spans;
}

bool usesCompletionTokenLimit(const QString& modelName) {
    return modelName.startsWith(QLatin1String("o1")) || modelName.startsWith(QLatin1String("o3"))
        || modelName.startsWith(QLatin1String("o4")) || modelName.startsWith(QLatin1String("gpt-5"));
}

QJsonObject baseSummaryBody(const QJsonObject& mainBody) {
    QJsonObject body{
        {"model",  mainBody.value(QLatin1String("model")).toString()},
        {"stream", false                                            },
    };
    for (const auto* field : {"provider", "service_tier"}) {
        if (mainBody.contains(QLatin1String(field))) body[QLatin1String(field)] = mainBody.value(QLatin1String(field));
    }
    return body;
}

} // namespace

bool isOfficialHttps(const QUrl& endpoint, const QString& host) {
    return endpoint.isValid() && endpoint.scheme() == QLatin1String("https") && endpoint.host() == host
        && endpoint.port(443) == 443;
}

bool isDeepSeekAdapterActive(bool deepseekAdapterFlag, const QString& apiEndpoint) {
    return deepseekAdapterFlag && isOfficialHttps(QUrl(apiEndpoint), QStringLiteral("api.deepseek.com"));
}

PdfTransport selectPdfTransport(const PdfTransportOptions& opts) {
    const QUrl endpoint(opts.apiEndpoint);
    if (endpoint.host() == QLatin1String("api.deepseek.com")) {
        const QString route =
            opts.usesResponsesApi ? QStringLiteral("/responses") : QStringLiteral("/chat/completions");
        const QString path          = endpoint.path();
        const bool    supportedPath = path == route || path == QLatin1String("/v1") + route;
        const bool    fileParsingActive =
            isDeepSeekAdapterActive(opts.deepseekAdapter, opts.apiEndpoint) && opts.capFileParsing;
        return (fileParsingActive && supportedPath && opts.model == QLatin1String("deepseek-flash"))
                   ? PdfTransport::DeepSeek
                   : PdfTransport::Unsupported;
    }
    if (!endpoint.isValid() || endpoint.scheme() != QLatin1String("https") || endpoint.host().isEmpty())
        return PdfTransport::Unsupported;
    if (opts.capPdf || (opts.capVision && isOfficialHttps(endpoint, QStringLiteral("api.openai.com"))))
        return PdfTransport::Inline;
    return PdfTransport::Unsupported;
}

QString stripInlineCitationMarkers(const QString& text) {
    if (text.isEmpty()) return text;

    static const QRegularExpression marker(QStringLiteral(
        R"((^|[\s,.;:!?，。、；：！？)】"'])[ \t]*(?:\[\s*(?:citation\s*[:：]\s*)?\d{1,3}\s*\]|【\s*\d{1,3}\s*】)(?![ \t]*[:：]))"
    ));
    if (!marker.isValid()) return text;

    const QVector<TextSpan> spans       = protectedMarkupSpans(text);
    const auto              isProtected = [&spans](int position) {
        for (const auto& span : spans)
            if (position >= span.start && position < span.end) return true;
        return false;
    };

    QString out;
    out.reserve(text.size());
    int                             copied = 0;
    QRegularExpressionMatchIterator it     = marker.globalMatch(text);
    while (it.hasNext()) {
        const QRegularExpressionMatch match       = it.next();
        const int                     matchStart  = match.capturedStart(0);
        const int                     markerStart = match.capturedEnd(1);
        if (matchStart < copied) continue;
        if (isProtected(markerStart) || isProtected(match.capturedEnd(0) - 1)) continue;
        out += text.mid(copied, matchStart - copied);
        const QString lead = match.captured(1);
        const bool    dropLeadWhitespace =
            !lead.isEmpty() && lead.trimmed().isEmpty() && !lead.contains('\n') && !lead.contains('\r');
        if (!dropLeadWhitespace) out += lead;
        copied = match.capturedEnd(0);
    }
    if (copied == 0) return text;
    out += text.mid(copied);
    return out;
}

QString buildLatestReminderContent(const QDate& date) {
    static const char* const zhWeekdays[] = {"星期一", "星期二", "星期三", "星期四", "星期五", "星期六", "星期日"};

    const QDate effective = date.isValid() ? date : QDate::currentDate();
    int         index     = effective.dayOfWeek() - 1;
    if (index < 0 || index > 6) index = 0;

    return effective.toString(QStringLiteral("yyyy-MM-dd")) + QLatin1Char(',')
         + QString::fromUtf8(zhWeekdays[index]) + QStringLiteral(",,App,中文");
}

bool isPlaceholderSessionTitle(const QString& title) {
    return title.isEmpty() || title.startsWith(QStringLiteral("新对话")) || title == QStringLiteral("未命名对话");
}

QJsonObject serializeMessageToJson(const MessageData& msg, const MessageSerializeOptions& opts) {
    QJsonObject obj;
    obj[QLatin1String("role")] = msg.role;

    if (msg.role == QLatin1String("tool")) {
        obj[QLatin1String("tool_call_id")] = msg.toolCallId.trimmed();
        obj[QLatin1String("content")]      = normalizedToolContent(QJsonValue(msg.content), nullptr);
        return obj;
    }

    if (!msg.toolCallsJson.isEmpty()) {
        const QJsonDocument tcDoc = QJsonDocument::fromJson(msg.toolCallsJson.toUtf8());
        if (tcDoc.isArray()) {
            int              repaired = 0;
            const QJsonArray calls    = normalizedToolCalls(tcDoc.array(), &repaired);
            if (!calls.isEmpty()) obj[QLatin1String("tool_calls")] = calls;
        }
    }

    if (msg.isMultimodal() && msg.role == QLatin1String("user")) {
        QJsonArray contentArr;
        for (const auto& part : msg.parts) {
            if (part.type == QLatin1String("file") && part.mimeType != QLatin1String("application/pdf")) continue;
            if (part.type == QLatin1String("image_url") && !opts.capVision) continue;
            if (part.type == QLatin1String("input_audio") && !opts.capAudio) continue;
            QJsonObject p;
            p[QLatin1String("type")] = part.type;
            if (part.type == QLatin1String("text")) {
                p[QLatin1String("text")] = part.text;
            } else if (part.type == QLatin1String("file")) {
                p = QJsonObject{
                    {"type",     "penmods_pdf"},
                    {"path",     part.localPath},
                    {"filename", part.name     },
                };
            } else if (part.type == QLatin1String("image_url")) {
                const QString url = opts.resolveImageUrl ? opts.resolveImageUrl(part) : part.url;
                if (url.isEmpty()) continue;
                p[QLatin1String("image_url")] = QJsonObject{{"url", url}};
            } else if (part.type == QLatin1String("input_audio")) {
                p[QLatin1String("input_audio")] = QJsonObject{{"data", part.data}, {"format", part.format}};
            }
            contentArr.append(p);
        }
        obj[QLatin1String("content")] = contentArr.isEmpty() ? QJsonValue(msg.content) : QJsonValue(contentArr);
    } else {
        obj[QLatin1String("content")] = msg.content;
    }

    return obj;
}

QJsonArray buildApiMessages(
    const QVector<MessageData>&    history,
    const QString&                 systemPrompt,
    const MessageSerializeOptions& opts,
    const QString&                 userText,
    const QVector<MessagePart>&    userParts
) {
    QJsonArray messages;
    messages.append(QJsonObject{{"role", "system"}, {"content", systemPrompt}});

    for (const auto& msg : history) {
        if (msg.role == QLatin1String("assistant") && msg.content.isEmpty() && msg.toolCallsJson.isEmpty()
            && msg.parts.isEmpty())
            continue;
        messages.append(serializeMessageToJson(msg, opts));
    }

    MessageData userMsg;
    userMsg.role  = QStringLiteral("user");
    userMsg.parts = userParts;
    if (userParts.isEmpty()) {
        userMsg.content = userText;
    } else if (!userText.isEmpty()) {
        MessagePart textPart;
        textPart.type = QStringLiteral("text");
        textPart.text = userText;
        userMsg.parts.prepend(textPart);
    }
    messages.append(serializeMessageToJson(userMsg, opts));
    return messages;
}

QJsonArray buildApiMessagesFromHistory(
    const QVector<MessageData>&    history,
    const QString&                 systemPrompt,
    const MessageSerializeOptions& opts
) {
    QJsonArray apiMessages;
    apiMessages.append(QJsonObject{{"role", "system"}, {"content", systemPrompt}});
    for (const auto& msg : history) {
        if (msg.role == QLatin1String("assistant") && msg.content.isEmpty() && msg.toolCallsJson.isEmpty()
            && msg.parts.isEmpty())
            continue;
        apiMessages.append(serializeMessageToJson(msg, opts));
    }
    return apiMessages;
}

QJsonArray messagesToResponsesInput(const QJsonArray& messages) {
    QJsonArray input;
    for (const QJsonValue& value : messages) {
        const QJsonObject message = value.toObject();
        const QString     role    = message[QLatin1String("role")].toString();

        if (role == QLatin1String("tool")) {
            input.append(QJsonObject{
                {"type",    "function_call_output"                         },
                {"call_id", message[QLatin1String("tool_call_id")].toString()},
                {"output",  message[QLatin1String("content")].toString()   },
            });
            continue;
        }

        QJsonValue       content;
        const QJsonValue contentValue = message[QLatin1String("content")];
        if (contentValue.isString()) {
            content = contentValue;
        } else if (contentValue.isArray()) {
            QJsonArray responsesContent;
            bool       hasUnsupportedMedia = false;
            for (const QJsonValue& partValue : contentValue.toArray()) {
                const QJsonObject part     = partValue.toObject();
                const QString     partType = part[QLatin1String("type")].toString();
                if (partType == QLatin1String("text")) {
                    const QString text = part[QLatin1String("text")].toString();
                    if (!text.isEmpty())
                        responsesContent.append(QJsonObject{
                            {"type", "input_text"},
                            {"text", text        },
                        });
                } else if (partType == QLatin1String("image_url")) {
                    const QString imageUrl =
                        part[QLatin1String("image_url")].toObject()[QLatin1String("url")].toString();
                    if (!imageUrl.isEmpty())
                        responsesContent.append(QJsonObject{
                            {"type",      "input_image"},
                            {"image_url", imageUrl     },
                        });
                } else if (partType == QLatin1String("file")) {
                    QJsonObject file = part[QLatin1String("file")].toObject();
                    file[QLatin1String("type")] = QStringLiteral("input_file");
                    responsesContent.append(file);
                } else {
                    hasUnsupportedMedia = true;
                }
            }
            if (responsesContent.isEmpty() && hasUnsupportedMedia)
                responsesContent.append(QJsonObject{
                    {"type", "input_text"                },
                    {"text", QStringLiteral("[不支持的媒体输入]")},
                });
            content = responsesContent;
        }

        if ((content.isString() && !content.toString().isEmpty())
            || (content.isArray() && !content.toArray().isEmpty()))
            input.append(QJsonObject{
                {"type",    "message"},
                {"role",    role     },
                {"content", content  },
            });

        if (message[QLatin1String("tool_calls")].isArray()) {
            for (const QJsonValue& toolValue : message[QLatin1String("tool_calls")].toArray()) {
                const QJsonObject tool     = toolValue.toObject();
                const QJsonObject function = tool[QLatin1String("function")].toObject();
                input.append(QJsonObject{
                    {"type",      "function_call"                             },
                    {"call_id",   tool[QLatin1String("id")].toString()        },
                    {"name",      function[QLatin1String("name")].toString()  },
                    {"arguments", function[QLatin1String("arguments")].toString()},
                });
            }
        }
    }
    return input;
}

ChatRequestBuildResult buildChatRequest(const ChatRequestOptions& opts, const QJsonArray& rawMessages) {
    ChatRequestBuildResult result;

    QJsonArray safeMessages = rawMessages;
    normalizeToolMessageSequence(safeMessages);

    result.sanitizeRepairs = sanitizeRequestMessages(safeMessages, &result.sanitizeIssues);
    const QString structureError = validateRequestMessages(safeMessages);
    if (!structureError.isEmpty()) {
        result.error = structureError;
        return result;
    }

    const bool metaMarkerRouteOk = opts.deepseekAdapter && !opts.usesResponsesApi;
    if (opts.capMetaMarker && !metaMarkerRouteOk) {
        result.metaMarkerRouteUnsupported = true;
    } else if (opts.capMetaMarker) {
        int insertAt = -1;
        for (int i = safeMessages.size() - 1; i >= 0; --i) {
            if (safeMessages.at(i).toObject().value(QLatin1String("role")).toString() == QLatin1String("user")) {
                insertAt = i;
                break;
            }
        }
        if (insertAt < 0) {
            result.metaMarkerMissingUser = true;
        } else {
            const QString reminder    = buildLatestReminderContent(opts.reminderDate);
            const int     totalBefore = safeMessages.size();
            safeMessages.insert(
                insertAt,
                QJsonObject{
                    {"role",    QStringLiteral("latest_reminder")},
                    {"content", reminder                         },
                }
            );
            result.metaMarkerInjected    = true;
            result.metaMarkerInsertAt    = insertAt;
            result.metaMarkerTotalBefore = totalBefore;
            result.metaMarkerContent     = reminder;
            result.metaMarkerNextRole =
                safeMessages.at(insertAt + 1).toObject().value(QLatin1String("role")).toString();
        }
    }

    QJsonObject requestBody;
    requestBody[QLatin1String("model")] = opts.model;
    const QJsonArray wireMessages =
        opts.usesResponsesApi ? messagesToResponsesInput(safeMessages) : safeMessages;
    if (opts.usesResponsesApi) {
        const QString inputError = validateResponsesInput(wireMessages);
        if (!inputError.isEmpty()) {
            result.error = inputError;
            return result;
        }
    }
    requestBody[opts.usesResponsesApi ? QLatin1String("input") : QLatin1String("messages")] = wireMessages;
    requestBody[QLatin1String("temperature")] = opts.temperature;
    requestBody[QLatin1String("stream")]      = opts.isStreaming;
    if (opts.isStreaming && !opts.usesResponsesApi)
        requestBody[QLatin1String("stream_options")] = QJsonObject{
            {"include_usage", true},
        };

    if (opts.capReasoning) {
        if (opts.usesResponsesApi) {
            QJsonObject reasoning{
                {"summary", "auto"},
            };
            if (!opts.reasoningEffort.isEmpty()) reasoning[QLatin1String("effort")] = opts.reasoningEffort;
            requestBody[QLatin1String("reasoning")] = reasoning;
        } else if (!opts.reasoningEffort.isEmpty()) {
            requestBody[QLatin1String("reasoning_effort")] = opts.reasoningEffort;
        }
    }

    if (opts.requestNativeTitle)
        requestBody[QLatin1String("title")] = QJsonObject{
            {"enabled", true},
        };

    if (!opts.extraParams.isEmpty()) {
        for (auto it = opts.extraParams.constBegin(); it != opts.extraParams.constEnd(); ++it) {
            if (it.key() == QLatin1String("messages") || it.key() == QLatin1String("input")) continue;
            if (opts.hasPdf && it.key() == QLatin1String("model")) continue;
            if (opts.requestNativeTitle && it.key() == QLatin1String("title")) continue;
            requestBody[it.key()] = it.value();
        }
    }

    if (!opts.toolsEnabled) {
        QJsonArray       filtered;
        const QJsonArray tools = requestBody.value(QLatin1String("tools")).toArray();
        for (const auto& toolValue : tools) {
            const QJsonObject tool = toolValue.toObject();
            QString           name =
                tool.value(QLatin1String("function")).toObject().value(QLatin1String("name")).toString();
            if (name.isEmpty()) name = tool.value(QLatin1String("name")).toString();
            if (name == QLatin1String("shell_exec")) continue;
            filtered.append(tool);
        }
        if (filtered.isEmpty()) {
            requestBody.remove(QLatin1String("tools"));
            requestBody.remove(QLatin1String("tool_choice"));
        } else {
            requestBody[QLatin1String("tools")] = filtered;
            const auto choice = requestBody.value(QLatin1String("tool_choice")).toObject();
            if (choice.value(QLatin1String("name")).toString() == QLatin1String("shell_exec")
                || choice.value(QLatin1String("function")).toObject().value(QLatin1String("name")).toString()
                       == QLatin1String("shell_exec")) {
                requestBody.remove(QLatin1String("tool_choice"));
            }
        }
    }

    if (opts.injectTools) injectToolDefinitions(requestBody, opts.toolOptions);

    result.ok   = true;
    result.body = std::move(requestBody);
    return result;
}

QString buildRequestFacts(
    const QJsonObject& requestBody,
    const QString&     model,
    bool               usesResponsesApi,
    qint64             payloadBytes,
    int                sanitizeRepairs
) {
    const QJsonArray wireMessages =
        requestBody.value(usesResponsesApi ? QLatin1String("input") : QLatin1String("messages")).toArray();
    int           toolCalls   = 0;
    int           toolResults = 0;
    QSet<QString> roleKinds;
    for (const QJsonValue& value : wireMessages) {
        const QJsonObject item = value.toObject();
        if (usesResponsesApi) {
            const QString type = item.value(QLatin1String("type")).toString();
            roleKinds.insert(type);
            if (type == QLatin1String("function_call")) ++toolCalls;
            else if (type == QLatin1String("function_call_output")) ++toolResults;
        } else {
            const QString role = item.value(QLatin1String("role")).toString();
            roleKinds.insert(role);
            if (role == QLatin1String("tool")) ++toolResults;
            toolCalls += item.value(QLatin1String("tool_calls")).toArray().size();
        }
    }
    QStringList kinds = roleKinds.values();
    std::sort(kinds.begin(), kinds.end());
    return QStringLiteral(
               "model=%1 protocol=%2 payload=%3B wire=%4 条 roles=[%5] tool_calls=%6 "
               "tool_results=%7 本地清洗=%8 处"
    )
        .arg(model)
        .arg(usesResponsesApi ? QStringLiteral("responses") : QStringLiteral("chat_completions"))
        .arg(payloadBytes)
        .arg(wireMessages.size())
        .arg(kinds.join(QLatin1Char(',')))
        .arg(toolCalls)
        .arg(toolResults)
        .arg(sanitizeRepairs);
}

ContextSummaryBuildResult buildContextSummaryReplayRequest(
    const QJsonObject&       mainBody,
    const ContextCompaction& plan,
    bool                     responses,
    int                      maxTokens
) {
    ContextSummaryBuildResult out;
    const QJsonArray          prefix = plan.replayInput;
    if (prefix.isEmpty()) return out;

    const QString model  = mainBody.value(QLatin1String("model")).toString();
    QJsonObject   replay = baseSummaryBody(mainBody);

    const QJsonValue toolsValue      = mainBody.value(QLatin1String("tools"));
    bool             clientToolsOnly = toolsValue.isArray() && !toolsValue.toArray().isEmpty();
    for (const auto& toolValue : toolsValue.toArray()) {
        if (toolValue.toObject().value(QLatin1String("type")).toString() != QLatin1String("function")) {
            clientToolsOnly = false;
            break;
        }
    }
    if (clientToolsOnly) {
        replay[QLatin1String("tools")]       = toolsValue;
        replay[QLatin1String("tool_choice")] = QStringLiteral("none");
    } else if (toolsValue.isArray() && !toolsValue.toArray().isEmpty()) {
        out.skippedServerTools = true;
        out.skippedToolsCount  = toolsValue.toArray().size();
    }

    const QString instruction = contextSummaryInstruction();
    if (responses) {
        QJsonArray input = prefix;
        input.append(QJsonObject{
            {"type",    "message"                                                         },
            {"role",    "user"                                                            },
            {"content", QJsonArray{QJsonObject{{"type", "input_text"}, {"text", instruction}}}},
        });
        replay[QLatin1String("input")]             = input;
        replay[QLatin1String("store")]             = false;
        replay[QLatin1String("max_output_tokens")] = plan.outputTokens;
    } else {
        QJsonArray messages = prefix;
        messages.append(QJsonObject{{"role", "user"}, {"content", instruction}});
        replay[QLatin1String("messages")] = messages;
        replay[usesCompletionTokenLimit(model) ? QLatin1String("max_completion_tokens") : QLatin1String("max_tokens")] =
            plan.outputTokens;
    }

    out.prefixTokens = estimateContextTokens(QJsonValue(prefix));
    if (contextRequestFits(replay, responses, maxTokens)) {
        out.ok         = true;
        out.replayUsed = true;
        out.body       = std::move(replay);
    }
    return out;
}

bool buildContextSummaryChunkRequest(
    const QJsonObject& mainBody,
    const QString&     previousSummary,
    const QString&     chunk,
    int                outputTokens,
    bool               responses,
    int                maxTokens,
    QJsonObject*       outBody
) {
    if (!outBody) return false;
    const QString model = mainBody.value(QLatin1String("model")).toString();
    QJsonObject   body  = baseSummaryBody(mainBody);
    const QString input =
        previousSummary.isEmpty() ? chunk : QStringLiteral("已有摘要：\n") + previousSummary + QStringLiteral("\n\n新增记录：\n") + chunk;
    if (responses) {
        body[QLatin1String("input")] = QJsonArray{
            QJsonObject{{"type", "message"}, {"role", "system"}, {"content", contextSummaryPrompt()}},
            QJsonObject{{"type", "message"}, {"role", "user"},   {"content", input}                 },
        };
        body[QLatin1String("store")]             = false;
        body[QLatin1String("max_output_tokens")] = outputTokens;
    } else {
        body[QLatin1String("messages")] = QJsonArray{
            QJsonObject{{"role", "system"}, {"content", contextSummaryPrompt()}},
            QJsonObject{{"role", "user"},   {"content", input}                 },
        };
        body[usesCompletionTokenLimit(model) ? QLatin1String("max_completion_tokens") : QLatin1String("max_tokens")] =
            outputTokens;
    }
    if (!contextRequestFits(body, responses, maxTokens)) return false;
    *outBody = std::move(body);
    return true;
}

QString extractContextSummaryText(const QJsonObject& response, bool responses) {
    QString summary;
    if (responses) {
        if (response.value(QLatin1String("status")).toString() == QLatin1String("completed"))
            summary = responseOutputText(response.value(QLatin1String("output")).toArray());
    } else {
        const auto choices = response.value(QLatin1String("choices")).toArray();
        if (!choices.isEmpty()) {
            const auto choice  = choices.first().toObject();
            const auto reason  = choice.value(QLatin1String("finish_reason")).toString();
            const auto message = choice.value(QLatin1String("message")).toObject();
            if ((reason.isEmpty() || reason == QLatin1String("stop"))
                && message.value(QLatin1String("tool_calls")).toArray().isEmpty())
                summary = message.value(QLatin1String("content")).toString();
        }
    }
    summary = splitEmbeddedContent(summary).answer.trimmed();
    if (summary.isEmpty() || summary.toUtf8().size() > 64 * 1024) return QString();
    return summary;
}

QString buildAutoTitlePrompt(const QVector<MessageData>& messages) {
    const auto extractText = [](const MessageData& message) {
        QString text = message.content;
        for (const auto& part : message.parts)
            if (part.type == QLatin1String("text")) text += QLatin1Char('\n') + part.text;
        if (text.contains(QLatin1String("data:"), Qt::CaseInsensitive)
            || text.contains(QLatin1String("base64"), Qt::CaseInsensitive))
            return QString();
        return text.simplified();
    };
    QString firstUserText;
    QString lastUserText;
    QString finalAnswerText;
    for (const auto& message : messages) {
        if (message.role != QLatin1String("user")) continue;
        const QString text = extractText(message);
        if (text.isEmpty()) continue;
        if (firstUserText.isEmpty()) firstUserText = text.left(240);
        lastUserText = text.left(400);
    }
    for (auto it = messages.crbegin(); it != messages.crend(); ++it) {
        if (it->role != QLatin1String("assistant")) continue;
        if (!it->toolCallsJson.isEmpty() && it->toolCallsJson != QLatin1String("[]")) continue;
        finalAnswerText = extractText(*it).left(400);
        if (!finalAnswerText.isEmpty()) break;
    }
    if (firstUserText.isEmpty() && lastUserText.isEmpty() && finalAnswerText.isEmpty()) return QString();

    QString prompt = QStringLiteral(
        "请综合用户的问题和助手的回答，概括这段对话的主题，生成一个不超过16个汉字的标题。"
        "只输出标题，不要解释、引号、标点列表或工具调用。\n\n"
    );
    if (!firstUserText.isEmpty()) prompt += QStringLiteral("用户：") + firstUserText + QLatin1Char('\n');
    if (!lastUserText.isEmpty() && lastUserText != firstUserText)
        prompt += QStringLiteral("用户（最近）：") + lastUserText + QLatin1Char('\n');
    if (!finalAnswerText.isEmpty()) prompt += QStringLiteral("助手（最近回复）：") + finalAnswerText;
    return prompt;
}

QJsonObject buildAutoTitleRequestBody(
    const QString&     modelId,
    const QJsonObject& extraParams,
    const QString&     prompt,
    bool               responses,
    bool               anthropic
) {
    QJsonObject body = extraParams;
    for (const auto* field :
         {"tools",
          "tool_choice",
          "parallel_tool_calls",
          "stream_options",
          "messages",
          "input",
          "instructions",
          "response_format",
          "text",
          "modalities",
          "audio",
          "max_tokens",
          "max_completion_tokens",
          "max_output_tokens",
          "previous_response_id",
          "conversation",
          "prompt",
          "store"})
        body.remove(QLatin1String(field));
    body[QLatin1String("model")]  = modelId;
    body[QLatin1String("stream")] = false;

    const bool reasoningTitleModel =
        usesCompletionTokenLimit(modelId) || modelId.contains(QLatin1String("reasoner"), Qt::CaseInsensitive)
        || modelId.contains(QLatin1String("thinking"), Qt::CaseInsensitive);
    const int titleTokenLimit = reasoningTitleModel ? 128 : 64;
    if (responses) {
        body[QLatin1String("input")]             = prompt;
        body[QLatin1String("store")]             = false;
        body[QLatin1String("max_output_tokens")] = titleTokenLimit;
    } else {
        body[QLatin1String("messages")] = QJsonArray{
            QJsonObject{{"role", "user"}, {"content", prompt}},
        };
        const bool completionLimit = !anthropic && usesCompletionTokenLimit(modelId);
        body[completionLimit ? QLatin1String("max_completion_tokens") : QLatin1String("max_tokens")] = titleTokenLimit;
    }
    return body;
}

QString extractAutoTitleResponse(const QByteArray& body, bool responses, bool anthropic) {
    const auto object = QJsonDocument::fromJson(body).object();
    QString    title;
    if (responses) {
        if (object[QLatin1String("status")].toString() != QLatin1String("completed")) return QString();
        title = responseOutputText(object[QLatin1String("output")].toArray());
    } else if (anthropic) {
        if (object[QLatin1String("stop_reason")].toString() != QLatin1String("end_turn")) return QString();
        for (const auto& block : object[QLatin1String("content")].toArray())
            if (block.toObject()[QLatin1String("type")].toString() == QLatin1String("text"))
                title += block.toObject()[QLatin1String("text")].toString();
    } else {
        const auto choices = object[QLatin1String("choices")].toArray();
        if (choices.isEmpty()) return QString();
        const auto choice = choices.first().toObject();
        if (choice[QLatin1String("finish_reason")].toString() != QLatin1String("stop")) return QString();
        title = choice[QLatin1String("message")].toObject()[QLatin1String("content")].toString();
    }
    title = splitEmbeddedContent(title).answer.simplified();
    if (title.isEmpty() || title.size() > 80 || title.contains(QLatin1String("data:"), Qt::CaseInsensitive))
        return QString();
    return title.left(32);
}

QString formatApiHttpError(
    int                         httpStatus,
    QNetworkReply::NetworkError netError,
    const QString&              netErrorString,
    const QByteArray&           responseBody,
    int                         sanitizeRepairs,
    QString*                    outDetailMsg
) {
    const QString detailMsg = extractHttpErrorMessage(responseBody);
    if (outDetailMsg) *outDetailMsg = detailMsg;

    QString suggestion;
    if (httpStatus == 401 || httpStatus == 403) suggestion = QStringLiteral("API 密钥无效或已过期");
    else if (httpStatus == 400 || httpStatus == 422)
        suggestion = QStringLiteral("请求被服务端拒绝：历史结构或请求参数不被该模型接受");
    else if (httpStatus == 429) suggestion = QStringLiteral("请求频率过高，请稍后再试");
    else if (httpStatus >= 500) suggestion = QStringLiteral("AI 服务端异常，请稍后重试");
    else if (netError == QNetworkReply::ConnectionRefusedError || netError == QNetworkReply::HostNotFoundError
             || netError == QNetworkReply::TimeoutError)
        suggestion = QStringLiteral("无法连接到 AI 服务，请检查网络连接");
    else suggestion = netErrorString;

    QStringList parts;
    if (httpStatus > 0) parts << QStringLiteral("状态码: %1").arg(httpStatus);
    if (!detailMsg.isEmpty()) parts << detailMsg;
    parts << suggestion;
    if ((httpStatus == 400 || httpStatus == 422) && sanitizeRepairs > 0)
        parts << QStringLiteral("本次已自动清洗 %1 处历史结构，可重试一次").arg(sanitizeRepairs);
    return QStringLiteral("API 请求失败\n") + parts.join(QLatin1Char('\n'));
}

} // namespace mod::chatbot
