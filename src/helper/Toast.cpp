// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "helper/Toast.h"

#include "common/Event.h"
#include "common/Utils.h"

#include <QColor>
#include <QCoreApplication>
#include <QMetaObject>
#include <QQmlContext>
#include <QThread>

namespace mod {

namespace {

// 与 resource/models/YDP02X/qml/commons/YColors.qml 调色板保持一致。
constexpr const char* kDefaultColor = "#1A1B21"; // YColors.surface / grayNormal
constexpr const char* kInfoColor    = "#3676B3"; // YColors.info / azure.solid
constexpr const char* kSuccessColor = "#38814B"; // YColors.success / greenFamily.solid
constexpr const char* kWarnColor    = "#9A6834"; // YColors.warning / amber.solid
constexpr const char* kErrorColor   = "#CB4341"; // YColors.danger / rose.solid

QColor resolveColor(const QVariant& value) {
    if (value.isValid() && !value.isNull()) {
        if (value.userType() == QMetaType::QColor) {
            const QColor c = value.value<QColor>();
            if (c.isValid()) return c;
        }
        const QString name = value.toString().trimmed();
        if (!name.isEmpty()) {
            const QColor c(name);
            if (c.isValid()) return c;
        }
    }
    return QColor(QString::fromLatin1(kDefaultColor));
}

} // namespace

Toast::Toast() {
    connect(&Event::getInstance(), &Event::beforeUiInitialization, this, [this](QQuickView&, QQmlContext* context) {
        context->setContextProperty("toast", this);
    });
}

void Toast::show(const QString& text, const QVariant& color) {
    if (text.isEmpty()) return;
    const QColor resolved = resolveColor(color);
    auto*        app      = QCoreApplication::instance();
    if (app && QThread::currentThread() != app->thread()) {
        QMetaObject::invokeMethod(
            this,
            [text, resolved]() { showToast(text.toStdString(), resolved); },
            Qt::QueuedConnection
        );
        return;
    }
    showToast(text.toStdString(), resolved);
}

void Toast::info(const QString& text) { show(text, QString::fromLatin1(kInfoColor)); }

void Toast::success(const QString& text) { show(text, QString::fromLatin1(kSuccessColor)); }

void Toast::warn(const QString& text) { show(text, QString::fromLatin1(kWarnColor)); }

void Toast::error(const QString& text) { show(text, QString::fromLatin1(kErrorColor)); }

} // namespace mod
