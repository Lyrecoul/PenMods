#include "QmlPluginWrapper.h"
#include <QJsonArray>
#include <QUrl>

namespace mod {

QmlPluginWrapper::QmlPluginWrapper(QObject* parent) : QObject(parent), m_pluginManager(&PluginManager::getInstance()) {
    // 连接底层插件管理器的信号
    connect(m_pluginManager, &PluginManager::pluginsChanged, this, &QmlPluginWrapper::onPluginsChanged);
}

int QmlPluginWrapper::getPluginCount() {
    auto& plugins = m_pluginManager->getPlugins();
    return plugins.size();
}

QJsonObject QmlPluginWrapper::getPluginInfo(int index) {
    auto& plugins = m_pluginManager->getPlugins();
    if (index < 0 || index >= plugins.size()) return QJsonObject();

    const auto& plugin = plugins[index];
    QJsonObject obj;
    obj["id"]          = plugin.id; // 必须传递 ID
    obj["name"]        = plugin.name;
    obj["description"] = plugin.description;
    obj["version"]     = plugin.version;
    obj["author"]      = plugin.author;
    // UI 开关状态绑定到 isEnabled (偏好)，但如果 isLoaded 为 false 且 isEnabled 为 true，UI 应该知道出错了
    obj["enabled"] = plugin.isEnabled;
    obj["loaded"]  = plugin.isLoaded;
    obj["locked"]  = plugin.isLocked;
    obj["icon"]    = plugin.icon.isEmpty() ? "settings/plugin" : plugin.icon;

    // 转换路径为 URL 格式供 QML 使用。
    // 已上锁的插件一律不下发入口 URL（即使本次运行已经通过过密码校验）：打开动作只能先调
    // verifyPluginPassword()，校验通过后用 getPluginMainQml() 取。这样即使某个页面
    // （例如首页抽屉）拿到的是旧模型，也不可能绕过密码直接打开。
    if (plugin.isLocked)
        obj["mainQmlUrl"] = QString();
    else
        obj["mainQmlUrl"] = QUrl::fromLocalFile(plugin.mainQml).toString();

    return obj;
}

bool QmlPluginWrapper::setPluginEnabled(const QString& pluginId, bool enabled) {
    bool result = m_pluginManager->togglePlugin(resolvePluginId(pluginId), enabled);
    if (result) emit pluginListUpdated();
    return result;
}

void QmlPluginWrapper::uninstallPlugin(const QString& pluginName) {
    bool result = m_pluginManager->uninstallPlugin(resolvePluginId(pluginName));
    if (result) emit pluginListUpdated();
}

void QmlPluginWrapper::requestPluginList() {
    m_pluginManager->scanAndLoadAll();
}

bool QmlPluginWrapper::hasLockerPassword() const { return m_pluginManager->hasLockerPassword(); }

bool QmlPluginWrapper::isPluginLocked(const QString& pluginName) const {
    return m_pluginManager->isPluginLocked(resolvePluginId(pluginName));
}

int QmlPluginWrapper::pluginOpenState(const QString& pluginName) const {
    return m_pluginManager->pluginOpenState(resolvePluginId(pluginName));
}

int QmlPluginWrapper::verifyPluginPassword(const QString& pluginName, const QString& password) {
    return m_pluginManager->verifyPluginPassword(resolvePluginId(pluginName), password);
}

int QmlPluginWrapper::setPluginLocked(const QString& pluginName, bool locked, const QString& password) {
    // 成功时 PluginManager 会发 pluginsChanged（已在构造函数里转发成 pluginListUpdated），
    // 这里不再重复发一次，避免列表被连续重建两遍。
    return m_pluginManager->setPluginLocked(resolvePluginId(pluginName), locked, password);
}

void QmlPluginWrapper::relockPlugin(const QString& pluginName) {
    m_pluginManager->relockPlugin(resolvePluginId(pluginName));
}

QString QmlPluginWrapper::getPluginMainQml(const QString& pluginName) {
    return m_pluginManager->getPluginMainQml(resolvePluginId(pluginName));
}

void QmlPluginWrapper::onPluginsChanged() {
    emit pluginListUpdated();
}

QString QmlPluginWrapper::resolvePluginId(const QString& idOrName) const {
    const auto& plugins = m_pluginManager->getPlugins();
    for (const auto& p : plugins)
        if (p.id == idOrName) return idOrName;
    for (const auto& p : plugins)
        if (p.name == idOrName) return p.id;
    return idOrName;
}

} // namespace mod