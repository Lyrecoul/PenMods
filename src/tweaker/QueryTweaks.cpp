// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "tweaker/QueryTweaks.h"
#include "tweaker/AiTranslation.h"

#include "common/Event.h"
#include "common/util/System.h"

#include <QQmlContext>

#include <QAbstractItemModel>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSaveFile>

namespace mod {

namespace {

// 查词历史墓碑文件。放在可变状态目录（/userdata/PenMods），不随 update 代际变化。
constexpr auto kHiddenHistoryFileName = "/history_hidden.json";
constexpr int  kHiddenHistoryLimit    = 4096;
// 与 QML 侧 rowKey() 保持一致：content + U+001F + srcLang + U+001F + dstLang。
constexpr ushort kHiddenHistorySeparator = 0x1F;

QString hiddenHistoryPath() { return util::getStateDirectory() + QLatin1String(kHiddenHistoryFileName); }

// 宿主模型的一个 role 可能是 QVariantMap，也可能是带 Q_PROPERTY 的实体对象，两种都要覆盖。
QString historyFieldFromVariant(const QVariant& data, const char* name) {
    if (!data.isValid()) {
        return {};
    }
    if (data.userType() == QMetaType::QVariantMap) {
        return data.toMap().value(QString::fromLatin1(name)).toString();
    }
    auto* object = data.value<QObject*>();
    if (nullptr == object) {
        return {};
    }
    return object->property(name).toString();
}

} // namespace

QueryTweaks::QueryTweaks() {

    mCfg = Config::getInstance().read(mClassName);

    mLowerResult = mCfg["lower_scan"];
    mTypeByHand  = mCfg["type_by_hand"];

    _loadHiddenHistory();

    connect(&Event::getInstance(), &Event::beforeUiInitialization, [this](QQuickView& view, QQmlContext* context) {
        context->setContextProperty("queryTweaks", this);
        context->setContextProperty("aiTranslation", &AiTranslation::getInstance());
    });
}

bool QueryTweaks::getLowerScan() { return mCfg["lower_scan"]; }

bool QueryTweaks::getTypeByHand() { return mCfg["type_by_hand"]; }

void QueryTweaks::setLowerScan(bool val) {
    if (mLowerResult != val) {
        mLowerResult       = val;
        mCfg["lower_scan"] = val;
        WRITE_CFG;
        emit lowerScanChanged();
    }
}

void QueryTweaks::setTypeByHand(bool val) {
    if (mTypeByHand != val) {
        mTypeByHand          = val;
        mCfg["type_by_hand"] = val;
        WRITE_CFG;
        emit typeByHandChanged();
    }
}

// ---------------------------------------------------------------------------
// 查词历史墓碑
// ---------------------------------------------------------------------------

int QueryTweaks::getHiddenHistoryCount() const { return mHiddenHistory.size(); }

int QueryTweaks::getHistoryHiddenRevision() const { return mHistoryRevision; }

QString QueryTweaks::_makeHistoryKey(const QString& content, const QString& srcLang, const QString& dstLang) {
    return content + QChar(kHiddenHistorySeparator) + srcLang + QChar(kHiddenHistorySeparator) + dstLang;
}

bool QueryTweaks::historyIsHidden(const QString& content, const QString& srcLang, const QString& dstLang) const {
    if (content.isEmpty()) {
        return false;
    }
    return mHiddenHistory.contains(_makeHistoryKey(content, srcLang, dstLang));
}

int QueryTweaks::hideHistoryKeys(const QStringList& keys) {
    int added = 0;
    for (const auto& key : keys) {
        if (key.isEmpty() || mHiddenHistory.contains(key)) {
            continue;
        }
        mHiddenHistory.insert(key);
        ++added;
    }

    if (0 == added) {
        return 0;
    }

    // 墓碑只会随着删除增长；超过上限时丢一部分（QSet 无序，这里只是防止文件无限膨胀）。
    while (kHiddenHistoryLimit < mHiddenHistory.size()) {
        mHiddenHistory.erase(mHiddenHistory.begin());
    }

    _saveHiddenHistory();
    ++mHistoryRevision;
    emit hiddenHistoryChanged();
    return added;
}

void QueryTweaks::clearHiddenHistory() {
    if (mHiddenHistory.isEmpty()) {
        return;
    }
    mHiddenHistory.clear();
    _saveHiddenHistory();
    ++mHistoryRevision;
    emit hiddenHistoryChanged();
}

QStringList QueryTweaks::historyVisibleKeys(QObject* model) const {
    QStringList result;

    auto* itemModel = qobject_cast<QAbstractItemModel*>(model);
    if (nullptr == itemModel) {
        spdlog::warn(
            "查词历史：宿主模型不是 QAbstractItemModel，无法枚举（{}）",
            nullptr == model ? "null" : model->metaObject()->className()
        );
        return result;
    }

    const auto roles = itemModel->roleNames();
    int        role  = -1;
    for (auto it = roles.constBegin(); it != roles.constEnd(); ++it) {
        if (QByteArrayLiteral("modelData") == it.value()) {
            role = it.key();
            break;
        }
    }
    if (role < 0 && 1 == roles.size()) {
        role = roles.constBegin().key();
    }
    if (role < 0) {
        role = Qt::DisplayRole;
    }

    const int rows = itemModel->rowCount();
    for (int row = 0; row < rows; ++row) {
        const QVariant data    = itemModel->data(itemModel->index(row, 0), role);
        const QString  content = historyFieldFromVariant(data, "content");
        if (content.isEmpty()) {
            continue;
        }
        const QString key = _makeHistoryKey(
            content,
            historyFieldFromVariant(data, "srcLang"),
            historyFieldFromVariant(data, "dstLang")
        );
        if (!mHiddenHistory.contains(key)) {
            result.append(key);
        }
    }

    return result;
}

void QueryTweaks::_loadHiddenHistory() {
    QFile file(hiddenHistoryPath());
    if (!file.exists()) {
        return;
    }
    if (!file.open(QIODevice::ReadOnly)) {
        spdlog::warn("查词历史墓碑文件打开失败: {}", hiddenHistoryPath().toStdString());
        return;
    }
    const auto bytes = file.readAll();
    file.close();

    const auto doc = QJsonDocument::fromJson(bytes);
    if (!doc.isObject()) {
        spdlog::warn("查词历史墓碑文件格式非法，已忽略: {}", hiddenHistoryPath().toStdString());
        return;
    }

    const auto keys = doc.object().value(QStringLiteral("keys")).toArray();
    for (const auto& value : keys) {
        const auto key = value.toString();
        if (!key.isEmpty()) {
            mHiddenHistory.insert(key);
        }
    }
    spdlog::info("查词历史墓碑已载入 {} 条", mHiddenHistory.size());
}

void QueryTweaks::_saveHiddenHistory() {
    QJsonObject root;
    root[QStringLiteral("version")] = 1;

    QJsonArray keys;
    for (const auto& key : mHiddenHistory) {
        keys.append(key);
    }
    root[QStringLiteral("keys")] = keys;

    QSaveFile file(hiddenHistoryPath());
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        spdlog::error("查词历史墓碑文件写入失败: {}", hiddenHistoryPath().toStdString());
        return;
    }
    file.write(QJsonDocument(root).toJson(QJsonDocument::Compact));
    if (!file.commit()) {
        spdlog::error("查词历史墓碑文件提交失败: {}", hiddenHistoryPath().toStdString());
    }
}

} // namespace mod

#if PL_BUILD_YDP02X
PEN_HOOK(
    uint64,
    _ZN14YResultManager11entryResultERK7QStringS2_S2_N12YEnumWrapper9PageIndexEib,
    uint64  self,
    QString what,
    uint64  a3,
    uint64  a4,
    uint64  a5,
    int     a6,
    bool    a7
) {
    auto& qt = mod::QueryTweaks::getInstance();
    qt.queryStarting();
    if (qt.getLowerScan()) {
        what = what.toLower();
    }
    what.replace(QRegularExpression(QStringLiteral(" {2,}")), QStringLiteral(" "));
    const auto result = origin(self, what, a3, a4, a5, a6, a7);
    qt.queryReturned();
    return result;
}
#endif
