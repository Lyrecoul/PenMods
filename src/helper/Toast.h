// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include "common/service/Singleton.h"

#include <QObject>
#include <QString>
#include <QVariant>

namespace mod {

/**
 * @brief 供 QML / 插件直接调用的 Toast 提示服务（context property: `toast`）
 *
 * 解决旧信号 `qmlGlobal.showToast(msg, color)` 必须传两个参数且少参会静默失败的问题。
 * 可在任意线程调用，非 GUI 线程会自动投递到主线程执行。
 */
class Toast : public QObject, public Singleton<Toast> {
    Q_OBJECT

public:
    Q_INVOKABLE void show(const QString& text, const QVariant& color = QVariant());
    Q_INVOKABLE void info(const QString& text);
    Q_INVOKABLE void success(const QString& text);
    Q_INVOKABLE void warn(const QString& text);
    Q_INVOKABLE void error(const QString& text);

private:
    friend Singleton<Toast>;
    explicit Toast();
};

} // namespace mod
