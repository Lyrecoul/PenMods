#pragma once
#include "PluginInfo.h"
#include "common/service/Logger.h"
#include "common/service/Singleton.h"
#include <QLibrary>
#include <QList>
#include <QMap>
#include <QObject>
#include <QQmlEngine>

#include <atomic>

namespace mod {

// 定义在 PluginManager.cpp：每个插件一份 PluginHostAPI 及其字符串后备存储。
struct PluginHostApiData;

class PluginManager : public QObject, public Singleton<PluginManager>, private Logger {
    Q_OBJECT
public:
    explicit PluginManager();
    ~PluginManager();

    void                     scanAndLoadAll();
    Q_INVOKABLE bool         togglePlugin(QString pluginId, bool enable);
    Q_INVOKABLE bool         uninstallPlugin(QString pluginId);
    const QList<PluginInfo>& getPlugins() const { return m_plugins; }

    // 设置 QML 引擎（在 UI 初始化时调用）
    void        setEngine(QQmlEngine* engine);
    QQmlEngine* engine() const { return m_engine; }

    // 获取特定插件的 QML 入口路径
    QString getPluginMainQml(const QString& pluginId);

signals:
    void pluginsChanged();

private:
    const QString            m_defaultDir = "/userdisk/PenMods/plugins";
    QList<PluginInfo>        m_plugins;
    QMap<QString, QLibrary*> m_loadedLibraries;
    QQmlEngine*              m_engine   = nullptr;
    bool                     m_scanning = false;

    // 每个已加载插件一份宿主服务结构（含 id / 目录的字符串后备存储），卸载时释放。
    QMap<QString, PluginHostApiData*> m_hostApis;

    // 插件线程可以调用 toast，UI 就绪前一律丢弃，所以这个标记要跨线程读。
    std::atomic<bool> m_uiReady{false};

    bool parseMetadata(const QString& path, PluginInfo& info);
    bool loadSo(PluginInfo& info);
    void unloadSo(const QString& pluginId);
    void setPluginPersistence(const PluginInfo& info, bool enable);
    void attachEngineToLoadedPlugins();
    void initializePluginHookAPI(const QString& id, QLibrary* lib);
    void initializePluginHostAPI(const PluginInfo& info, QLibrary* lib);
    void initializePluginMediaAPI(const QString& id, QLibrary* lib);

    // PluginHostAPI::toast 的落地实现：插件线程可能直接调用，必须自己切回 UI 线程。
    static void pluginToastThunk(void* user, const char* text);

    friend class Singleton<PluginManager>;
};

} // namespace mod
