#pragma once
#include "PluginInfo.h"
#include "common/service/Logger.h"
#include "common/service/Singleton.h"
#include <QLibrary>
#include <QList>
#include <QMap>
#include <QObject>
#include <QQmlEngine>
#include <QSet>

namespace mod {

class PluginManager : public QObject, public Singleton<PluginManager>, private Logger {
    Q_OBJECT
public:
    // ---- 「单个插件锁」接口返回码（QML 按数值判断，数字不要改）----
    enum PluginLockCode {
        PluginLockOk            = 0, // 成功
        PluginLockWrongPassword = 1, // 密码错误
        PluginLockNoPassword    = 2, // 用户还没有在 设置-安全 里设置过密码
        PluginLockNotFound      = 3, // 插件不存在
        PluginLockIoError       = 4, // 标记文件读写失败
    };

    // ---- pluginOpenState() 的返回值（QML 按数值判断）----
    enum PluginOpenState {
        PluginOpenReady         = 0, // 可以直接打开
        PluginOpenNeedsPassword = 1, // 已上锁，需要输入密码
        PluginOpenNoPassword    = 2, // 已上锁但还没设置密码
        PluginOpenNotFound      = 3, // 插件不存在
    };

    explicit PluginManager();
    ~PluginManager();

    void                     scanAndLoadAll();
    Q_INVOKABLE bool         togglePlugin(QString pluginId, bool enable);
    Q_INVOKABLE bool         uninstallPlugin(QString pluginId);
    const QList<PluginInfo>& getPlugins() const { return m_plugins; }

    // ------------------------------------------------------------------
    // 单个插件锁
    // 锁标记是插件目录下的 .locked 文件（与 .disabled 同级同风格），没有该文件 = 未上锁。
    // 密码始终在 C++ 里与 locker.password 比对，不经过 QML，也不写日志。
    // ------------------------------------------------------------------
    // 上锁/解锁。上锁与解锁都必须通过密码校验（防止他人直接解除或抢先锁死）。
    // 例外：用户尚未设置密码而插件却带着 .locked 标记（旧数据/手工创建）时，允许直接解锁，
    // 否则插件会永久不可用；这种情况下锁本来也保护不了任何东西。
    Q_INVOKABLE int  setPluginLocked(const QString& pluginId, bool locked, const QString& password = QString());
    Q_INVOKABLE bool isPluginLocked(const QString& pluginId) const;
    // 打开前的状态判定（0/1/2/3 见 PluginOpenState）
    Q_INVOKABLE int  pluginOpenState(const QString& pluginId) const;
    // 打开前校验密码；通过后在本次运行内记住该插件已解锁（回退页面时由 relockPlugin() 撤销）
    Q_INVOKABLE int  verifyPluginPassword(const QString& pluginId, const QString& password);
    Q_INVOKABLE void relockPlugin(const QString& pluginId);
    Q_INVOKABLE bool isPluginUnlocked(const QString& pluginId) const;
    // 是否在 设置-安全 里主动设置过密码（出厂默认 "abcd" 不算）
    Q_INVOKABLE bool hasLockerPassword() const;

    // 设置 QML 引擎（在 UI 初始化时调用）
    void        setEngine(QQmlEngine* engine);
    QQmlEngine* engine() const { return m_engine; }

    // 获取特定插件的 QML 入口 URL（file:// 形式，YDynamicPageStack 需要的格式）。
    // 已上锁且本次运行尚未通过密码校验时返回空串：入口不下发给 QML，
    // 打开动作必须走 verifyPluginPassword()。
    Q_INVOKABLE QString getPluginMainQml(const QString& pluginId);

signals:
    void pluginsChanged();

private:
    const QString            m_defaultDir = "/userdisk/PenMods/plugins";
    QList<PluginInfo>        m_plugins;
    QMap<QString, QLibrary*> m_loadedLibraries;
    QSet<QString>            m_unlockedPlugins; // 本次运行内已通过密码校验的插件
    QQmlEngine*              m_engine   = nullptr;
    bool                     m_scanning = false;

    PluginInfo*       findPlugin(const QString& pluginId);
    const PluginInfo* findPlugin(const QString& pluginId) const;
    static QString    lockedFlagPath(const PluginInfo& info);

    bool parseMetadata(const QString& path, PluginInfo& info);
    bool loadSo(PluginInfo& info);
    void unloadSo(const QString& pluginId);
    void setPluginPersistence(const PluginInfo& info, bool enable);
    void attachEngineToLoadedPlugins();
    void initializePluginHookAPI(const QString& id, QLibrary* lib);
    void initializePluginMediaAPI(const QString& id, QLibrary* lib);

    friend class Singleton<PluginManager>;
};

} // namespace mod
