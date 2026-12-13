#pragma once

#include "PluginManager.h"
#include "common/service/Singleton.h"
#include <QJSEngine>
#include <QObject>
#include <QQmlEngine>

namespace mod {

/**
 * @brief 为 QML 提供插件管理功能的包装类
 */
class QmlPluginWrapper : public QObject, public Singleton<QmlPluginWrapper> {
    Q_OBJECT
    QML_SINGLETON
    QML_NAMED_ELEMENT(PluginManager)

public:
    explicit QmlPluginWrapper(QObject* parent = nullptr);

    Q_INVOKABLE int         getPluginCount();
    Q_INVOKABLE QJsonObject getPluginInfo(int index);
    Q_INVOKABLE bool        setPluginEnabled(const QString& pluginName, bool enabled);
    Q_INVOKABLE void        uninstallPlugin(const QString& pluginName);
    Q_INVOKABLE void        requestPluginList();

    // ---- 单个插件锁（返回码见 PluginManager::PluginLockCode / PluginOpenState）----
    Q_INVOKABLE bool    hasLockerPassword() const;
    Q_INVOKABLE bool    isPluginLocked(const QString& pluginName) const;
    Q_INVOKABLE int     pluginOpenState(const QString& pluginName) const;
    Q_INVOKABLE int     verifyPluginPassword(const QString& pluginName, const QString& password);
    Q_INVOKABLE int     setPluginLocked(const QString& pluginName, bool locked, const QString& password);
    Q_INVOKABLE void    relockPlugin(const QString& pluginName);
    Q_INVOKABLE QString getPluginMainQml(const QString& pluginName);

signals:
    void pluginListUpdated();
    void pluginStateChanged(const QString& pluginName, bool newState);

private slots:
    void onPluginsChanged();

private:
    PluginManager* m_pluginManager;
    QString        resolvePluginId(const QString& idOrName) const;
    friend class Singleton<QmlPluginWrapper>;
};

} // namespace mod
