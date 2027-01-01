// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "Updater.h"
#include "UpdateRelease.h"

#include "base/YPointer.h"

#include "common/Event.h"
#include "common/Utils.h"
#include "common/util/System.h"
#include "mod/Config.h"
#include "mod/UpdateCenter.h"
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QTimer>
#include <QJsonDocument>
#include <QUrl>

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QJsonObject>
#include <QQmlContext>
#include <QSaveFile>
#include <tuple>

#define UH_TEMP_PATH "/tmp/modupdate/"

#if PL_BUILD_YDP02X
#define UH_MAIN_URL "https://cdn.jsdelivr.net/gh/lyrecoul/penmods-ota@main/updates.json"
#else
#define UH_MAIN_URL ""
#endif

namespace mod {

Updater::Updater() : Logger("Updater") {
    connect(&Event::getInstance(), &Event::uiCompleted, this, &Updater::onUiCompleted);
    connect(&Event::getInstance(), &Event::beforeUiInitialization, [this](QQuickView& view, QQmlContext* context) {
        context->setContextProperty("updater", this);
    });
}

QString Version::toString() const {
    return QString("%1.%2.%3").arg(QString::number(mMajor), QString::number(mMinor), QString::number(mRevision));
}

uint32 Version::toNumber() const { return mMajor * 100 + mMinor * 10 + mRevision; }

bool Version::operator==(const Version b) const {
    return mMajor == b.mMajor && mMinor == b.mMinor && mRevision == b.mRevision;
}

bool Version::operator>(const Version b) const {
    return std::tie(mMajor, mMinor, mRevision) > std::tie(b.mMajor, b.mMinor, b.mRevision);
}

bool Version::operator<(const Version b) const { return b > *this; }

QString Updater::_cachePath() const { return QDir(util::getStateDirectory()).filePath("ota-manifest.json"); }

bool Updater::_restoreManifest() { return !mCachedManifest.isEmpty() && _parseManifest(mCachedManifest); }

bool Updater::_loadManifestCache() {
    QFile file(_cachePath());
    if (!file.open(QIODevice::ReadOnly) || file.size() > 2 * 1024 * 1024) return false;
    try {
        const auto cache = json::parse(file.readAll().toStdString());
        if (cache.at("source").get<std::string>() != manifestUrl().toStdString()) return false;
        const auto data = QByteArray::fromStdString(cache.at("manifest").dump());
        const auto time = QDateTime::fromSecsSinceEpoch(cache.at("saved_at").get<qint64>()).toLocalTime();
        if (data.size() > 1024 * 1024 || !_parseManifest(data)) return false;
        mCachedManifest  = data;
        mCacheTime       = time.toString("yyyy-MM-dd HH:mm");
        mCacheFetchedAt  = time;
        mSourceConnected = false;
        mSourceStatus    = "使用已缓存的更新清单";
        emit sourceStatusChanged();
        emit manifestReady(data);
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

void Updater::_saveManifestCache(const QByteArray& data) {
    mCachedManifest = data;
    const auto now  = QDateTime::currentDateTime();
    mCacheTime      = now.toString("yyyy-MM-dd HH:mm");
    mCacheFetchedAt = now;
    try {
        const json cache = {
            {"source",   manifestUrl().toStdString()    },
            {"saved_at", now.toSecsSinceEpoch()         },
            {"manifest", json::parse(data.toStdString())}
        };
        const auto bytes = QByteArray::fromStdString(cache.dump());
        QSaveFile  file(_cachePath());
        if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit())
            warn("Cannot persist OTA manifest cache; keeping the in-memory copy");
    } catch (const std::exception& e) {
        warn("Failed to serialize OTA manifest cache: {}", e.what());
    }
    emit manifestReady(data);
}

void Updater::ensureChecked() {
    if (mBusy || hasManifest() || mCheckCancelled) return;
    if (!mCacheAttempted) {
        mCacheAttempted = true;
        if (_loadManifestCache()) return;
    }
    check();
}

void Updater::cancelCheck() {
    if (!mBusy) return;
    ++mRequestSeq;
    mCandidates.clear();
    if (mReply) {
        auto* reply = mReply.data();
        mReply.clear();
        disconnect(reply, nullptr, this, nullptr);
        reply->abort();
        reply->deleteLater();
    }
    const bool restored = _restoreManifest();
    mCheckCancelled     = !restored;
    mSourceConnected    = false;
    mSourceStatus       = restored ? "检测已取消，保留缓存清单" : "检测已取消";
    _finishRequest(restored ? mInfo.mOtaStatus : LATEST_VERSION);
}

void Updater::check() {
    if (mBusy) return;
    auto power = PEN_CALL(uint32, "_ZN15YBatteryManager5powerEv", void*)(YPointer<YBatteryManager>::getInstance());
    if (power < 10) {
        _setOtaStatus(ERROR_LOW_BATTERY);
        return;
    }
    _cleanupTemp();
    ++mRequestSeq;
    mCheckCancelled = false;
    mBusy           = true;
    mPreferredProxy.clear();
    mCandidates = _sources(QStringLiteral(UH_MAIN_URL));
    if (!manifestUrl().isEmpty()) mCandidates.prepend(manifestUrl());
    mCandidates.removeDuplicates();
    _setOtaStatus(CHECKING);
    _requestNext();
}

bool Updater::_parseManifest(const QByteArray& data) {
    QJsonParseError parseError;
    const auto      document = QJsonDocument::fromJson(data, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        error("An error occurred while parsing the version information.");
        return false;
    }
    return _parseManifestObject(document.object());
}

bool Updater::_parseManifestObject(const QJsonObject& manifest) {
    try {
        static const QRegularExpression kMd5Re(QStringLiteral("^[0-9a-fA-F]{32}$"));
        if (manifest.value("status").toInt() != 200) throw std::runtime_error("Invalid manifest");
        const auto releases = manifest.value("versions").toArray();
        if (releases.isEmpty()) throw std::runtime_error("Empty version list");
        for (const auto& value : releases) {
            const auto entry = value.toObject();
            if (updates::versionString(entry.value("version")).isEmpty()
                || (entry.contains("next") && updates::versionString(entry.value("next")).isEmpty())
                || updates::buildNumber(entry) < 0)
                throw std::runtime_error("Invalid release version or build");
            const double size = entry.value("size").toDouble(-1);
            if (size <= 0 || size > 256 * 1024 * 1024 || std::floor(size) != size || !entry.value("note").isString()
                || !updates::validUrl(entry.value("download").toString())
                || !kMd5Re.match(entry.value("md5").toString()).hasMatch())
                throw std::runtime_error("Invalid update metadata");
        }
        const auto target = updates::selectTarget(releases, mSelfVersion.toString(), UPDATE_BUILD);
        if (target.isEmpty()) throw std::runtime_error("Missing target release");
        mLatestObject = json::parse(QJsonDocument(target).toJson(QJsonDocument::Compact).toStdString());
        _setLatestVersion(updates::versionString(target.value("version")));
        if (updates::newer(target, mSelfVersion.toString(), UPDATE_BUILD)) {
            const qint64 bytes = qint64(target.value("size").toDouble());
            _setUpdateNote(target.value("note").toString());
            _setUpdatePackSize(double(bytes) / 1024.0 / 1024.0);
            info("New release({}, build {}) found!", mInfo.mLatestStr.toStdString(), updates::buildNumber(target));
            _setOtaStatus(HAS_NEW_VERSION);
        } else {
            info("Already the latest release.");
            _setOtaStatus(LATEST_VERSION);
        }
    } catch (const std::exception& e) {
        error("An error occurred while parsing the version information.");
        error(e.what());
        return false;
    }
    return true;
}

Updater::UpdateInfo& Updater::getInfo() { return mInfo; }

void Updater::download() { UpdateCenter::getInstance().downloadComponent("core"); }

namespace {
const QStringList& otaProxies() {
    static const QStringList proxies =
        {"https://gh-proxy.com/", "https://ghproxy.net/", "https://gh-proxy.org/", "https://githubproxy.cc/"};
    return proxies;
}
} // namespace

QString Updater::manifestUrl() const {
    return QString::fromStdString(Config::getInstance().read("updater").value("manifest_url", ""));
}

QString Updater::githubProxy() const {
    return QString::fromStdString(Config::getInstance().read("updater").value("github_proxy", ""));
}

bool Updater::saveSources(QString manifest, QString proxy) {
    if (mBusy || UpdateCenter::getInstance().busy()) return false;
    manifest = manifest.trimmed();
    proxy    = proxy.trimmed();
    if ((!manifest.isEmpty() && !updates::validUrl(manifest))
        || (!proxy.isEmpty() && (!updates::validUrl(proxy) || QUrl(proxy).hasQuery())))
        return false;
    if (!proxy.isEmpty() && !proxy.endsWith('/')) proxy += '/';
    const bool sourceChanged = manifest != manifestUrl();
    auto       config        = Config::getInstance().read("updater");
    config["manifest_url"]   = manifest.toStdString();
    config["github_proxy"]   = proxy.toStdString();
    if (!Config::getInstance().write("updater", std::move(config))) return false;
    mPreferredProxy.clear();
    if (sourceChanged) {
        mCachedManifest.clear();
        mCacheTime.clear();
        mCacheFetchedAt = {};
        mCacheAttempted = false;
        mLatestObject   = json();
    }
    mCheckCancelled  = false;
    mSourceConnected = false;
    mSourceStatus.clear();
    emit settingsChanged();
    emit sourceStatusChanged();
    return true;
}

QStringList Updater::_sources(const QString& original) const {
    QString       github = original;
    const QString cdn    = "https://cdn.jsdelivr.net/gh/";
    if (original.startsWith(cdn)) {
        const auto path  = original.mid(cdn.size());
        const int  at    = path.indexOf('@');
        const int  slash = path.indexOf('/', at);
        if (at > 0 && slash > at)
            github = "https://raw.githubusercontent.com/" + path.left(at) + "/" + path.mid(at + 1, slash - at - 1)
                   + path.mid(slash);
    }
    QStringList result;
    const QUrl  url(github);
    if (url.host() == "raw.githubusercontent.com" || url.host() == "github.com") {
        QStringList proxies = otaProxies();
        if (!githubProxy().isEmpty()) proxies.prepend(githubProxy());
        if (!mPreferredProxy.isEmpty()) proxies.prepend(mPreferredProxy);
        for (const auto& proxy : proxies) result.append(proxy + github);
        result.append(github);
    }
    result.append(original);
    result.removeDuplicates();
    return result;
}

void Updater::_finishRequest(UpdateStatus status) {
    mBusy = false;
    _setOtaStatus(status);
    emit sourceStatusChanged();
}

void Updater::_requestNext() {
    if (!mBusy) return;
    const auto sequence = mRequestSeq;
    mSourceConnected    = false;
    if (mCandidates.isEmpty()) {
        mSourceStatus       = "所有更新源均失败，请检查网络或设置自定义源";
        const bool restored = _restoreManifest();
        _finishRequest(restored ? mInfo.mOtaStatus : ERROR_NO_CONNECTION);
        return;
    }
    const QString address = mCandidates.takeFirst();
    mSourceStatus         = QString("正在检查：%1（剩余 %2）").arg(QUrl(address).host()).arg(mCandidates.size());
    emit sourceStatusChanged();
    info("OTA trying host {}", QUrl(address).host().toStdString());
    // Construct the network backend only after QCoreApplication exists.
    if (!mNetwork) mNetwork = new QNetworkAccessManager(this);
    QNetworkRequest request{QUrl(address)};
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    auto* reply = mNetwork->get(request);
    mReply      = reply;
    reply->setReadBufferSize(64 * 1024);
    auto* idle = new QTimer(reply);
    idle->setSingleShot(true);
    idle->setInterval(15000);
    connect(idle, &QTimer::timeout, reply, &QNetworkReply::abort);
    idle->start();
    QTimer::singleShot(20000, reply, &QNetworkReply::abort);
    constexpr qint64 kManifestLimit = 1024 * 1024;
    auto             buffer         = std::make_shared<QByteArray>();
    auto             oversize       = std::make_shared<bool>(false);
    auto             consume        = [reply, buffer, oversize, idle]() {
        const auto bytes = reply->readAll();
        if (!bytes.isEmpty()) idle->start();
        if (*oversize || buffer->size() + bytes.size() > kManifestLimit) {
            *oversize = true;
            reply->abort();
            return;
        }
        buffer->append(bytes);
    };
    connect(reply, &QNetworkReply::readyRead, this, consume);
    connect(reply, &QNetworkReply::finished, this, [this, reply, buffer, oversize, consume, address, sequence]() {
        if (sequence != mRequestSeq || !mBusy) {
            reply->deleteLater();
            return;
        }
        mReply.clear();
        consume();
        bool ok = !*oversize && reply->error() == QNetworkReply::NoError
               && reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 200;
        reply->deleteLater();
        if (ok) {
            QJsonParseError parseError;
            const auto      doc = QJsonDocument::fromJson(*buffer, &parseError);
            ok                  = (parseError.error == QJsonParseError::NoError && doc.isObject())
                               && _parseManifestObject(doc.object());
            if (ok) _saveManifestCache(*buffer);
        }
        if (ok) {
            for (const auto& proxy : otaProxies())
                if (address.startsWith(proxy)) mPreferredProxy = proxy;
            mSourceConnected = true;
            mSourceStatus    = QUrl(address).host();
            _finishRequest(mInfo.mOtaStatus);
        } else {
            QTimer::singleShot(0, this, [this, sequence]() {
                if (sequence == mRequestSeq && mBusy) _requestNext();
            });
        }
    });
}

void Updater::install() { UpdateCenter::getInstance().restartNow(); }

void Updater::onUiCompleted() {

    _cleanupTemp();

    _setCurrentVersion(mSelfVersion.toString());
}

void Updater::_cleanupTemp() {
    QDir(UH_TEMP_PATH).mkpath(".");
    QFile::remove(QStringLiteral(UH_TEMP_PATH "version_list.temp"));
}

void Updater::_setCurrentVersion(QString verstr) {
    mInfo.mCurrentStr = std::move(verstr);
    if (auto* mgr = YPointer<YUpdateManager>::getInstance()) {
        PEN_CALL(void*, "_ZN14YUpdateManager23onCurrentVersionChangedEv", void*)(mgr);
    }
}

void Updater::_setLatestVersion(QString latest) {
    mInfo.mLatestStr = std::move(latest);
    if (auto* mgr = YPointer<YUpdateManager>::getInstance()) {
        PEN_CALL(void*, "_ZN14YUpdateManager22onTargetVersionChangedEv", void*)(mgr);
    }
}

void Updater::_setUpdateNote(QString note) {
    mInfo.mUpdateNote = std::move(note);
    if (auto* mgr = YPointer<YUpdateManager>::getInstance()) {
        PEN_CALL(void*, "_ZN14YUpdateManager19onUpdateNoteChangedEv", void*)(mgr);
    }
}

void Updater::_setUpdatePackSize(double size) {
    mInfo.mPackageSize = size;
    if (auto* mgr = YPointer<YUpdateManager>::getInstance()) {
        *(double*)(*((uint64*)mgr + 2) + 64LL) = dec(size, 1);
        PEN_CALL(void*, "_ZN14YUpdateManager20updateImgSizeChangedEv", void*)(mgr);
    }
}

void Updater::_setOtaStatus(UpdateStatus stat) {
    mInfo.mOtaStatus = stat;
    if (auto* mgr = YPointer<YUpdateManager>::getInstance()) {
        PEN_CALL(void*, "_ZN14YUpdateManager18onOtaStatusChangedEv", void*)(mgr);
    }
}

void Updater::_setDownloadProgress(int prog) {
    mInfo.mDownloadProgress = qBound(0, prog, 100);
    // The native getters are adjacent 12-byte functions; inline hooks would overlap.
    if (auto* mgr = YPointer<YUpdateManager>::getInstance()) {
        auto* state                          = *reinterpret_cast<char**>(reinterpret_cast<char*>(mgr) + 16);
        *reinterpret_cast<int*>(state + 104) = static_cast<int>(mInfo.mDownloadProgress);
        PEN_CALL(void*, "_ZN14YUpdateManager25onDownloadProgressChangedEv", void*)(mgr);
    }
}

void Updater::_setInstallProgress(int prog) {
    mInfo.mInstallProgress = prog;
    if (auto* mgr = YPointer<YUpdateManager>::getInstance()) {
        auto* state                          = *reinterpret_cast<char**>(reinterpret_cast<char*>(mgr) + 16);
        *reinterpret_cast<int*>(state + 100) = prog;
        PEN_CALL(void*, "_ZN14YUpdateManager24onInstallProgressChangedEv", void*)(mgr);
    }
}

} // namespace mod

PEN_HOOK(QString, _ZN14YUpdateManager14currentVersionEv, uint64 self, void* a2) {
    return mod::Updater::getInstance().getInfo().mCurrentStr;
}

PEN_HOOK(QString, _ZN14YUpdateManager13targetVersionEv, uint64 self, void* a2) {
    return mod::Updater::getInstance().getInfo().mLatestStr;
}

PEN_HOOK(UpdateStatus, _ZN14YUpdateManager9otaStatusEv, uint64) {
    return mod::Updater::getInstance().getInfo().mOtaStatus;
}

PEN_HOOK(QString, _ZN14YUpdateManager10updateNoteEv, uint64 self, void* a2, void* a3) {
    return mod::Updater::getInstance().getInfo().mUpdateNote;
}

// Disabled Functions;

PEN_HOOK(void, _ZN14YUpdateManager7installEv, uint64 self) {}

PEN_HOOK(void, _ZN14YUpdateManager13downloadStartEv, uint64 self) {}

PEN_HOOK(void, _ZN14YUpdateManager13downloadPauseEv, uint64 self) {}

PEN_HOOK(void, _ZN14YUpdateManager14downloadResumeEv, uint64 self) {}

PEN_HOOK(bool, _ZN21YUpdateManagerPrivate25checkOtaOperateThreadFuncEv, uint64 self) { return false; }

PEN_HOOK(bool, _ZN21YUpdateManagerPrivate32checkInstallOtaOperateThreadFuncEv, uint64 self) { return false; }

PEN_HOOK(uint64, _ZN21YUpdateManagerPrivate15checkOtaInstallEv, uint64 self) { return 0; }

PEN_HOOK(void, _ZN21YUpdateManagerPrivate14checkOtaUpdateEv, uint64 self) {}

PEN_HOOK(void, _ZN21YUpdateManagerPrivate19onPowerStatusChangeEiRK7QString, void* self, void* a2, void* a3) {}
