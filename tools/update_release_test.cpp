// SPDX-License-Identifier: GPL-3.0-only
#include "mod/UpdateRelease.h"
#include <QCoreApplication>
#include <QTemporaryDir>
#include <cstdlib>
#include <iostream>

using namespace mod::updates;

static void require(bool condition, const char* message) {
    if (!condition) {
        std::cerr << message << '\n';
        std::exit(1);
    }
}

static QJsonObject release(const QString& version, int build = 0) {
    QJsonObject value{{"version", version}};
    if (build) value.insert("build", build);
    return value;
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    require(newer(release("2.7.6", 2), "2.7.6", 1), "same-version revision must update");
    require(!newer(release("2.7.6", 2), "2.7.6", 2), "confirmed build must not repeat");
    require(!newer(release("9.0.0", 1), "2.7.6", 2), "display version cannot override a numbered release");
    require(newer(release("2.7.5", 3), "2.7.6", 2), "build is authoritative even across display versions");
    require(newer(release("2.7.6", 1), "2.7.6", 0), "numbered revision must replace historical same version");
    require(!newer(release("2.7.6"), "2.7.6", 1), "historical same version must not replace a numbered build");
    require(newer(release("2.8.0"), "2.7.6", 1), "historical catalogs retain semantic ordering");
    require(newer(release("2.10.0"), "2.9.9", 0), "legacy semantic comparison must not concatenate digits");

    QJsonArray revisions{release("2.7.6", 3), release("2.7.6", 1), release("2.7.6", 2)};
    require(buildNumber(selectTarget(revisions, "2.7.6", 1)) == 3, "catalog order must not select an older revision");
    require(buildNumber(selectTarget(revisions, "2.7.5", 0)) == 3, "unknown historical build must find the latest revision");
    require(buildNumber(selectTarget(revisions, "2.7.6", 9)) == 3
                && !newer(selectTarget(revisions, "2.7.6", 9), "2.7.6", 9), "future local builds must not downgrade");
    auto intermediate = release("2.7.5", 1);
    intermediate.insert("next", QJsonArray{2, 7, 6});
    revisions.append(intermediate);
    revisions.append(release("3.0.0", 4));
    require(buildNumber(selectTarget(revisions, "2.7.5", 1)) == 3, "next path must select its newest build only");
    auto legacy = release("2.7.5");
    legacy.insert("next", QJsonArray{2, 7, 6});
    require(buildNumber(selectTarget(QJsonArray{legacy, release("2.7.6", 3), release("3.0.0", 4)}, "2.7.5", 1)) == 3,
            "legacy next paths must remain effective");
    require(selectTarget(QJsonArray{intermediate}, "2.7.5", 1).isEmpty(), "missing intermediate release must reject target");
    for (const auto& invalid : QJsonArray{0, -1, true, "2", QJsonValue::Null, 1.5, 2147483648.0})
        require(buildNumber(QJsonObject{{"build", invalid}}) < 0, "invalid build must be rejected");
    require(buildNumber(release("2.7.6", 2147483647)) == 2147483647, "largest build must roundtrip exactly");

    QTemporaryDir root;
    require(root.isValid(), "temporary store unavailable");
    require(QDir(root.path()).mkpath("generations/abc"), "cannot create generation");
    QJsonObject stored{{"descriptor", release("2.7.6", 7)}};
    QFile manifest(root.filePath("generations/abc/manifest.json"));
    require(manifest.open(QIODevice::WriteOnly), "cannot write generation");
    manifest.write(QJsonDocument(QJsonObject{{"components", QJsonObject{{"core", stored}}}}).toJson());
    manifest.close();
    auto metadata = storedComponents(root.path(), QJsonObject{{"pending", "abc"}}, "pending");
    require(storedBuild({}, metadata.value("core").toObject()) == 7, "old launcher pending build must survive refresh");
    require(storedBuild(QJsonObject{{"build", 8}}, stored) == 8, "modern status build must take precedence");
    require(storedBuild(QJsonObject{{"build", 0}}, stored) == 0, "unknown imported baseline must stay unknown");
    require(storedBuild({}, {}) == 0, "historical metadata must remain readable");
    require(storedComponents(root.path(), QJsonObject{{"active", "../abc"}}, "active").isEmpty(), "invalid generation path accepted");
    std::cout << "PASS release ordering, same-version updates, next paths, invalid builds and legacy launcher identity\n";
}
