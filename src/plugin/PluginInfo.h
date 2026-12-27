#pragma once
#include <QJsonObject>
#include <QString>

namespace mod {
struct PluginInfo {
    QString id;
    QString name;
    QString version;
    QString author;
    QString description;
    QString mainQml; // QML 入口文件绝对路径
    QString mainSo;  // SO 库相对路径
    QString icon;
    QString path; // 插件根目录

    bool isEnabled = true;  // 插件开关（基于是否存在 .disabled 文件）
    bool isLoaded  = false; // 运行时的实际加载状态
    bool isLocked  = false; // 单个插件锁（基于是否存在 .locked 文件，打开前需密码校验）

    // 插件 API 等级协商：metadata.json 的 min_api_level 高于宿主等级时不加载该插件。
    // 不兼容是永久状态（直到宿主升级或插件更新），不写 .disabled，保留用户的开关偏好。
    int     minApiLevel        = 1;
    bool    incompatible       = false;
    QString incompatibleReason;
};
} // namespace mod