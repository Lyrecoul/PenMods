// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonArray>
#include <QJsonObject>
#include <QRegularExpression>
#include <QStringList>
#include <QUrl>
#include <QVersionNumber>
#include <cmath>

namespace mod::updates {

inline bool validUrl(const QString& text) {
    const QUrl url(text, QUrl::StrictMode);
    return text.size() <= 2048 && url.isValid() && url.scheme() == "https" && !url.host().isEmpty()
        && url.userInfo().isEmpty() && !url.hasFragment();
}

// Zero identifies a historical package without a build number; -1 is invalid input.
inline int buildNumber(const QJsonObject& release) {
    const auto value = release.value("build");
    if (value.isUndefined()) return 0;
    if (!value.isDouble()) return -1;
    const double number = value.toDouble();
    return number >= 1 && number <= 2147483647 && std::floor(number) == number ? int(number) : -1;
}

inline QString versionString(const QJsonValue& value) {
    if (value.isString()) {
        static const QRegularExpression kVersionRe(QStringLiteral("^[0-9]{1,3}\\.[0-9]{1,3}\\.[0-9]{1,3}$"));
        const auto                      text = value.toString();
        return kVersionRe.match(text).hasMatch() ? text : QString();
    }
    const auto parts = value.toArray();
    if (parts.size() != 3) return {};
    QStringList result;
    for (const auto& part : parts) {
        if (!part.isDouble()) return {};
        const double n = part.toDouble(-1);
        if (n < 0 || n > 999 || std::floor(n) != n) return {};
        result.append(QString::number(int(n)));
    }
    return result.join('.');
}

// Numbered releases compare only their build numbers. Historical packages keep
// semantic ordering, with a numbered revision winning an equal display version.
inline int compare(const QString& a, int aBuild, const QString& b, int bBuild) {
    if (aBuild > 0 && bBuild > 0) return (aBuild > bBuild) - (aBuild < bBuild);
    const int semantic = QVersionNumber::compare(QVersionNumber::fromString(a), QVersionNumber::fromString(b));
    if (semantic != 0) return semantic;
    return (aBuild > bBuild) - (aBuild < bBuild);
}

inline bool newer(const QJsonObject& candidate, const QString& installedVersion, int installedBuild) {
    return compare(versionString(candidate.value("version")), buildNumber(candidate), installedVersion, installedBuild) > 0;
}
// Older launchers persist descriptors but omit build from status. Read only the
// selected immutable generation; never infer identity from a package's filename.
inline QJsonObject storedComponents(const QString& root, const QJsonObject& status, const QString& pointer) {
    const auto generation = status.value(pointer).toString();
    static const QRegularExpression kNonHexRe(QStringLiteral("[^0-9a-f]"));
    if (generation.isEmpty() || generation.contains(kNonHexRe)) return {};
    QFile manifest(QDir(root).filePath("generations/" + generation + "/manifest.json"));
    if (!manifest.open(QIODevice::ReadOnly) || manifest.size() > 1024 * 1024) return {};
    return QJsonDocument::fromJson(manifest.readAll()).object().value("components").toObject();
}

inline int storedBuild(const QJsonObject& item, const QJsonObject& stored) {
    if (item.contains("build")) return qMax(0, buildNumber(item));
    return qMax(0, buildNumber(stored.contains("build") ? stored : stored.value("descriptor").toObject()));
}

// Preserve an explicit intermediate-version path, selecting its newest build.
inline QJsonObject selectTarget(const QJsonArray& releases, const QString& currentVersion, int currentBuild) {
    QString requiredVersion;
    for (const auto& value : releases) {
        const auto release = value.toObject();
        const int build = buildNumber(release);
        if (versionString(release.value("version")) == currentVersion && (build == 0 || build == currentBuild)
            && release.contains("next")) {
            requiredVersion = versionString(release.value("next"));
            break;
        }
    }
    QJsonObject selected;
    for (const auto& value : releases) {
        const auto release = value.toObject();
        const auto version = versionString(release.value("version"));
        if (version.isEmpty() || buildNumber(release) < 0 || (!requiredVersion.isEmpty() && version != requiredVersion))
            continue;
        if (selected.isEmpty() || newer(release, versionString(selected.value("version")), buildNumber(selected)))
            selected = release;
    }
    return selected;
}

} // namespace mod::updates
