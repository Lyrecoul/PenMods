// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "tweaker/InputPageService.h"

#include "common/Event.h"
#include "tweaker/KeyBoard.h"

#include <QQmlContext>

namespace mod {

InputPageService::InputPageService() : Logger("InputPageService") {
    connect(&Event::getInstance(), &Event::beforeUiInitialization, this, [this](QQuickView&, QQmlContext* context) {
        context->setContextProperty("inputPage", this);
    });
}

bool InputPageService::open(const QJSValue& options) {
    QString  text;
    QString  placeholder;
    bool     password   = false;
    bool     allowEmpty = false;
    QJSValue onAccepted;
    QJSValue onDismissed;

    if (options.isString()) {
        text = options.toString();
    } else if (options.isObject() && !options.isArray()) {
        const QJSValue textVal = options.property(QStringLiteral("text"));
        if (!textVal.isUndefined() && !textVal.isNull()) text = textVal.toString();

        const QJSValue placeholderVal = options.property(QStringLiteral("placeholder"));
        const QJSValue titleVal       = options.property(QStringLiteral("title"));
        if (!placeholderVal.isUndefined() && !placeholderVal.isNull() && !placeholderVal.toString().isEmpty()) {
            placeholder = placeholderVal.toString();
        } else if (!titleVal.isUndefined() && !titleVal.isNull()) {
            placeholder = titleVal.toString();
        }

        const QJSValue passwordVal = options.property(QStringLiteral("password"));
        if (passwordVal.isBool()) password = passwordVal.toBool();

        const QJSValue allowEmptyVal = options.property(QStringLiteral("allowEmpty"));
        if (allowEmptyVal.isBool()) allowEmpty = allowEmptyVal.toBool();

        const QJSValue acceptedVal = options.property(QStringLiteral("onAccepted"));
        if (acceptedVal.isCallable()) onAccepted = acceptedVal;

        const QJSValue dismissedVal = options.property(QStringLiteral("onDismissed"));
        if (dismissedVal.isCallable()) onDismissed = dismissedVal;
    }

    auto& kb = KeyBoard::getInstance();
    const uint64_t gen = ++m_sessionGen;
    if (m_showing) {
        // 已被打开时先通知旧调用方关闭，同时保留首次打开时保存的 autoSendScan 快照。
        QJSValue prevDismissed = std::move(m_onDismissed);
        m_onAccepted           = QJSValue();
        m_onDismissed          = QJSValue();
        invokeCallback(std::move(prevDismissed), {}, "onDismissed");
        if (m_sessionGen != gen) {
            return m_showing;
        }
        emit dismissed();
        if (m_sessionGen != gen) {
            return m_showing;
        }
    } else {
        m_savedAutoSendScan = kb.autoSendScan();
        kb.setInputPageShowing(true);
        kb.setAutoSendScan(false);
        m_showing = true;
        emit showingChanged();
        if (m_sessionGen != gen) {
            return m_showing;
        }
    }

    m_onAccepted  = std::move(onAccepted);
    m_onDismissed = std::move(onDismissed);

    emit _openRequested(text, placeholder, password, allowEmpty);
    return true;
}

void InputPageService::close() {
    if (!m_showing) return;
    emit _closeRequested();
    finishSession(false, QString());
}

void InputPageService::_notifyAccepted(const QString& text) {
    if (!m_showing) return;
    finishSession(true, text);
}

void InputPageService::_notifyDismissed() {
    if (!m_showing) return;
    finishSession(false, QString());
}

void InputPageService::_notifyOpenFailed(const QString& reason) {
    warn("inputPage open failed: {}", reason.toStdString());
    if (!m_showing) return;
    finishSession(false, QString());
}

void InputPageService::finishSession(bool wasAccepted, const QString& text) {
    // 先把回调移到局部变量并清空成员，防止回调里重入 open() 时被覆盖。
    QJSValue acceptedCb  = std::move(m_onAccepted);
    QJSValue dismissedCb = std::move(m_onDismissed);
    m_onAccepted         = QJSValue();
    m_onDismissed        = QJSValue();

    const bool savedAutoSendScan = m_savedAutoSendScan;
    m_savedAutoSendScan          = false;
    m_showing                    = false;
    ++m_sessionGen;

    auto& kb = KeyBoard::getInstance();
    // 顺序不能反：KeyBoard::setAutoSendScan(true) 在 inputPageShowing 为 true 时会直接忽略。
    kb.setInputPageShowing(false);
    kb.setAutoSendScan(savedAutoSendScan);

    emit showingChanged();

    if (wasAccepted) {
        invokeCallback(std::move(acceptedCb), {QJSValue(text)}, "onAccepted");
        emit accepted(text);
    } else {
        invokeCallback(std::move(dismissedCb), {}, "onDismissed");
        emit dismissed();
    }
}

void InputPageService::invokeCallback(QJSValue callback, const QJSValueList& args, const char* name) {
    if (!callback.isCallable()) return;
    const QJSValue res = callback.call(args);
    if (res.isError()) {
        warn("inputPage {} callback error: {}", name, res.toString().toStdString());
    }
}

} // namespace mod
