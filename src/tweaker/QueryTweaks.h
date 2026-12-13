// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include "mod/Config.h"

#include <QSet>
#include <QStringList>

namespace mod {

class QueryTweaks : public QObject, public Singleton<QueryTweaks> {
    Q_OBJECT

    Q_PROPERTY(bool lowerScan READ getLowerScan WRITE setLowerScan NOTIFY lowerScanChanged);
    Q_PROPERTY(bool typeByHand READ getTypeByHand WRITE setTypeByHand NOTIFY typeByHandChanged);

    // 单条和多选删除将隐藏记录存入可变状态目录，清空全部历史时清除隐藏记录。
    Q_PROPERTY(int hiddenHistoryCount READ getHiddenHistoryCount NOTIFY hiddenHistoryChanged)
    // 只用于给 QML 的隐藏状态绑定建立依赖，值本身没有含义。
    Q_PROPERTY(int historyHiddenRevision READ getHistoryHiddenRevision NOTIFY hiddenHistoryChanged)

public:
    bool getLowerScan();

    bool getTypeByHand();

    void setLowerScan(bool);

    void setTypeByHand(bool);

    int getHiddenHistoryCount() const;

    int getHistoryHiddenRevision() const;

    // 记录是否已被“删除”（隐藏）。字段与 QML 里 modelData 的 content/srcLang/dstLang 一致。
    Q_INVOKABLE bool historyIsHidden(const QString& content, const QString& srcLang, const QString& dstLang) const;

    // 批量隐藏。返回新增的条数，写入失败返回 -1。
    Q_INVOKABLE int hideHistoryKeys(const QStringList& keys);

    // 清空全部历史时调用，丢弃所有墓碑，避免以后同名记录被误隐藏。
    Q_INVOKABLE bool clearHiddenHistory();

    // “全选”的兜底枚举：宿主模型如果是 QAbstractItemModel，就按行读取 modelData 角色并返回
    // 未隐藏记录的 key。QML 侧优先用 historyManager.get(i) 枚举，这条路径只在宿主没有 get() 时生效。
    Q_INVOKABLE QStringList historyVisibleKeys(QObject* model) const;

signals:
    void queryStarting();
    void queryReturned();

    void lowerScanChanged();

    void typeByHandChanged();

    void hiddenHistoryChanged();

private:
    friend Singleton<QueryTweaks>;
    explicit QueryTweaks();

    static QString _makeHistoryKey(const QString& content, const QString& srcLang, const QString& dstLang);
    void           _loadHiddenHistory();
    bool           _saveHiddenHistory(const QSet<QString>& hidden);

    std::string mClassName = "query";
    json        mCfg;

    bool mLowerResult;
    bool mTypeByHand;

    QSet<QString> mHiddenHistory;
    int           mHistoryRevision = 0;
};

} // namespace mod
