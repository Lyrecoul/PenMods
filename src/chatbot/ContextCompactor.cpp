// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "chatbot/ContextCompactor.h"

#include "chatbot/RequestBuilder.h"
#include "chatbot/UsageTracker.h"

#include <QJsonDocument>

namespace mod::chatbot {

ContextCompactor::ContextCompactor(HttpRequestRunner* runner) : m_runner(runner) {}

void ContextCompactor::emitInfo(const std::string& msg) const {
    if (m_callbacks.logInfo) m_callbacks.logInfo(msg);
}

void ContextCompactor::prepareAndDispatch(QObject* context, CompactionInput input) {
    auto plan = prepareContext(
        input.requestBody,
        input.usesResponsesApi,
        input.maxContextSize,
        input.hasSession ? input.existingSummary : ContextSummary{}
    );
    if (plan.status == ContextCompaction::TooLarge
        || (plan.status == ContextCompaction::Compact && !input.hasSession && !plan.fallbackFits)) {
        if (m_callbacks.onError) m_callbacks.onError(QStringLiteral("估算上下文超出模型设置的 Token 上限。请缩短当前输入或调高上限。"));
        return;
    }
    if (plan.status == ContextCompaction::Compact && input.hasSession) {
        // 压缩规模写进日志：回答变慢或命中率下降时，先确认是不是压缩变频繁了
        // （每压缩一次，压缩后的主请求从 system 之后都要重新计费一次）。
        emitInfo(
            "[Cache] 上下文压缩触发：把较早的 " + std::to_string(plan.summary.coveredItems) + " 条消息换成摘要，保留 "
            + std::to_string(plan.retainedInput.size()) + " 条（含 system）"
        );
        auto req = std::make_shared<ContextRequest>(ContextRequest{
            std::move(input.requestBody),
            std::move(plan),
            std::move(input.conversation),
            std::move(input.sessionId),
            std::move(input.endpoint),
            std::move(input.apiKey),
            std::move(input.model),
            input.seq,
            input.maxContextSize,
            input.usesResponsesApi,
            input.isStreaming,
            input.restrictRedirect,
            input.nativeTitle,
        });
        if (m_callbacks.onToast) m_callbacks.onToast(QStringLiteral("正在压缩较早的对话"));
        requestSummary(context, req);
        return;
    }
    if (m_callbacks.onReady) {
        m_callbacks.onReady(input.requestBody, input.seq, input.restrictRedirect, input.nativeTitle, false);
    }
}

// 压缩前先让模型把"较早的对话"总结成摘要。这里的关键是**摘要请求本身要复用主请求的前缀**：
// replayInput 是上一次主请求的真实开头（system + 旧摘要 + 本次要压缩的区间），我们只在它末尾
// 追加一条 user 指令。服务端上下文缓存按前缀命中，于是这次调用几乎全部是缓存读，只有指令和
// 输出是新 token；参考 dsh-compaction-basic 的 "Summarization reuses the provider's warm prefix" 设计。
void ContextCompactor::requestSummary(QObject* context, const std::shared_ptr<ContextRequest>& req) {
    QJsonObject body;

    if (!req->summaryStarted) {
        req->summaryStarted = true;
        const auto replay   = buildContextSummaryReplayRequest(req->body, req->plan, req->responses, req->maxTokens);
        if (replay.skippedServerTools) {
            emitInfo(
                "[Cache] 摘要请求未复用工具定义：含服务端工具 " + std::to_string(replay.skippedToolsCount)
                + " 个，避免压缩期间触发联网/生图"
            );
        }
        if (replay.ok) {
            req->replayFits = true;
            body            = std::move(replay.body);
            emitInfo(
                "[Cache] 上下文压缩：摘要请求复用主请求前缀 " + std::to_string(req->plan.replayInput.size())
                + " 条（估算 " + std::to_string(replay.prefixTokens) + " tok），输出上限 "
                + std::to_string(req->plan.outputTokens) + " tok"
            );
        } else if (!req->plan.replayInput.isEmpty()) {
            emitInfo(
                "[Cache] 上下文压缩：复用前缀超出上下文预算（" + std::to_string(req->plan.replayInput.size())
                + " 条，估算 " + std::to_string(replay.prefixTokens) + " tok），改用分块摘要"
            );
        }
    }

    if (!req->replayFits) {
        if (req->plan.chunks.isEmpty()) {
            handleFailure(*req);
            return;
        }
        const QString chunk = req->plan.chunks.takeFirst();
        if (!buildContextSummaryChunkRequest(
                req->body,
                req->plan.summary.text,
                chunk,
                req->plan.outputTokens,
                req->responses,
                req->maxTokens,
                &body
            )) {
            emitInfo("[Cache] 上下文压缩：摘要请求仍超出上下文预算，放弃本次压缩");
            handleFailure(*req);
            return;
        }
        emitInfo(
            "[Cache] 上下文压缩：分块摘要，剩余 " + std::to_string(req->plan.chunks.size()) + " 块（本块估算 "
            + std::to_string(estimateContextTokens(QJsonValue(chunk))) + " tok）"
        );
    }

    HttpRequestOptions opts;
    opts.contentType    = QStringLiteral("application/json");
    opts.bearerToken    = req->key.toUtf8();
    opts.redirectPolicy = QNetworkRequest::SameOriginRedirectPolicy;
    opts.timeoutMs      = kTimeoutMs;
    opts.maxBytes       = kMaxReplyBytes;

    auto onFinished = [this, context, req](const HttpResponse& resp) {
        const bool ok       = !resp.timedOut && !resp.tooLarge && resp.error == QNetworkReply::NoError;
        const auto response = ok ? QJsonDocument::fromJson(resp.body).object() : QJsonObject{};
        if (!m_callbacks.currentState) return;
        const CurrentState state = m_callbacks.currentState(req->sessionId);
        if (state.cancelled || req->seq != state.seq || req->sessionId != state.sessionId) return;
        if (state.conversation == nullptr || !sameConversation(*state.conversation, req->conversation)
            || req->endpoint != state.endpoint || req->key != state.apiKey || req->model != state.model
            || req->maxTokens != state.maxContextSize || req->responses != state.usesResponsesApi
            || req->streaming != state.isStreaming) {
            if (m_callbacks.onError) m_callbacks.onError(QStringLiteral("压缩期间对话或模型设置已更改，请重试。"));
            return;
        }

        if (response.value("usage").isObject()) {
            const auto   parsed = parseUsageTokens(response.value("usage").toObject());
            const double rate =
                parsed.input > 0 ? 100.0 * static_cast<double>(parsed.cached) / static_cast<double>(parsed.input) : 0.0;
            char buf[160];
            std::snprintf(
                buf,
                sizeof(buf),
                "[Cache] 压缩摘要请求: 缓存 %llu/%llu tokens (%.1f%%)",
                static_cast<unsigned long long>(parsed.cached),
                static_cast<unsigned long long>(parsed.input),
                rate
            );
            emitInfo(buf);
        }

        req->plan.summary.text = extractContextSummaryText(response, req->responses);
        if (!req->plan.summary.text.isEmpty()) {
            // 分块摘要逐块推进，全部完成后才把合并摘要写回主请求。
            if (!req->replayFits && !req->plan.chunks.isEmpty()) {
                requestSummary(context, req);
                return;
            }
            if (applyContextSummary(req->body, req->responses, req->maxTokens, req->plan)) {
                if (m_callbacks.onSummaryCommitted) m_callbacks.onSummaryCommitted(req->sessionId, req->plan.summary);
                // 压缩后主请求的前缀必然重建（摘要换了），前缀日志里标成"预期"，不当成异常。
                if (m_callbacks.onReady) {
                    m_callbacks.onReady(req->body, req->seq, req->restrictRedirect, req->nativeTitle, true);
                }
                return;
            }
        }
        handleFailure(*req);
    };

    const QByteArray payload = QJsonDocument(body).toJson(QJsonDocument::Compact);
    if (m_poster) {
        m_poster(context, QUrl(req->endpoint), payload, opts, std::move(onFinished));
    } else if (m_runner) {
        m_runner->post(context, QUrl(req->endpoint), payload, opts, std::move(onFinished));
    } else {
        handleFailure(*req);
    }
}

void ContextCompactor::handleFailure(const ContextRequest& req) {
    if (!req.plan.fallbackFits) {
        if (m_callbacks.onError) m_callbacks.onError(QStringLiteral("上下文压缩失败。请重试，或缩短当前输入。"));
        return;
    }
    if (m_callbacks.onToast) m_callbacks.onToast(QStringLiteral("上下文压缩未完成，本次使用现有上下文"));
    if (m_callbacks.onReady) {
        m_callbacks.onReady(req.body, req.seq, req.restrictRedirect, req.nativeTitle, false);
    }
}

} // namespace mod::chatbot
