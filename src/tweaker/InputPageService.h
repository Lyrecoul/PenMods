// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include "common/service/Logger.h"
#include "common/service/Singleton.h"

#include <QJSValue>
#include <QObject>
#include <QString>

#include <cstdint>

namespace mod {

/**
 * @brief 供插件与宿主共用的全局输入框/键盘服务（QML context property: `inputPage`）
 *
 * 宿主只维护并复用单个 `YInputPage` 实例（由 PluginInputPageHost.qml 延迟创建），
 * 自动遵循 `keyBoard.keyboardLayout` 布局设置，并自动维护
 * `keyBoard.inputPageShowing` 与 `keyBoard.autoSendScan` 的保存/恢复。
 */
class InputPageService : public QObject, public Singleton<InputPageService>, private Logger {
    Q_OBJECT

    Q_PROPERTY(bool showing READ showing NOTIFY showingChanged)

public:
    bool showing() const { return m_showing; }

    /// 打开输入框。支持：
    ///   - 无参：空预填
    ///   - 字符串：`open("prefill")`
    ///   - 配置对象：`open({ text, title, placeholder, password, allowEmpty, onAccepted, onDismissed })`
    Q_INVOKABLE bool open(const QJSValue& options = QJSValue());

    /// 关闭当前输入框并按取消/关闭处理。
    Q_INVOKABLE void close();

    // 仅供宿主 PluginInputPageHost.qml 回调
    Q_INVOKABLE void _notifyAccepted(const QString& text);
    Q_INVOKABLE void _notifyDismissed();
    Q_INVOKABLE void _notifyOpenFailed(const QString& reason);

signals:
    void showingChanged();
    void accepted(const QString& text);
    void dismissed();

    // 宿主桥接信号
    void _openRequested(const QString& text, const QString& placeholder, bool password, bool allowEmpty);
    void _closeRequested();

private:
    friend Singleton<InputPageService>;
    explicit InputPageService();

    void finishSession(bool wasAccepted, const QString& text);
    void invokeCallback(QJSValue callback, const QJSValueList& args, const char* name);

    bool     m_showing{false};
    bool     m_savedAutoSendScan{false};
    uint64_t m_sessionGen{0};
    QJSValue m_onAccepted;
    QJSValue m_onDismissed;
};

} // namespace mod
