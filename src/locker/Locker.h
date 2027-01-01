// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include "mod/Config.h"

namespace mod {

class Locker : public QObject, public Singleton<Locker> {
    Q_OBJECT

    Q_PROPERTY(QString password READ getPassword WRITE setPassword NOTIFY passwordChanged);
    Q_PROPERTY(bool enabled READ getEnabled WRITE setEnabled NOTIFY enabledChanged);

public:
    bool getEnabled() const;

    QString getPassword() const;

    void setEnabled(bool);

    Q_INVOKABLE void setPassword(const QString&);

    Q_INVOKABLE bool getScene(const QString&) const;

    Q_INVOKABLE void setScene(const QString&, bool);

    Q_INVOKABLE bool authorize(const QString& scene, const QString& password = {}) const;

    /**
     * 用户是否真的设置过密码。
     *
     * 出厂默认密码 "abcd" 不算"已设置"：插件锁不能让一个所有人都知道的默认值来保护。
     * 老配置没有 password_set 字段时，密码不是默认值就认为用户设置过（升级兼容）。
     */
    Q_INVOKABLE bool hasPassword() const;

    /** 校验密码（只在 C++ 里比较，不经过 QML，也不记录明文）。未设置密码时恒为 false。 */
    Q_INVOKABLE bool verifyPassword(const QString& password) const;

signals:

    void passwordChanged();

    void enabledChanged();

    void requestUnlock();

private:
    friend Singleton<Locker>;
    explicit Locker();

    std::string mClassName = "locker";
    json        mCfg;

    QString mPasswordHash;
    bool    mEnabled     = false;
    bool    mPasswordSet = false;
};

} // namespace mod
