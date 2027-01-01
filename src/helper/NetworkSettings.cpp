// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "helper/NetworkSettings.h"

#include "common/Event.h"

#include <QFile>
#include <QHostAddress>
#include <QJsonDocument>
#include <QNetworkInterface>
#include <QNetworkProxy>
#include <QQmlContext>
#include <QSaveFile>

namespace mod {

namespace {
// Keep saved passwords alongside the device's Wi-Fi configuration.
constexpr auto kWifiPasswordsPath = "/userdata/cfg/penmods-wifi.json";
} // namespace

NetworkSettings::NetworkSettings() {

    mCfg = Config::getInstance().read(mClassName);

    mProxyEnabled  = mCfg["proxy_enabled"];
    mProxyType     = mCfg["proxy_type"];
    mProxyHostName = QString::fromStdString(mCfg["proxy_hostname"]);
    mProxyPort     = mCfg["proxy_port"];
    mProxyUserName = QString::fromStdString(mCfg["proxy_username"]);
    mProxyPassword = QString::fromStdString(mCfg["proxy_password"]);

    QFile wifiPasswords(QString::fromLatin1(kWifiPasswordsPath));
    if (wifiPasswords.open(QIODevice::ReadOnly)) {
        mSavedWifiPasswords = QJsonDocument::fromJson(wifiPasswords.readAll()).object();
    }

    connect(this, &NetworkSettings::proxyEnabledChanged, this, &NetworkSettings::_refreshApplicationProxy);
    connect(this, &NetworkSettings::proxyTypeChanged, this, &NetworkSettings::_refreshApplicationProxy);
    connect(this, &NetworkSettings::proxyHostNameChanged, this, &NetworkSettings::_refreshApplicationProxy);
    connect(this, &NetworkSettings::proxyPortChanged, this, &NetworkSettings::_refreshApplicationProxy);
    connect(this, &NetworkSettings::proxyUserNameChanged, this, &NetworkSettings::_refreshApplicationProxy);
    connect(this, &NetworkSettings::proxyPasswordChanged, this, &NetworkSettings::_refreshApplicationProxy);

    _refreshApplicationProxy();

    connect(&Event::getInstance(), &Event::beforeUiInitialization, [this](QQuickView& view, QQmlContext* context) {
        context->setContextProperty("networkSettings", this);
    });
}

bool NetworkSettings::getProxyEnabled() const { return mProxyEnabled; }
void NetworkSettings::setProxyEnabled(bool enabled) {
    if (mProxyEnabled != enabled) {
        mProxyEnabled         = enabled;
        mCfg["proxy_enabled"] = enabled;
        WRITE_CFG;
        emit proxyEnabledChanged();
    }
}

NetworkSettings::Type NetworkSettings::getProxyType() const { return mProxyType; }
void                  NetworkSettings::setProxyType(Type type) {
    if (mProxyType != type) {
        mProxyType         = type;
        mCfg["proxy_type"] = type;
        WRITE_CFG;
        emit proxyTypeChanged();
    }
}

QString NetworkSettings::getProxyHostName() const { return mProxyHostName; }
void    NetworkSettings::setProxyHostName(const QString& hostName) {
    if (mProxyHostName != hostName) {
        mProxyHostName         = hostName;
        mCfg["proxy_hostname"] = hostName.toStdString();
        WRITE_CFG;
        emit proxyHostNameChanged();
    }
}

int  NetworkSettings::getProxyPort() const { return mProxyPort; }
void NetworkSettings::setProxyPort(int port) {
    if (mProxyPort != port) {
        mProxyPort         = port;
        mCfg["proxy_port"] = port;
        WRITE_CFG;
        emit proxyPortChanged();
    }
}

QString NetworkSettings::getProxyUserName() const { return mProxyUserName; }
void    NetworkSettings::setProxyUserName(const QString& userName) {
    if (mProxyUserName != userName) {
        mProxyUserName         = userName;
        mCfg["proxy_username"] = userName.toStdString();
        WRITE_CFG;
        emit proxyUserNameChanged();
    }
}

QString NetworkSettings::getProxyPassword() const { return mProxyPassword; }
void    NetworkSettings::setProxyPassword(const QString& password) {
    if (mProxyPassword != password) {
        mProxyPassword         = password;
        mCfg["proxy_password"] = password.toStdString();
        WRITE_CFG;
        emit proxyPasswordChanged();
    }
}

void NetworkSettings::_refreshApplicationProxy() {
    QNetworkProxy proxy;
    proxy.setType([this]() {
        if (!mProxyEnabled) {
            return QNetworkProxy::NoProxy;
        }
        switch (mProxyType) {
        case Socks5:
            return QNetworkProxy::Socks5Proxy;
        case HTTP:
            return QNetworkProxy::HttpProxy;
        default:
            return QNetworkProxy::NoProxy;
        }
    }());
    proxy.setHostName(mProxyHostName);
    proxy.setPort(mProxyPort);
    if (!mProxyUserName.isEmpty()) {
        proxy.setUser(mProxyUserName);
        proxy.setPassword(mProxyPassword);
    }
    QNetworkProxy::setApplicationProxy(proxy);
}

QString NetworkSettings::getLocalIpAddress() const {
    for (const QHostAddress& addr : QNetworkInterface::allAddresses()) {
        if (addr.protocol() == QAbstractSocket::IPv4Protocol && !addr.isLoopback()) {
            return addr.toString();
        }
    }
    return QStringLiteral("不可用");
}

QString NetworkSettings::getNetGateway() const {
    QFile route(QStringLiteral("/proc/net/route"));
    if (route.open(QIODevice::ReadOnly)) {
        const QList<QByteArray> lines = route.readAll().split('\n');
        for (int i = 1; i < lines.size(); ++i) {
            const QList<QByteArray> cols = lines[i].simplified().split(' ');
            if (cols.size() < 3 || cols[1] != "00000000") continue;
            bool          ok  = false;
            const quint32 raw = cols[2].toUInt(&ok, 16);
            if (!ok || raw == 0) continue;
            // /proc/net/route stores IPv4 gateway in host byte order on little-endian ARM64.
            const quint32 b0 = raw & 0xFFu;
            const quint32 b1 = (raw >> 8) & 0xFFu;
            const quint32 b2 = (raw >> 16) & 0xFFu;
            const quint32 b3 = (raw >> 24) & 0xFFu;
            return QStringLiteral("%1.%2.%3.%4").arg(b0).arg(b1).arg(b2).arg(b3);
        }
    }
    return QStringLiteral("不可用");
}

QString NetworkSettings::getDNS() const {
    QFile resolv(QStringLiteral("/etc/resolv.conf"));
    if (resolv.open(QIODevice::ReadOnly)) {
        QStringList servers;
        for (const QByteArray& rawLine : resolv.readAll().split('\n')) {
            const QByteArray line = rawLine.simplified();
            if (line.startsWith("nameserver ")) {
                const QByteArray rest = line.mid(11);
                const int        sp   = rest.indexOf(' ');
                const QByteArray ip   = sp >= 0 ? rest.left(sp) : rest;
                if (!ip.isEmpty()) servers.append(QString::fromLatin1(ip));
            }
        }
        if (!servers.isEmpty()) return servers.join(QLatin1Char('\n'));
    }
    return QStringLiteral("不可用");
}

QStringList NetworkSettings::savedWifiNetworks() const { return mSavedWifiPasswords.keys(); }

QString NetworkSettings::savedWifiPassword(const QString& ssid) const {
    return mSavedWifiPasswords.value(ssid).toString();
}

bool NetworkSettings::saveWifiPassword(const QString& ssid, const QString& password) {
    if (ssid.isEmpty() || password.isEmpty()) {
        return false;
    }
    if (savedWifiPassword(ssid) == password) {
        return true;
    }
    auto passwords = mSavedWifiPasswords;
    passwords.insert(ssid, password);
    return _writeWifiPasswords(passwords);
}

bool NetworkSettings::forgetWifiPassword(const QString& ssid) {
    if (!mSavedWifiPasswords.contains(ssid)) {
        return true;
    }
    auto passwords = mSavedWifiPasswords;
    passwords.remove(ssid);
    return _writeWifiPasswords(passwords);
}

bool NetworkSettings::_writeWifiPasswords(const QJsonObject& passwords) {
    QSaveFile  file(QString::fromLatin1(kWifiPasswordsPath));
    const auto data = QJsonDocument(passwords).toJson(QJsonDocument::Compact);
    if (!file.open(QIODevice::WriteOnly) || !file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner)
        || file.write(data) != data.size() || !file.commit()) {
        return false;
    }
    mSavedWifiPasswords = passwords;
    emit savedWifiNetworksChanged();
    return true;
}

} // namespace mod

PEN_HOOK(void*, _ZN12YWifiManager22internetConnectChangedEv, void* a1, void* a2, void* a3, void* a4, void* a5) {
    emit mod::NetworkSettings::getInstance().networkChanged();
    return origin(a1, a2, a3, a4, a5);
}
