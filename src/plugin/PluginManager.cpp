#include "PluginManager.h"
#include "PluginHookRegistry.h"
#include "PluginSDK.h"
#include "QmlPluginWrapper.h"
#include "common/Event.h"
#include "locker/Locker.h"
#include "media/MediaSession.h"
#include "system/sound/AudioDaemon.h"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLibrary>
#include <QQmlContext>
#include <QQuickView>
#include <QUrl>
#include <dlfcn.h>

// 供外部插件用 dlsym(RTLD_DEFAULT, "penmods_plugin_api_level") 探测宿主 API 等级。
// API 1 的旧宿主没有这个符号；SDK 的 PENMODS_HOST_API_LEVEL() 依赖它，见 PluginSDK.h。
extern "C" __attribute__((visibility("default"))) int penmods_plugin_api_level() {
    return PENMODS_PLUGIN_API_LEVEL;
}

namespace mod {

namespace {

thread_local std::string t_activePluginId;

class ScopedPluginContext {
public:
    explicit ScopedPluginContext(std::string pluginId) : m_prev(std::move(t_activePluginId)) {
        t_activePluginId = std::move(pluginId);
    }
    ~ScopedPluginContext() { t_activePluginId = std::move(m_prev); }

    ScopedPluginContext(const ScopedPluginContext&)            = delete;
    ScopedPluginContext& operator=(const ScopedPluginContext&) = delete;

private:
    std::string m_prev;
};

std::string resolvePluginIdForAddr(void* addr) {
    if (addr) {
        Dl_info dli{};
        if (dladdr(addr, &dli) && dli.dli_fbase) {
            const std::string resolved = PluginHookRegistry::getInstance().resolvePluginByModuleBase(dli.dli_fbase);
            if (!resolved.empty()) return resolved;
        }
    }
    return t_activePluginId;
}

// metadata.json 的 min_api_level：缺省 1；非正数或无法识别的值一律按 1（不限制）
int readMinApiLevel(const QJsonObject& obj) {
    const QJsonValue value = obj.value("min_api_level");
    int     level = 1;
    if (value.isDouble()) {
        level = value.toInt(1);
    } else if (value.isString()) {
        bool      ok    = false;
        const int parsed = value.toString().toInt(&ok);
        if (ok) level = parsed;
    } else if (!value.isUndefined() && !value.isNull()) {
        spdlog::warn("metadata.json: min_api_level is not a number, treated as 1");
        return 1;
    }
    return level < 1 ? 1 : level;
}

bool looksLikeRelativeIconFile(const QString& value) {
    if (value.startsWith(QLatin1String("./")) || value.startsWith(QLatin1String("../"))
        || value == QLatin1String("..") || value.contains(QLatin1Char('\\'))) {
        return true;
    }
    const QString lower = value.toLower();
    return lower.endsWith(QLatin1String(".png")) || lower.endsWith(QLatin1String(".jpg"))
        || lower.endsWith(QLatin1String(".jpeg")) || lower.endsWith(QLatin1String(".svg"))
        || lower.endsWith(QLatin1String(".webp")) || lower.endsWith(QLatin1String(".gif"))
        || lower.endsWith(QLatin1String(".bmp"));
}

// 解析 metadata.json 的 icon 字段：支持 qrc:/、file:/、image://、http(s)://、
// 本地绝对路径、插件目录内相对路径，以及宿主内置图标名（如 "settings/plugin"）。
QString resolvePluginIcon(const QString& pluginPath, const QString& rawIcon) {
    const QString trimmed = rawIcon.trimmed();
    if (trimmed.isEmpty()) return {};

    if (trimmed.startsWith(QLatin1String("qrc:/")) || trimmed.startsWith(QLatin1String("file:/"))
        || trimmed.startsWith(QLatin1String("image://")) || trimmed.startsWith(QLatin1String("http://"))
        || trimmed.startsWith(QLatin1String("https://"))) {
        return trimmed;
    }

    if (trimmed.startsWith(QLatin1Char('/'))) {
        return QUrl::fromLocalFile(QDir::cleanPath(trimmed)).toString();
    }

    const QString pluginRoot = QDir::cleanPath(QDir(pluginPath).absolutePath());
    const QString candidate  = QDir::cleanPath(QDir(pluginRoot).absoluteFilePath(trimmed));
    const bool    insidePlugin = !pluginRoot.isEmpty() && candidate.startsWith(pluginRoot + QLatin1Char('/'));
    if (!insidePlugin) {
        spdlog::warn("Plugin icon path escapes plugin directory, ignoring: {}", trimmed.toStdString());
        return {};
    }

    if (QFileInfo(candidate).isFile()) {
        return QUrl::fromLocalFile(candidate).toString();
    }

    if (looksLikeRelativeIconFile(trimmed)) {
        spdlog::warn("Plugin icon file not found in {}: {}", pluginRoot.toStdString(), trimmed.toStdString());
        return {};
    }

    return trimmed;
}

} // namespace

// ============================================================
// 插件 SO 必须导出的函数签名
// ============================================================
//   void init_plugin();                        — 基础初始化（无引擎）
//   void attach_engine(QQmlEngine* engine);    — 可选，接收引擎指针
// ============================================================

PluginManager::PluginManager() : Logger("PluginManager") {
    PluginHookRegistry::getInstance().setInstaller([](void* target, void* replace, void** originOut) {
        return DobbyHook(target, reinterpret_cast<dobby_dummy_func_t>(replace), reinterpret_cast<dobby_dummy_func_t*>(originOut));
    });

    connect(&Event::getInstance(), &Event::beforeUiInitialization, [this](QQuickView& view, QQmlContext* context) {
        // 1. 暴露 wrapper 给 QML
        auto* wrapper = &QmlPluginWrapper::getInstance();
        context->setContextProperty("pluginManager", wrapper);

        // 2. 捕获引擎指针，并分发给已加载的插件
        setEngine(view.engine());
    });

    scanAndLoadAll();
}

PluginManager::~PluginManager() {
    for (const QString& id : m_loadedLibraries.keys())
        unloadSo(id);
}

// ------------------------------------------------------------------
// Engine 管理
// ------------------------------------------------------------------

void PluginManager::setEngine(QQmlEngine* engine) {
    if (m_engine == engine) return;

    m_engine = engine;
    spdlog::info("QQmlEngine set for PluginManager: {}", fmt::ptr(engine));

    // 引擎就绪后，把它分发给所有已加载但还没拿到引擎的插件
    attachEngineToLoadedPlugins();
}

void PluginManager::attachEngineToLoadedPlugins() {
    if (!m_engine) return;

    for (auto it = m_loadedLibraries.begin(); it != m_loadedLibraries.end(); ++it) {
        QLibrary* lib = it.value();
        if (!lib || !lib->isLoaded()) continue;

        typedef void (*AttachFunc)(QQmlEngine*);
        auto attach = reinterpret_cast<AttachFunc>(lib->resolve("attach_engine"));
        if (attach) {
            spdlog::info("Attaching engine to plugin: {}", it.key().toStdString());
            ScopedPluginContext ctx(it.key().toStdString());
            attach(m_engine);
        }
    }
}

// ------------------------------------------------------------------
// 扫描与加载
// ------------------------------------------------------------------

void PluginManager::scanAndLoadAll() {
    if (m_scanning) {
        spdlog::warn("scanAndLoadAll() is already in progress, skipping.");
        return;
    }
    m_scanning = true;

    QSet<QString> previouslyLoadedIds;
    for (const auto& plugin : m_plugins) {
        if (plugin.isLoaded) {
            previouslyLoadedIds.insert(plugin.id);
        }
    }

    m_plugins.clear();

    QDir dir(m_defaultDir);
    if (!dir.exists()) {
        dir.mkpath(".");
        m_scanning = false;
        return;
    }

    QStringList subDirs = dir.entryList(QDir::Dirs | QDir::NoDotAndDotDot);

    for (const QString& subDirName : subDirs) {
        QString    fullPath = dir.absoluteFilePath(subDirName);
        PluginInfo info;
        if (parseMetadata(fullPath, info)) {
            QFile disabledFlag(fullPath + "/.disabled");
            QFile loadingFlag(fullPath + "/.loading");
            QFile lockedFlag(fullPath + "/.locked");

            // --- 崩溃自愈 ---
            if (loadingFlag.exists()) {
                spdlog::critical("Plugin {} crashed during last startup. Auto-disabling.", info.id.toStdString());
                setPluginPersistence(info, false);
                loadingFlag.remove();
                info.isEnabled = false;
            } else {
                info.isEnabled = !disabledFlag.exists();
            }

            // 单个插件锁：没有 .locked 文件 = 未上锁（兼容旧版本数据）
            info.isLocked = lockedFlag.exists();

            spdlog::info(
                "Found plugin: {} (ID: {}, Enabled: {}, Locked: {}, MinAPI: {})",
                info.name.toStdString(),
                info.id.toStdString(),
                info.isEnabled,
                info.isLocked,
                info.minApiLevel
            );

            if (info.minApiLevel > PENMODS_PLUGIN_API_LEVEL) {
                // 插件要求更高的插件 API：不加载 SO，也不写 .disabled —— 否则升级宿主后
                // 插件仍会保持禁用（loadSo 失败路径的行为）。用户开关偏好原样保留，UI 显示原因。
                info.incompatible = true;
                info.incompatibleReason = QStringLiteral("需要 PenMods 插件 API %1（当前仅支持 API %2）")
                                              .arg(info.minApiLevel)
                                              .arg(PENMODS_PLUGIN_API_LEVEL);
                spdlog::warn(
                    "Plugin {} requires plugin API {}, host provides {}; skipped without disabling",
                    info.id.toStdString(),
                    info.minApiLevel,
                    PENMODS_PLUGIN_API_LEVEL
                );
            } else if (info.isEnabled && !info.mainSo.isEmpty()) {
                if (previouslyLoadedIds.contains(info.id)) {
                    spdlog::info("Plugin SO already loaded, skipping reload: {}", info.id.toStdString());
                    info.isLoaded = true;
                } else if (!loadSo(info)) {
                    spdlog::warn("Auto-disabling plugin {} due to load failure.", info.id.toStdString());
                    info.isEnabled = false;
                    info.isLoaded  = false;
                    setPluginPersistence(info, false);
                }
            } else if (info.isEnabled && info.mainSo.isEmpty()) {
                info.isLoaded = true;
            }

            m_plugins.append(info);
        }
    }

    m_scanning = false;

    // 插件移除后，丢弃尚未使用的入口授权。
    for (auto it = m_pluginOpenGrants.begin(); it != m_pluginOpenGrants.end();) {
        if (findPlugin(*it))
            ++it;
        else
            it = m_pluginOpenGrants.erase(it);
    }

    emit pluginsChanged();
}

// ------------------------------------------------------------------
// 元数据解析
// ------------------------------------------------------------------

bool PluginManager::parseMetadata(const QString& path, PluginInfo& info) {
    QFile file(path + "/metadata.json");
    if (!file.open(QIODevice::ReadOnly)) return false;

    QJsonDocument doc = QJsonDocument::fromJson(file.readAll());
    if (doc.isNull()) return false;

    QJsonObject obj  = doc.object();
    info.id          = obj["id"].toString();
    info.name        = obj["name"].toString();
    info.version     = obj["version"].toString();
    info.author      = obj["author"].toString();
    info.description = obj["description"].toString();
    info.icon        = resolvePluginIcon(path, obj["icon"].toString());
    info.mainQml     = path + "/" + obj["main_qml"].toString();
    info.mainSo      = obj["main_so"].toString();
    info.path        = path;
    info.minApiLevel = readMinApiLevel(obj);

    return !info.id.isEmpty();
}

// ------------------------------------------------------------------
// SO 加载（核心）
// ------------------------------------------------------------------

bool PluginManager::loadSo(PluginInfo& info) {
    if (info.isLoaded) {
        spdlog::warn("Plugin {} is already loaded, skipping.", info.id.toStdString());
        return true;
    }

    if (m_loadedLibraries.contains(info.id)) {
        spdlog::warn("SO for plugin {} is already in memory, skipping reload.", info.id.toStdString());
        info.isLoaded = true;
        return true;
    }

    QString soPath          = info.path + "/" + info.mainSo;
    QString loadingFlagPath = info.path + "/.loading";

    // 创建加载标记（崩溃自愈用）
    QFile loadingFlag(loadingFlagPath);
    if (!loadingFlag.open(QIODevice::WriteOnly)) {
        spdlog::error("Cannot create loading flag for {}", info.id.toStdString());
        return false;
    }
    loadingFlag.close();

    QLibrary* lib = new QLibrary(soPath);

    if (lib->load()) {
        const std::string pluginIdStr = info.id.toStdString();

        // ---- 阶段 1: 基础初始化 ----
        typedef void (*InitFunc)();
        auto init = reinterpret_cast<InitFunc>(lib->resolve("init_plugin"));
        if (init) {
            Dl_info dli{};
            if (dladdr(reinterpret_cast<void*>(init), &dli) && dli.dli_fbase) {
                PluginHookRegistry::getInstance().registerPluginModule(pluginIdStr, dli.dli_fbase);
            }
            ScopedPluginContext ctx(pluginIdStr);
            init();
            spdlog::info("init_plugin() called for {}", pluginIdStr);
        } else {
            spdlog::error("No init_plugin symbol in {}", soPath.toStdString());
            PluginHookRegistry::getInstance().unregisterPluginModule(pluginIdStr);
            lib->unload();
            delete lib;
            QFile::remove(loadingFlagPath);
            return false;
        }

        // ---- 阶段 2: 如果引擎已就绪，立即 attach ----
        if (m_engine) {
            typedef void (*AttachFunc)(QQmlEngine*);
            auto attach = reinterpret_cast<AttachFunc>(lib->resolve("attach_engine"));
            if (attach) {
                ScopedPluginContext ctx(pluginIdStr);
                attach(m_engine);
                spdlog::info("attach_engine() called for {}", pluginIdStr);
            }
        }

        // ---- 阶段 3: 注册到 map，再初始化 Hook / Media API ----
        m_loadedLibraries.insert(info.id, lib);
        info.isLoaded = true;
        initializePluginHookAPI(info.id, lib);
        initializePluginMediaAPI(info.id, lib);

        // 到这里才算加载完：init_plugin_with_media_api 等回调里的崩溃也要能被崩溃自愈覆盖，
        // 所以标记必须留到最后才删（否则插件会无限崩溃重启，把设备拖进 recovery）。
        QFile::remove(loadingFlagPath);

        spdlog::info("Successfully loaded SO: {}", info.id.toStdString());
        return true;
    }

    spdlog::error("Failed to load SO: {}, Error: {}", soPath.toStdString(), lib->errorString().toStdString());
    delete lib;
    QFile::remove(loadingFlagPath);
    return false;
}

// ------------------------------------------------------------------
// 持久化 / 启禁用 / 卸载
// ------------------------------------------------------------------

void PluginManager::setPluginPersistence(const PluginInfo& info, bool enable) {
    QString flagPath = info.path + "/.disabled";
    if (enable) {
        QFile::remove(flagPath);
    } else {
        QFile file(flagPath);
        if (file.open(QIODevice::WriteOnly)) file.close();
    }
}

void PluginManager::unloadSo(const QString& pluginId) {
    // 插件卸载前先释放它持有的媒体会话和音频播放唤醒锁。
    MediaSession::getInstance().releaseFor(pluginId);
    AudioDaemon::getInstance().releasePlayback(pluginId);

    const std::string pluginIdStr = pluginId.toStdString();
    QLibrary*         lib         = m_loadedLibraries.take(pluginId);
    if (!lib) {
        const size_t removed = PluginHookRegistry::getInstance().unhookAllForPlugin(pluginIdStr);
        if (removed > 0) {
            spdlog::info("[PluginHookAPI] Auto-unhooked {} hook(s) for plugin: {}", removed, pluginIdStr);
        }
        PluginHookRegistry::getInstance().unregisterPluginModule(pluginIdStr);
        return;
    }
    if (lib->isLoaded()) {
        typedef void (*DestroyFunc)();
        auto destroy = reinterpret_cast<DestroyFunc>(lib->resolve("destroy_plugin"));
        if (destroy) {
            ScopedPluginContext ctx(pluginIdStr);
            destroy();
        }
        // 在 dlclose 之前自动撤销该插件残留的 Hook，避免 detour 悬空崩溃。
        const size_t removed = PluginHookRegistry::getInstance().unhookAllForPlugin(pluginIdStr);
        if (removed > 0) {
            spdlog::info("[PluginHookAPI] Auto-unhooked {} hook(s) for plugin: {}", removed, pluginIdStr);
        }
        PluginHookRegistry::getInstance().unregisterPluginModule(pluginIdStr);
        lib->unload();
    } else {
        PluginHookRegistry::getInstance().unhookAllForPlugin(pluginIdStr);
        PluginHookRegistry::getInstance().unregisterPluginModule(pluginIdStr);
    }
    delete lib;
}

bool PluginManager::togglePlugin(QString pluginId, bool enable) {
    for (auto& plugin : m_plugins) {
        if (plugin.id == pluginId) {
            if (plugin.incompatible && enable) {
                spdlog::warn(
                    "Plugin {} cannot be enabled: {}",
                    plugin.id.toStdString(),
                    plugin.incompatibleReason.toStdString()
                );
                return false;
            }
            if (plugin.isEnabled == enable) {
                spdlog::info(
                    "Plugin {} is already {}. No action needed.",
                    pluginId.toStdString(),
                    enable ? "enabled" : "disabled"
                );
                return true;
            }

            setPluginPersistence(plugin, enable);
            plugin.isEnabled = enable;

            if (enable) {
                if (!plugin.isLoaded && !plugin.mainSo.isEmpty()) {
                    if (!loadSo(plugin)) {
                        plugin.isEnabled = false;
                        setPluginPersistence(plugin, false);
                        return false;
                    }
                } else if (plugin.mainSo.isEmpty()) {
                    plugin.isLoaded = true;
                }
            } else {
                unloadSo(pluginId);
                plugin.isLoaded = false;
            }

            spdlog::info("Plugin {} {}", pluginId.toStdString(), enable ? "enabled" : "disabled");
            emit pluginsChanged();
            return true;
        }
    }
    return false;
}

// ------------------------------------------------------------------
// 单个插件锁
// ------------------------------------------------------------------

PluginInfo* PluginManager::findPlugin(const QString& pluginId) {
    for (auto& plugin : m_plugins)
        if (plugin.id == pluginId) return &plugin;
    return nullptr;
}

const PluginInfo* PluginManager::findPlugin(const QString& pluginId) const {
    for (const auto& plugin : m_plugins)
        if (plugin.id == pluginId) return &plugin;
    return nullptr;
}

QString PluginManager::lockedFlagPath(const PluginInfo& info) { return info.path + "/.locked"; }

bool PluginManager::isPluginLocked(const QString& pluginId) const {
    const PluginInfo* plugin = findPlugin(pluginId);
    return plugin && plugin->isLocked;
}

bool PluginManager::hasLockerPassword() const { return Locker::getInstance().hasPassword(); }

int PluginManager::setPluginLocked(const QString& pluginId, bool locked, const QString& password) {
    PluginInfo* plugin = findPlugin(pluginId);
    if (!plugin) return PluginLockNotFound;

    auto&         locker   = Locker::getInstance();
    const QString flagPath = lockedFlagPath(*plugin);

    if (locked) {
        if (!locker.hasPassword()) return PluginLockNoPassword;
        if (!locker.verifyPassword(password)) return PluginLockWrongPassword;

        if (!plugin->isLocked) {
            QFile flag(flagPath);
            if (!flag.open(QIODevice::WriteOnly)) {
                spdlog::error("Cannot create .locked flag for plugin {}", plugin->id.toStdString());
                return PluginLockIoError;
            }
            flag.close();
            plugin->isLocked = true;
            spdlog::info("Plugin {} locked.", plugin->id.toStdString());
        }

        // 重新上锁时撤销尚未使用的入口授权。
        m_pluginOpenGrants.remove(plugin->id);
        emit pluginsChanged();
        return PluginLockOk;
    }

    // 解锁同样要求密码校验；未设置密码时锁本身无法被打开，留着只会把插件永久锁死，
    // 所以这种情况允许直接解除（此时也没有可被冒用的密码）。
    if (plugin->isLocked) {
        if (locker.hasPassword() && !locker.verifyPassword(password)) return PluginLockWrongPassword;
        if (QFile::exists(flagPath) && !QFile::remove(flagPath)) {
            spdlog::error("Cannot remove .locked flag for plugin {}", plugin->id.toStdString());
            return PluginLockIoError;
        }
        plugin->isLocked = false;
        spdlog::info("Plugin {} unlocked.", plugin->id.toStdString());
    }

    m_pluginOpenGrants.remove(plugin->id);
    emit pluginsChanged();
    return PluginLockOk;
}

int PluginManager::pluginOpenState(const QString& pluginId) const {
    const PluginInfo* plugin = findPlugin(pluginId);
    if (!plugin) return PluginOpenNotFound;
    if (!plugin->isLocked) return PluginOpenReady;
    // 已上锁但用户从未设置过密码：提示去 设置-安全 设置，不能凭出厂默认密码打开
    if (!Locker::getInstance().hasPassword()) return PluginOpenNoPassword;
    return PluginOpenNeedsPassword;
}

int PluginManager::verifyPluginPassword(const QString& pluginId, const QString& password) {
    PluginInfo* plugin = findPlugin(pluginId);
    if (!plugin) return PluginLockNotFound;

    auto& locker = Locker::getInstance();
    if (!locker.hasPassword()) return PluginLockNoPassword;
    if (!locker.verifyPassword(password)) return PluginLockWrongPassword;

    if (plugin->isLocked) m_pluginOpenGrants.insert(plugin->id);
    return PluginLockOk;
}

QString PluginManager::getPluginMainQml(const QString& pluginId) {
    const PluginInfo* plugin = findPlugin(pluginId);
    if (!plugin) return QString();
    // 不兼容宿主 API 等级的插件从未加载，入口也不允许打开。
    if (plugin->incompatible) return QString();
    // 创建失败、取消或关闭页面后，再次获取入口仍需重新校验密码。
    if (plugin->isLocked && !m_pluginOpenGrants.remove(plugin->id)) return QString();
    // 必须返回 file:// URL 而不是本地绝对路径：QML 里 YDynamicPageStack.show() 会把以 "/"
    // 开头的字符串当"绝对 URL"原样交给 Qt.createComponent()，组件基址是 qrc:/，于是
    // "/userdisk/..." 被解析成 "qrc:/userdisk/..."，createComponent 直接 Error，页面永远打不开
    // （表现为输对密码也没反应）。QUrl::fromLocalFile 给出 YDynamicPageStack 能识别的 file: URL。
    return QUrl::fromLocalFile(plugin->mainQml).toString();
}

bool PluginManager::uninstallPlugin(QString pluginId) {
    for (auto it = m_plugins.begin(); it != m_plugins.end(); ++it) {
        if (it->id == pluginId) {
            if (it->isEnabled) togglePlugin(pluginId, false);
            unloadSo(pluginId);
            m_pluginOpenGrants.remove(pluginId);

            QDir pluginDir(it->path);
            if (pluginDir.exists()) {
                bool success = pluginDir.removeRecursively();
                if (success) {
                    spdlog::info("Successfully uninstalled plugin: {}", pluginId.toStdString());
                    m_plugins.erase(it);
                    emit pluginsChanged();
                    return true;
                } else {
                    spdlog::error("Failed to remove plugin directory: {}", it->path.toStdString());
                    return false;
                }
            } else {
                spdlog::warn("Plugin directory does not exist: {}", it->path.toStdString());
                m_plugins.erase(it);
                emit pluginsChanged();
                return true;
            }
        }
    }

    spdlog::error("Plugin not found for uninstallation: {}", pluginId.toStdString());
    return false;
}

// ------------------------------------------------------------------
// Hook API 实现
// ------------------------------------------------------------------

// Hook API 实现函数 - 供插件调用
static void* querySymbolImpl(const char* symbolName) {
    if (!symbolName) {
        spdlog::error("[PluginHookAPI] Symbol name is null");
        return nullptr;
    }
    
    void* addr = SymDB::getInstance().query(symbolName);
    if (!addr) {
        spdlog::warn("[PluginHookAPI] Symbol not found: {}", symbolName);
    }
    return addr;
}

static uint64_t hookFunctionExImpl(void* targetAddr, void* detourFunc, void** originalFunc) {
    if (!targetAddr || !detourFunc || !originalFunc) {
        spdlog::error(
            "[PluginHookAPI] Invalid parameters for hook (target: {}, detour: {}, original: {})",
            fmt::ptr(targetAddr),
            fmt::ptr(detourFunc),
            fmt::ptr(originalFunc)
        );
        return 0;
    }

    const std::string pluginId = resolvePluginIdForAddr(detourFunc);
    const uint64_t    handle =
        PluginHookRegistry::getInstance().installHook(pluginId, targetAddr, detourFunc, originalFunc);
    if (handle == 0) {
        spdlog::error(
            "[PluginHookAPI] Failed to hook at {:#x} (plugin: {})",
            reinterpret_cast<uint64_t>(targetAddr),
            pluginId.empty() ? "<unknown>" : pluginId
        );
    } else {
        spdlog::info(
            "[PluginHookAPI] Successfully hooked at {:#x} (handle: {}, plugin: {})",
            reinterpret_cast<uint64_t>(targetAddr),
            handle,
            pluginId.empty() ? "<unknown>" : pluginId
        );
    }
    return handle;
}

static int hookFunctionImpl(void* targetAddr, void* detourFunc, void** originalFunc) {
    return hookFunctionExImpl(targetAddr, detourFunc, originalFunc) != 0 ? 0 : -1;
}

static int unhookFunctionImpl(uint64_t handle) {
    const int result = PluginHookRegistry::getInstance().unhookByHandle(handle);
    if (result != 0) {
        spdlog::warn("[PluginHookAPI] Failed to unhook handle {}", handle);
    } else {
        spdlog::info("[PluginHookAPI] Successfully unhooked handle {}", handle);
    }
    return result;
}

static int unhookByTargetImpl(void* targetAddr, void* detourFunc) {
    void* const ownerProbe = detourFunc ? detourFunc : __builtin_return_address(0);
    const std::string pluginId = resolvePluginIdForAddr(ownerProbe);
    const int         result =
        PluginHookRegistry::getInstance().unhookByTarget(pluginId, targetAddr, detourFunc);
    if (result != 0) {
        spdlog::warn(
            "[PluginHookAPI] Failed to unhook target {:#x} (detour: {}, plugin: {})",
            reinterpret_cast<uint64_t>(targetAddr),
            fmt::ptr(detourFunc),
            pluginId.empty() ? "<unknown>" : pluginId
        );
    } else {
        spdlog::info(
            "[PluginHookAPI] Successfully unhooked target {:#x} (detour: {}, plugin: {})",
            reinterpret_cast<uint64_t>(targetAddr),
            fmt::ptr(detourFunc),
            pluginId.empty() ? "<unknown>" : pluginId
        );
    }
    return result;
}

void PluginManager::initializePluginHookAPI(const QString& id, QLibrary* lib) {
    if (!lib || !lib->isLoaded()) return;

    typedef void (*InitPluginWithHookAPIFunc)(PluginHookAPI*);
    auto initWithHookApi = reinterpret_cast<InitPluginWithHookAPIFunc>(
        lib->resolve("init_plugin_with_hook_api")
    );

    if (!initWithHookApi) {
        return;
    }

    // static: 插件持有指向此结构体的指针，其生命周期必须覆盖插件整个运行期
    static PluginHookAPI hookApi = {
        &querySymbolImpl,
        &hookFunctionImpl,
        sizeof(PluginHookAPI),
        PLUGIN_HOOK_ABI_VERSION,
        &hookFunctionExImpl,
        &unhookFunctionImpl,
        &unhookByTargetImpl,
    };

    try {
        ScopedPluginContext ctx(id.toStdString());
        initWithHookApi(&hookApi);
        spdlog::info("Hook API initialized for plugin: {}", id.toStdString());
    } catch (const std::exception& e) {
        spdlog::error("Exception in init_plugin_with_hook_api for plugin {}: {}", id.toStdString(), e.what());
    }
}

void PluginManager::initializePluginMediaAPI(const QString& id, QLibrary* lib) {
    if (!lib || !lib->isLoaded()) return;

    typedef void (*InitPluginWithMediaAPIFunc)(PluginMediaAPI*);
    auto initWithMediaApi = reinterpret_cast<InitPluginWithMediaAPIFunc>(
        lib->resolve("init_plugin_with_media_api")
    );

    if (!initWithMediaApi) {
        return;
    }

    try {
        ScopedPluginContext ctx(id.toStdString());
        initWithMediaApi(MediaSession::pluginApi());
        spdlog::info("Media API initialized for plugin: {}", id.toStdString());
    } catch (const std::exception& e) {
        spdlog::error("Exception in init_plugin_with_media_api for plugin {}: {}", id.toStdString(), e.what());
    }
}

} // namespace mod
