// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "Locker.h"

#include "common/Event.h"

#include <QQmlContext>

namespace mod {

namespace {
// 出厂默认密码。locker 配置里从来没有改过密码时留着的就是它，不能当成"用户已设置密码"。
constexpr const char* kFactoryPassword = "abcd";
} // namespace

Locker::Locker() {

    mCfg = Config::getInstance().read(mClassName);

    mEnabled  = mCfg["enabled"];
    mPassword = QString::fromStdString(mCfg["password"]);

    // password_set 是后加的字段：老配置没有它时用"密码是否还是出厂默认值"回退判断，
    // 这样已经设置过密码的用户升级后不会被要求重新设置。
    mPasswordSet =
        mCfg.value("password_set", false)
        || (!mPassword.isEmpty() && mPassword != QString::fromLatin1(kFactoryPassword));

    connect(&Event::getInstance(), &Event::beforeUiInitialization, [this](QQuickView& view, QQmlContext* context) {
        context->setContextProperty("locker", this);
    });
}

bool Locker::getEnabled() const { return mEnabled; }

QString Locker::getPassword() const { return mPassword; }

bool Locker::hasPassword() const { return mPasswordSet && !mPassword.isEmpty(); }

bool Locker::verifyPassword(const QString& password) const {
    if (!hasPassword()) return false;
    // 注意：任何日志里都不要出现 password 的内容。
    return password == mPassword;
}

bool Locker::getScene(const QString& val) const {
    return getEnabled() && mCfg["scene"].value(val.toStdString(), false);
}

bool Locker::authorize(const QString& scene, const QString& password) const {
    return !getScene(scene) || password == mPassword;
}

void Locker::setEnabled(bool val) {
    if (mEnabled != val) {
        mEnabled        = val;
        mCfg["enabled"] = val;
        WRITE_CFG;
        emit enabledChanged();
    }
}

void Locker::setPassword(const QString& val) {
    // 空密码没有意义，还会让 hasPassword() 的判定变成"有密码但密码为空"，直接忽略。
    if (val.isEmpty()) return;

    bool changed = false;

    if (mPassword != val) {
        mPassword        = val;
        mCfg["password"] = val.toStdString();
        changed          = true;
    }

    // 即使用户设置的密码与当前值相同，也要记下"这是主动设置过的密码"。
    if (!mPasswordSet) {
        mPasswordSet         = true;
        mCfg["password_set"] = true;
        changed              = true;
    }

    if (changed) {
        WRITE_CFG;
        emit passwordChanged();
    }
}

void Locker::setScene(const QString& scene, bool val) {
    mCfg["scene"][scene.toStdString()] = val;
    WRITE_CFG;
}

} // namespace mod
