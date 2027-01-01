// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "Locker.h"

#include "common/Event.h"

#include <QCryptographicHash>
#include <QQmlContext>
#include <QRandomGenerator>

namespace mod {

namespace {
// 出厂默认密码。locker 配置里从来没有改过密码时留着的就是它，不能当成"用户已设置密码"。
constexpr const char* kFactoryPassword = "abcd";
constexpr const char* kHashPrefix      = "sha256$";

QString hashPassword(const QString& password, const QByteArray& saltHex) {
    QCryptographicHash hasher(QCryptographicHash::Sha256);
    hasher.addData(saltHex);
    hasher.addData(":", 1);
    hasher.addData(password.toUtf8());
    return QString::fromLatin1(kHashPrefix) + QString::fromLatin1(saltHex) + QLatin1Char('$')
         + QString::fromLatin1(hasher.result().toHex());
}

QString createSaltedHash(const QString& password) {
    const quint64    r0      = QRandomGenerator::system()->generate64();
    const quint64    r1      = QRandomGenerator::system()->generate64();
    QByteArray       rawSalt;
    rawSalt.append(reinterpret_cast<const char*>(&r0), sizeof(r0));
    rawSalt.append(reinterpret_cast<const char*>(&r1), sizeof(r1));
    return hashPassword(password, rawSalt.toHex());
}

bool isHashedPassword(const QString& stored) {
    if (!stored.startsWith(QLatin1String(kHashPrefix))) return false;
    const QStringList parts = stored.split(QLatin1Char('$'));
    return parts.size() == 3 && !parts[1].isEmpty() && parts[2].size() == 64;
}

bool constantTimeEquals(const QByteArray& a, const QByteArray& b) {
    if (a.size() != b.size()) return false;
    unsigned char diff = 0;
    for (int i = 0; i < a.size(); ++i) diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    return diff == 0;
}

bool verifySaltedHash(const QString& storedHash, const QString& candidate) {
    const QStringList parts = storedHash.split(QLatin1Char('$'));
    if (parts.size() != 3 || parts[0] != QLatin1String("sha256")) return false;
    const QByteArray expected = hashPassword(candidate, parts[1].toLatin1()).toLatin1();
    return constantTimeEquals(expected, storedHash.toLatin1());
}
} // namespace

Locker::Locker() {

    mCfg = Config::getInstance().read(mClassName);
    if (!mCfg.is_object()) mCfg = json::object();

    mEnabled = mCfg.value("enabled", false);

    const QString rawPassword =
        (mCfg.contains("password") && mCfg["password"].is_string())
            ? QString::fromStdString(mCfg["password"].get<std::string>())
            : QString();

    if (isHashedPassword(rawPassword)) {
        mPasswordHash = rawPassword;
        mPasswordSet  = mCfg.value("password_set", true);
    } else {
        // Legacy plaintext migration: preserve factory default as unset.
        const bool isFactory = rawPassword.isEmpty() || rawPassword == QLatin1String(kFactoryPassword);
        mPasswordSet         = mCfg.value("password_set", false) || !isFactory;
        if (!rawPassword.isEmpty()) {
            mPasswordHash        = createSaltedHash(rawPassword);
            mCfg["password"]     = mPasswordHash.toStdString();
            mCfg["password_set"] = mPasswordSet;
            WRITE_CFG;
        }
    }

    connect(&Event::getInstance(), &Event::beforeUiInitialization, [this](QQuickView& view, QQmlContext* context) {
        context->setContextProperty("locker", this);
    });
}

bool Locker::getEnabled() const { return mEnabled; }

// Never expose plaintext or hash to QML / plugins sharing the root context.
QString Locker::getPassword() const { return QString(); }

bool Locker::hasPassword() const { return mPasswordSet && !mPasswordHash.isEmpty(); }

bool Locker::verifyPassword(const QString& password) const {
    if (!hasPassword() || password.isEmpty()) return false;
    // 注意：任何日志里都不要出现 password 的内容。
    return verifySaltedHash(mPasswordHash, password);
}

bool Locker::getScene(const QString& val) const {
    if (!getEnabled()) return false;
    if (!mCfg.contains("scene") || !mCfg["scene"].is_object()) return false;
    return mCfg["scene"].value(val.toStdString(), false);
}

bool Locker::authorize(const QString& scene, const QString& password) const {
    return !getScene(scene) || verifyPassword(password);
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

    if (mPasswordHash.isEmpty() || !verifySaltedHash(mPasswordHash, val)) {
        mPasswordHash    = createSaltedHash(val);
        mCfg["password"] = mPasswordHash.toStdString();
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
    if (!mCfg.contains("scene") || !mCfg["scene"].is_object()) {
        mCfg["scene"] = json::object();
    }
    mCfg["scene"][scene.toStdString()] = val;
    WRITE_CFG;
}

} // namespace mod
