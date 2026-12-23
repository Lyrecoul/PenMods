// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include <QJsonArray>
#include <QJsonValue>
#include <QString>
#include <QStringList>

namespace mod::chatbot {

// 工具调用被取消或未完成时的占位结果
QString pendingToolResultText();

// 工具调用参数必须是合法 JSON 对象字符串。流式中断/旧版本落库可能留下空串或半截 JSON，
// 严格实现的服务端会校验历史里的 arguments 并直接回 400。这里统一成可发送的形式：
// 解析不了就退化成 "{}"（唯一语义中性的合法参数），保住这条调用和它的工具结果。
QString normalizedToolArguments(const QJsonValue& value, bool* repaired = nullptr);

// tool_calls 条目按 OpenAI 规范只保留 id/type/function，并逐项校验：空 id 无法和
// tool 结果配对，空函数名会被严格服务端拒绝，服务端附加字段（index 等）也会让按
// schema 校验的网关 400。
QJsonArray normalizedToolCalls(const QJsonArray& calls, int* repaired = nullptr);

// tool 结果只接受字符串；空结果补一句占位，数组/对象形式的历史结果折叠成文本。
QString normalizedToolContent(const QJsonValue& value, bool* repaired = nullptr);

// 把 tool_calls / tool 结果整理成服务端一定接受的结构，只作用在请求体副本上
// （session.messages 不受影响）。详见 Backend.cpp 调用处的说明。
void normalizeToolMessageSequence(QJsonArray& messages);

// 发送前的非结构性清洗：角色白名单、空消息、多模态 parts 的类型/内容。
// 同样只改请求体副本，历史完整保留；issues 只记位置和原因，不落正文。
int sanitizeRequestMessages(QJsonArray& messages, QStringList* issues = nullptr);

// 最后一道本地校验。清洗后仍不合法时阻止发送：既省掉一次注定失败的请求，也把
// "哪一条、什么原因"写进日志给用户看，而不是让接口回 400 让人摸不着头脑。
// 返回空串表示通过；错误描述只含下标/角色/id，不含消息正文。
QString validateRequestMessages(const QJsonArray& messages);

// Responses API 的 input 是扁平 item 列表：这里只校验喂给它之前的结构是否自洽，
// 避免 function_call(function_call_output) 缺 call_id 之类的 400。
QString validateResponsesInput(const QJsonArray& input);

} // namespace mod::chatbot
