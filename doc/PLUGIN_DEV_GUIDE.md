# PenMods 插件开发指南

## 概述

PenMods 插件是以目录形式安装在 `/userdisk/PenMods/plugins/` 下的扩展包。每个插件可以包含：

- 一个 `metadata.json`（必须）
- 一个编译为 ARM64 的共享库 `.so`（可选）
- 一个或多个 QML 文件（可选）
- 一个图标文件（可选）

插件 `.so` 在主应用启动时由 `PluginManager` 通过 `dlopen` 加载，并通过约定的导出符号获得控制权。插件可以使用 `PluginHookAPI` 钩住主程序的任意函数，也可以通过 `attach_engine` 向 QML 引擎注册自定义类型或上下文属性。

---

## 目录结构

```
/userdisk/PenMods/plugins/
└── com.example.myplugin/       ← 插件目录，名称随意，通常用 ID
    ├── metadata.json            ← 必须
    ├── libmyplugin.so           ← 可选，ARM64 共享库
    ├── Main.qml                 ← 可选，QML 入口
    ├── icon.png                 ← 可选，图标
    ├── .disabled                ← 存在时插件被禁用（由框架管理）
    └── .loading                 ← 崩溃自愈标记（由框架管理，勿手动创建）
```

`.disabled` 和 `.loading` 由 `PluginManager` 自动管理，开发时不需要手动创建。

---

## metadata.json

```json
{
    "id":          "com.example.myplugin",
    "name":        "My Plugin",
    "version":     "1.0.0",
    "author":      "Your Name",
    "description": "一句话描述这个插件做什么",
    "icon":        "icon.png",
    "main_qml":    "Main.qml",
    "main_so":     "libmyplugin.so"
}
```

| 字段 | 类型 | 必须 | 说明 |
|------|------|------|------|
| `id` | string | ✅ | 唯一标识符，建议用反向域名格式 |
| `name` | string | ✅ | 用户可见的插件名称 |
| `version` | string | ✅ | 语义版本号 |
| `author` | string | 否 | 作者名 |
| `description` | string | 否 | 插件简介 |
| `icon` | string | 否 | 图标路径或名称：支持插件目录内的相对路径（如 `"icon.png"`、`"assets/icon.svg"`）、`qrc:/`、`file://` 绝对 URL 或宿主内置图标名；缺省或文件不存在时 UI 显示默认图标 |
| `main_qml` | string | 否 | QML 入口文件的相对路径 |
| `main_so` | string | 否 | 共享库的相对路径；不含此字段则为纯 QML 插件 |
| `min_api_level` | number | 否 | 要求的最低宿主插件 API 等级（整数），缺省 `1`；详见下文「宿主版本与 API 等级」 |

`id` 是插件的唯一键，`togglePlugin` / `uninstallPlugin` 等 API 都以此为索引。保持它全局唯一且不随版本变化。

---

## 宿主版本与 API 等级

插件判断宿主能力请用 **API 等级**，不要比较 `mod.version` 字符串：

- `mod.version`（如 `"2.8.0"`）是发布版本号，同一个版本号可能覆盖接口不同的多个 build（例如 `2.8.0` 里既有带 Hook API v2 的构建，也有不带的）。
- **插件 API 等级**是插件可见接口集合的整数版本，只在接口新增/变化时递增。

| API 等级 | 包含的插件接口 |
|---------|---------------|
| `1` | 基线：`PluginHookAPI` v1、`PluginMediaAPI` v1 |
| `2` | `PluginHookAPI` v2（`hookFunctionEx` / `unhookFunction` / `unhookByTarget`）、共享 `inputPage`、`toast` / `screenGrabber` / `audioDaemon`、`mod.pluginApiLevel`、`penmods_plugin_api_level()` |

### 声明最低等级（`min_api_level`）

用到等级 2 特有接口的插件应在 `metadata.json` 中声明：

```json
{
    "id": "com.example.myplugin",
    "min_api_level": 2
}
```

宿主等级低于 `min_api_level` 时：

- 不加载插件的 `.so`，**不会**走加载失败路径写 `.disabled`（用户开关偏好原样保留）；
- 插件管理页显示「不可用：需要 PenMods 插件 API N（当前仅支持 API M）」并禁用开关；
- 升级宿主后插件自动恢复，无需手动重新启用；
- `pluginManager.getPluginInfo()` 返回 `incompatible=true`、`incompatibleReason`、`minApiLevel`。

不写该字段等价于 `1`（任意宿主）。可选功能优先用下面的特性探测做降级，只有核心功能确实依赖新接口时才提高 `min_api_level`。

### QML 侧判断

```qml
// 宿主 API 等级；旧宿主没有 mod.pluginApiLevel 属性，按 1 处理
var hostLevel = (typeof mod !== "undefined" && mod.pluginApiLevel) ? mod.pluginApiLevel : 1;
if (hostLevel >= 2) {
    inputPage.open({ text: "初始文本" });
}
// 可选功能也可以直接特性探测
if (typeof screenGrabber !== "undefined") { /* 截屏 */ }
```

### C / C++ 侧判断

API 1 旧宿主的 `PluginHookAPI` 只有 16 字节（只有 v1 两个函数指针），**没有** `structSize` / `abiVersion` 字段，直接读取属于越界读。请使用 SDK 的探测函数：

```c
if (PENMODS_HOST_API_LEVEL() >= 2) {
    uint64_t handle = PLUGIN_HOOK_EX(addr, detour, original);
}
```

`PENMODS_HOST_API_LEVEL()` 通过 `dlsym` 查找宿主导出的 `penmods_plugin_api_level()`：找到返回宿主等级，找不到（旧宿主）返回 `1`，结果在当前进程内缓存。`dlsym` 引用是弱符号，插件没有链接 `-ldl` 时同样会退化为 `1` 而不会加载失败（仍建议加 `-ldl`）。

SDK 的 `PLUGIN_HOOK_EX` / `PLUGIN_UNHOOK` / `PLUGIN_UNHOOK_TARGET` 宏已内置 `PENMODS_HOST_API_LEVEL() >= 2` 判断，可安全在旧宿主上调用（返回失败值）。

---

## 导出符号（C ABI）

插件 `.so` 通过导出特定的 C 函数与框架通信。所有函数都必须在 `extern "C"` 块中声明，以避免 C++ 名称修饰。

### `init_plugin` — 基础初始化（必须）

```cpp
extern "C" void init_plugin() {
    // SO 加载完成后立即调用
    // 此时 QQmlEngine 尚未就绪
    // 适合：初始化全局状态、分配资源
}
```

这是 **唯一的必须符号**。`PluginManager` 在 `dlopen` 成功后立即调用它；如果此符号不存在，`.so` 会被卸载并自动禁用该插件。

### `init_plugin_with_hook_api` — Hook 注册（可选）

```cpp
extern "C" void init_plugin_with_hook_api(PluginHookAPI* hook_api) {
    g_hook_api = hook_api;
    // 在此查询符号地址并注册 Hook
    // 调用时机：init_plugin() 之后
}
```

框架在 `init_plugin()` 完成后调用此函数并注入 `PluginHookAPI*`。只需要 Hook 系统函数时才需要导出此符号。详见 [Hook API](#hook-api) 一节。

### `init_plugin_with_media_api` — 媒体会话（可选）

```cpp
PluginMediaAPI* g_media_api = nullptr;

extern "C" void init_plugin_with_media_api(PluginMediaAPI* media_api) {
    g_media_api = media_api;
    // 在此上报播放内容，并注册控制回调
}
```

框架在 `init_plugin()` 完成后调用此函数并注入 `PluginMediaAPI*`。插件自己播放音频时，导出此符号即可把播放内容显示到系统下拉面板的音乐控制区。详见 [媒体会话](#媒体会话下拉面板音乐控制) 一节。

### `attach_engine` — QML 引擎就绪（可选）

```cpp
extern "C" void attach_engine(QQmlEngine* engine) {
    // QQmlEngine 就绪后调用
    // 适合：注册 QML 类型、设置 context property
}
```

`QQmlEngine` 在 `beforeUiInitialization` 事件触发后才可用，晚于 `.so` 加载。框架会在引擎就绪时调用此函数——如果插件在引擎就绪前加载，会在引擎就绪后补调；如果在引擎就绪后加载（热加载场景），则立即调用。

### `destroy_plugin` — 清理（可选）

```cpp
extern "C" void destroy_plugin() {
    // 插件被禁用或卸载时调用
    // 适合：释放资源、清理全局状态
}
```

---

## 加载生命周期

```
dlopen(libmyplugin.so)
    │
    ├─ init_plugin()                        ← 必须
    │
    ├─ [如果 QQmlEngine 已就绪]
    │       attach_engine(engine)           ← 可选
    │
    └─ init_plugin_with_hook_api(hook_api)  ← 可选

... 运行中 ...

togglePlugin(id, false) 或 uninstallPlugin(id)
    │
    └─ destroy_plugin()                     ← 可选
       dlclose(libmyplugin.so)
```

`attach_engine` 也可能在 `init_plugin_with_hook_api` **之后**被调用（当引擎晚于 `.so` 就绪时），实现中不能依赖两者的相对顺序。

---

## Hook API

`PluginHookAPI` 允许插件在运行时拦截主程序的任意函数。

```cpp
#include "PluginSDK.h"

PluginHookAPI* g_hook_api = nullptr;

// 原始函数指针
typedef void* (*TargetFunc)(void* self, int arg);
TargetFunc original_target = nullptr;

// Detour 函数
void* detour_target(void* self, int arg) {
    // 前置逻辑
    void* result = original_target(self, arg);
    // 后置逻辑
    return result;
}

extern "C" void init_plugin_with_hook_api(PluginHookAPI* hook_api) {
    g_hook_api = hook_api;

    void* addr = hook_api->querySymbol("_ZN11YSystemBase8someFunc Ev");
    if (!addr) return;

    hook_api->hookFunction(addr, (void*)detour_target, (void**)&original_target);
}
```

### PluginHookAPI 接口（ABI v2）

| 函数 / 字段 | 说明 | 返回值 |
|------|------|--------|
| `querySymbol(name)` | 在主程序 `.symtab` 中查找符号地址 | 地址指针，失败返回 `nullptr` |
| `hookFunction(target, detour, original)` | 注册 Hook（v1 兼容入口） | `0` 成功，非 `0` 失败 |
| `structSize` | 宿主填充 `sizeof(PluginHookAPI)`（v2） | 只读 |
| `abiVersion` | 宿主填充 `PLUGIN_HOOK_ABI_VERSION`（当前为 `2`） | 只读 |
| `hookFunctionEx(target, detour, original)` | 注册 Hook 并返回句柄（v2） | 非 `0` 句柄，失败返回 `0` |
| `unhookFunction(handle)` | 按句柄撤销单个 Hook（v2） | `0` 成功，非 `0` 失败 |
| `unhookByTarget(target, detour)` | 按 `(target, detour)` 撤销；`detour == NULL` 撤销当前插件在 `target` 上的全部 Hook（v2） | `0` 至少撤销了一条，非 `0` 未找到 |

便利宏 `PLUGIN_SYM(sym)`、`PLUGIN_HOOK(target, detour, original)`、`PLUGIN_HOOK_EX(target, detour, original)`、`PLUGIN_UNHOOK(handle)`、`PLUGIN_UNHOOK_TARGET(target, detour)` 内部均检查 `g_hook_api`；v2 宏先校验 `PENMODS_HOST_API_LEVEL() >= 2`（避免在旧宿主上读越界的 v2 字段），再校验 `structSize` 和函数指针。

`querySymbol` 接受 C++ mangled name。可以用 `nm -D YoudaoDictPen` 或 IDA Pro（`binary/YoudaoDictPen.i64`）查找目标符号。常用符号见 `doc/PLUGIN_HOOK_DEV_GUIDE.md`。

> **生命周期与多插件链式 Hook：**
> - v2 在结构体末尾追加新字段，v1 的 `querySymbol` / `hookFunction` 偏移不变，旧插件无需重编即可兼容。
> - 宿主为每个目标函数维护唯一的间接跳转入口和 Hook 调用链；多个插件同时 Hook 同一目标时，撤销任意插件不会破坏其它插件的调用链。
> - 插件被禁用或卸载时，`PluginManager` 会先调用 `destroy_plugin()`，随后在 `dlclose` 之前自动撤销该插件注册的全部 Hook，避免悬空 detour 崩溃；重新启用插件时可经由同一入口再次安装 Hook。

---

## QML 集成

### 注册 context property

```cpp
extern "C" void attach_engine(QQmlEngine* engine) {
    auto* ctx = engine->rootContext();
    ctx->setContextProperty("myPlugin", &MyPluginObject::getInstance());
}
```

注册后，QML 侧即可直接访问 `myPlugin.someMethod()`。

### 加载插件自身的 QML

`metadata.json` 中的 `main_qml` 路径会被 `PluginManager::getPluginMainQml()` 返回为绝对路径，QML 侧通过 `pluginManager.getPluginInfo(index).mainQmlUrl` 以 `file://` URL 形式获得，可直接传给 `Loader`：

```qml
Loader {
    source: pluginManager.getPluginInfo(index).mainQmlUrl
}
```

插件 QML 文件中可以使用所有已注册的 context property，包括插件自己在 `attach_engine` 中注册的对象。

**屏幕尺寸：** 目标设备屏幕为 320×170，QML 布局须适配此分辨率。优先使用 Youdao 原生 QML 组件而非标准 Qt Quick Controls。

---

## 宿主常用 QML API

以下对象均由宿主注册在根上下文中，纯 QML 插件和带 `.so` 的插件均可直接使用。

### 输入框 / 键盘（`inputPage`）

宿主只维护并复用**一个** `YInputPage` 实例（关闭仅隐藏，下次打开自动清空并复位滚动位置），自动遵循用户在设置中选择的 `keyBoard.keyboardLayout`（`native` / `compact`），并自动保存/恢复 `keyBoard.inputPageShowing` 与 `keyBoard.autoSendScan`。

```qml
// 简单预填
inputPage.open("初始文本")

// 完整选项
inputPage.open({
    text: "默认值",
    placeholder: "请输入内容", // 也兼容 title 字段
    password: false,           // true 为单行密码输入并禁用换行
    allowEmpty: false,         // true 允许空文本确认
    onAccepted: function(text) { console.log("确认:", text) },
    onDismissed: function() { console.log("取消") }
})
```

| 成员 | 说明 |
|---|---|
| `showing`（只读） | 输入页当前是否打开 |
| `open([prefill \| options])` | 打开共享输入框；`options` 支持 `text` / `placeholder` / `title` / `password` / `allowEmpty` / `onAccepted` / `onDismissed` |
| `close()` | 主动关闭当前输入框（按取消处理并恢复 `autoSendScan`） |
| `accepted(text)` | 确认输入信号 |
| `dismissed()` | 返回 / 取消 / 被关闭信号 |

若此前已有一个调用方打开了 `inputPage`，再次调用 `open()` 会先通知上一个调用方 `onDismissed` / `dismissed()` 再切到新请求，同时保留最初保存的 `autoSendScan` 状态。

### Toast 提示（`toast`）

旧信号 `qmlGlobal.showToast(msg, color)` 要求**必传两个参数**，少传参数会抛 `Insufficient arguments`；插件应改用 `toast` context property（任意线程安全，非 GUI 线程自动投递到主线程）：

```qml
toast.show("已保存")                // 使用默认主题色 #1A1B21
toast.show("自定义颜色", "#3676B3") // 可传颜色名、hex 字符串或 QColor
toast.info("提示信息")
toast.success("操作成功")
toast.warn("请注意")
toast.error("操作失败")
```

### 截屏（`screenGrabber`）

直接截取宿主 `QQuickView` 当前画面（逻辑分辨率 320×170，任何页面均可用，与调试哨兵 `/tmp/penmods_shot` 互不覆盖）：

```qml
var path = screenGrabber.grab()                   // 存至 /tmp/penmods_grab-<n>.png，失败返回 ""
var path2 = screenGrabber.grab("/tmp/my_ui.png")  // 自动创建父目录
screenGrabber.grabAsync("/tmp/my_ui.png")         // 异步抓取，结果通过信号返回
```

| 成员 | 说明 |
|---|---|
| `grab([outputPath])` | 同步抓取 PNG，成功返回路径，失败返回空串并设置 `lastError` |
| `grabAsync([outputPath])` | 在下一轮事件循环抓取，通过 `grabbed(path)` / `grabFailed(reason)` 返回 |
| `lastError`（只读） | 最近一次错误标识（如 `no-view` / `wrong-thread` / `grab-null` / `no-png-enc` / `mkdir-fail` / `save-fail`） |
| `busy`（只读） | 是否正在抓取 |
| `grabbed(path)` / `grabFailed(reason)` | 结果信号 |

调试哨兵 `/tmp/penmods_shot` 通道继续保留，详见 `doc/SCREENSHOT_CHANNEL.md`。

### 音频唤醒锁、自动休眠与蓝牙路由（`audioDaemon` / `mediaSession`）

#### QML 侧按属主管理唤醒锁

```qml
audioDaemon.acquirePlayback("com.example.myplugin") // 幂等，返回 bool
audioDaemon.hasPlayback("com.example.myplugin")
audioDaemon.releasePlayback("com.example.myplugin")
```

- 同一 `owner` 重复调用 `acquirePlayback` 不会重复累加引用计数；`releasePlayback` 仅在当前 `owner` 持有时释放，防止跨插件误释放或计数下溢。
- 插件被禁用/卸载时，`PluginManager` 会自动调用 `audioDaemon.releasePlayback(pluginId)`。
- 已有 `acquireFilePlayback()` / `releaseFilePlayback()` 继续保留，兼容旧调用方。
- 当插件通过 `mediaSession` 上报 `playState = MediaSession.Playing` 时，宿主会自动持有内部音频唤醒锁（`__media_session__`）；切换到 `Paused` / `Stopped` 或 `end()` 时自动释放。

#### 外部进程文件锁协议（保证兼容）

插件启动的外部播放器进程（如 `mpv`）可在 `audioDaemon.wakeLockDir`（默认为 `/tmp/audio_wakelocks`）下创建 `<name>.lock` 文件：

- 文件内容写入持有者进程的 ASCII PID（例如 `echo $$ > /tmp/audio_wakelocks/com.example.myplugin.lock`）。
- 保留名称 `TTS`、`MUSIC`、`FILE_PLAY`、`SYSTEM` 供宿主内部使用，插件请使用自己的插件 ID 作为前缀。
- 宿主通过 `inotify` 监听创建/删除/移动事件（50ms 防抖），并每 15 秒扫描一次清理已退出 PID 对应的孤儿锁。
- 进程退出或停止播放时删除对应 `.lock` 文件即可释放。

#### 自动休眠 / 息屏与蓝牙路由恢复

- `AudioDaemonState::PLAYING` 期间，是否抑制自动息屏、系统挂起与无操作自动关机取决于用户开启的 **`screenManager.intelSleepAudioLock`** 设置（未开启时允许息屏以支持锁屏听音）。
- 音频输出路由切换（扬声器 / 模拟耳机 / USB 耳机 / 蓝牙）由 `VolumeGuard` 每 1 秒检测并发出 `volumeGuard.routeChanged` 信号；`AudioDaemon` 会自动执行 `ensureOutput` / `recoverOutput` 恢复宿主输出，亮屏后 `ScreenManager::onScreenOn` 也会延迟 300ms 触发一次恢复。
- 如果外部子进程（如独立的 ALSA/BlueALSA 播放器）自己持有 PCM 句柄，可额外监听 `volumeGuard.routeChanged` 在路由切换后重开自己的输出设备。

---

## 媒体会话（下拉面板音乐控制）

插件自己播放音频（不走宿主播放器）时，通过媒体会话把播放内容上报给宿主，
系统的下拉快捷设置面板就会出现音乐控制区，并能控制播放 / 暂停 / 上一首 / 下一首。

宿主提供了一个 context property `mediaSession`（插件 QML 与应用共用根上下文，直接可用）；
同一时刻只允许一个插件持有会话；没有任何插件会话时，面板自动回落到宿主播放器，
所以不影响原有行为。

### QML 插件用法

会话和 `Connections` 应挂在一个**比页面活得久**的对象上（例如 QML singleton），
原因见 [会话对象要活得比页面久](#会话对象要活得比页面久)：

```qml
import QtQuick 2.12
import com.github.penuniverse 1.0   // 为了使用 MediaSession.Playing 等枚举

QtObject {
    readonly property string pluginId: "com.example.myplugin"   // 与 metadata.json 的 id 一致

    Component.onCompleted: {
        mediaSession.begin(pluginId)
        mediaSession.title = "Song"
        mediaSession.artist = "Artist"
        mediaSession.duration = 180000               // ms，0 表示未知
        mediaSession.position = 0                    // ms，插件只需在开始 / 跳转时校正
        mediaSession.setLyrics("当前歌词行", "翻译")
        mediaSession.playState = MediaSession.Playing
    }

    Connections {
        target: mediaSession
        function onPlayRequested() { /* ... */ mediaSession.playState = MediaSession.Playing }
        function onPauseRequested() { /* ... */ mediaSession.playState = MediaSession.Paused }
        function onNextRequested() { /* ... */ }
        function onPrevRequested() { /* ... */ }
        // 用户按下面板上的停止按钮：停止播放并释放会话（卡片随之消失）
        function onStopRequested() { /* 停止播放 */ mediaSession.end(pluginId) }
        function onSeekRequested(ms) { /* ... */ }
        function onOpenRequested() { /* 打开插件自己的播放页，可选 */ }
        // 被其它插件接管：停止自己的播放即可，不要在这里调 end()
        function onSessionRevoked() { /* 停止播放 */ }
    }
}
```

| 成员 | 说明 |
|---|---|
| `begin(pluginId)` | 声明 / 接管会话，`pluginId` 与 `metadata.json` 的 id 一致；失败返回 false |
| `end(pluginId)` | 属主校验的释放：只有当前属主能结束会话，返回是否真的结束了（被接管的旧属主调用是 no-op） |
| `end()` | 无条件释放会话，兼容旧用法；插件请改用 `end(pluginId)` |
| `active`（只读） | 面板据此选择数据源 |
| `title` / `artist` / `album` / `cover` | 曲目信息，`cover` 可为 URL 或本地路径 |
| `duration` / `position`（ms） | 进度；会话激活且处于播放状态时宿主会自行按 500ms 推进，插件只需在开始 / 跳转时校正 |
| `playState` | `MediaSession.Stopped` / `MediaSession.Playing` / `MediaSession.Paused` |
| `setLyrics(main, trans)` | 当前歌词行，传空串表示没有歌词 |
| 控制信号 | `playRequested` / `pauseRequested` / `toggleRequested` / `nextRequested` / `prevRequested` / `stopRequested` / `seekRequested(ms)` / `openRequested` |

面板顶部的进度条用 `position / duration` 计算；`duration` 为 0 时进度条为空。

### C / C++ 插件用法

导出 `init_plugin_with_media_api`，用注入的 `PluginMediaAPI` 上报状态：

```cpp
PluginMediaAPI* g_media_api = nullptr;
static void* g_session = nullptr;

static void on_media_pause(void* user) { my_player_pause(); }
static void on_media_revoked(void* user) { my_player_stop(); }   // 会话被别的插件接管

extern "C" void init_plugin_with_media_api(PluginMediaAPI* api) {
    g_media_api = api;

    g_session = api->beginSession("com.example.myplugin");
    api->setTrack(g_session, "Song", "Artist", "Album", nullptr);
    api->setDuration(g_session, 180000);
    api->setPosition(g_session, 0);
    api->setLyrics(g_session, "当前歌词行", nullptr);
    api->setPlayState(g_session, PLUGIN_MEDIA_PLAYING);

    PluginMediaCallbacks cbs = { 0 };
    cbs.structSize = sizeof(cbs);
    cbs.onPause = on_media_pause;
    cbs.onSessionRevoked = on_media_revoked;   // 可选
    api->setCallbacks(g_session, &cbs, nullptr);
}
```

| 函数 | 说明 |
|---|---|
| `beginSession(pluginId)` | 返回会话 handle，失败返回 NULL |
| `endSession(handle)` | 释放会话 |
| `setTrack(handle, title, artist, album, cover)` | 每次调用整体替换，NULL 表示该字段为空 |
| `setPlayState(handle, state)` | 取值见 `PluginMediaPlayState` |
| `setPosition` / `setDuration` | 单位 ms |
| `setLyrics(handle, main, trans)` | NULL 表示清空 |
| `setCallbacks(handle, cbs, user)` | 注册控制回调，返回 0 表示成功 |

回调包括 `onPlay` / `onPause` / `onToggle` / `onNext` / `onPrev` / `onStop` / `onSeek` / `onOpen`，
以及可选的 `onSessionRevoked`（会话被别的插件抢走时触发，此时 handle 已失效，不需要再 `endSession()`）。
后者是最后一个字段，按 `structSize` 兼容追加，留 NULL 或旧宿主不认识都不影响其它回调。

`PluginMediaAPI` / `PluginMediaCallbacks` 都以 `structSize` 开头，向后兼容；
所有函数可从任意线程调用，宿主会自行 marshal 到 UI 线程，但回调在 UI 线程执行，
回调里不要做阻塞操作。

### 会话生命周期与卡片可见性

下拉面板的音乐卡片可见性就是 `mediaSession.active`（有插件会话时用插件数据，否则回落宿主播放器），
所以只要会话还 active —— **包括 `playState = Stopped`** —— 卡片和续播入口就一直在：

- **用户按下面板停止按钮**（`stopRequested`）：停止播放并 `end(pluginId)`，卡片消失，符合按钮语义。
- **播放自然结束 / 暂停**：只把 `playState` 置成 `Stopped` / `Paused`，**不要** `end()`。卡片会保留，
  用户可以一键续播。宿主没有“空闲自动过期”，何时真正结束由插件决定（例如用户离开你的播放页时）。
- **被接管**（QML 的 `sessionRevoked` / C ABI 的 `onSessionRevoked`）：停止自己的播放，不要调用 `end()`。
  宿主会在广播接管通知期间忽略无条件 `end()`，但插件应改用 `end(pluginId)`，它对非属主调用天然是 no-op。
  C 插件被接管后 handle 立即失效，后续上报会被丢弃，所以那里是停止播放的唯一信号。

`end()` 之后卡片立即消失、控制信号也不再送达，所以“播放结束后还想留一个续播入口”的唯一办法是
保留会话（只置 `Stopped`），而不是先 `end()` 再想办法找回入口。

插件被禁用或卸载时，`PluginManager` 会自动调用 `releaseFor(pluginId)` 释放它持有的会话。

### 会话对象要活得比页面久

插件页由 `YDynamicPageStack` 装载，`backButtonClicked` 后页面会被 `destroy()`（见
`commons/YDynamicPageStack.qml` 的 `registerPage`）。因此 `Connections { target: mediaSession }`
以及会话状态（当前曲目、播放列表、控制回调）**不能挂在页面根对象上**，否则用户一返回，
下拉面板上的控制就全部失效了。把这些放进 QML singleton 或其它比页面长寿的对象里。

C ABI 插件没有这个限制，但 `beginSession` / `endSession` 仍需成对管理。

---

## 崩溃自愈

`PluginManager` 在加载 `.so` 前会创建一个 `.loading` 标记文件。如果加载过程中进程崩溃，下次启动时发现 `.loading` 文件存在，框架会认为该插件导致了崩溃，自动将其禁用（写入 `.disabled`）并删除 `.loading`。

这意味着：
- `init_plugin` 中的崩溃（包括全局对象构造函数）会触发自动禁用。
- 如果插件在 `init_plugin` 返回后才崩溃（例如在 detour 函数中），`.loading` 已被删除，不会触发自愈。

---

## 构建插件

插件是独立的 CMake / xmake 项目，不在 PenMods 主仓库内构建。

### 工具链要求

- 目标架构：`aarch64-linux-gnu`（ARM64）
- ABI：glibc 2.27（与设备一致，避免使用更新的 glibc 符号）
- C++ 标准：C++14 或以上
- 推荐工具链：Zig（`zig c++ --target=aarch64-linux-gnu.2.27`）或标准 `aarch64-linux-gnu-g++`

### 编译选项

```sh
# 以 Zig 工具链为例
zig c++ \
    -target aarch64-linux-gnu.2.27 \
    -shared -fPIC \
    -std=c++17 \
    -O2 \
    -I /path/to/PluginSDK \
    src/myplugin.cpp \
    -o libmyplugin.so
```

关键标志：
- `-shared -fPIC`：输出共享库
- `-ldl`：`PENMODS_HOST_API_LEVEL()` / `dlsym` 探测宿主 API 等级（不链接也能工作，会退化为 API 1）
- `-Wl,--no-undefined`：检查未解析符号（推荐）
- `-Wl,-z,defs`：同上，更严格

### Qt 依赖

如果插件使用 `QQmlEngine*`（在 `attach_engine` 中），需要链接 Qt 头文件。使用与 PenMods 相同的 Qt sysroot：`aarch64-linux-qt-5.15.2`。

不建议在插件中直接链接 `libQt5Core.so` 等 Qt 库——这些库已在主进程中加载，`dlopen` 时会自动共享，无需重复链接。只需引入头文件即可。

---

## 安装与调试

### 安装

```sh
# 创建插件目录
adb shell mkdir -p /userdisk/PenMods/plugins/com.example.myplugin

# 推送文件
adb push metadata.json /userdisk/PenMods/plugins/com.example.myplugin/
adb push libmyplugin.so /userdisk/PenMods/plugins/com.example.myplugin/

# 重启主进程使插件生效
adb shell killall YoudaoDictPen
```

### 查看日志

`PluginManager` 通过 spdlog 输出详细日志，关键词包括：

```
Found plugin: My Plugin (ID: com.example.myplugin, Enabled: true)
init_plugin() called for com.example.myplugin
attach_engine() called for com.example.myplugin
Hook API initialized for plugin: com.example.myplugin
```

失败情形：
```
No init_plugin symbol in /userdisk/.../libmyplugin.so   ← 缺少必须符号
Failed to load SO: ...                                   ← dlopen 失败，检查依赖和架构
Plugin com.example.myplugin crashed during last startup. Auto-disabling.  ← 触发崩溃自愈
```

### 手动禁用 / 重新启用

```sh
# 禁用
adb shell touch /userdisk/PenMods/plugins/com.example.myplugin/.disabled

# 重新启用
adb shell rm /userdisk/PenMods/plugins/com.example.myplugin/.disabled
```

重启主进程后生效。也可以通过 UI 中的插件管理页面操作，底层调用的是 `pluginManager.setPluginEnabled(id, bool)`。

---

## QML 侧插件管理 API

QML context property `pluginManager`（类型 `QmlPluginWrapper`）暴露以下接口：

| 方法 | 说明 |
|------|------|
| `getPluginCount() → int` | 已发现的插件数量 |
| `getPluginInfo(index) → object` | 返回插件信息对象（见下表） |
| `setPluginEnabled(id, bool) → bool` | 启用或禁用插件 |
| `uninstallPlugin(id)` | 卸载并删除插件目录 |
| `requestPluginList()` | 重新扫描插件目录 |

`getPluginInfo` 返回的对象字段：

| 字段 | 类型 | 说明 |
|------|------|------|
| `id` | string | 插件 ID |
| `name` | string | 插件名 |
| `description` | string | 简介 |
| `version` | string | 版本号 |
| `author` | string | 作者 |
| `enabled` | bool | 是否已启用（用户偏好） |
| `loaded` | bool | 是否实际在运行（`enabled && 加载成功`） |
| `incompatible` | bool | 插件要求的 API 等级高于当前宿主（不加载、不写 `.disabled`） |
| `incompatibleReason` | string | 不兼容原因（可直接展示给用户），兼容时为空串 |
| `minApiLevel` | int | 插件在 `metadata.json` 声明的 `min_api_level`（缺省 `1`） |
| `icon` | string | 图标路径或内置图标名 |
| `mainQmlUrl` | string | QML 入口的 `file://` URL |

`enabled` 与 `loaded` 的区别：`enabled=true, loaded=false` 表示插件已启用但加载失败或宿主不兼容（可在 UI 中显示警告）。`incompatible=true` 时 `loaded` 恒为 `false`，`enabled` 保留用户的开关偏好。

信号 `pluginListUpdated()` 在插件列表变化时触发，UI 应监听此信号刷新列表。

---

## 常见问题

**Q: `querySymbol` 返回 `nullptr`，符号名称看起来是对的。**

SymDB 从主程序的 `.symtab` 解析符号。如果主程序以 strip 版本部署，`.symtab` 可能不存在（只有 `.dynsym`）。请用 `readelf -s YoudaoDictPen` 确认符号存在，或改为查询 `.dynsym` 中的导出符号。也可以在 IDA Pro 中直接取地址并用 `PEN_HOOK_ADDR` 宏硬编码。

**Q: `attach_engine` 没有被调用。**

确认函数名拼写无误（`attach_engine`，全小写下划线）且在 `extern "C"` 块中。用 `nm -D libmyplugin.so | grep attach` 验证符号是否导出。

**Q: 插件加载后主程序崩溃，重启后变成禁用状态。**

触发了崩溃自愈机制。在 `init_plugin` 或全局对象构造函数中发生了崩溃。用 `adb logcat` 或 `/userdata/PenMods/penmod.log` 查看崩溃原因。修复后删除 `.disabled` 文件重新启用。

**Q: 插件管理器里插件显示「不可用：需要 PenMods 插件 API N」，开关也点不动。**

插件 `metadata.json` 的 `min_api_level` 高于当前宿主提供的 API 等级。升级 PenMods 到支持该等级的版本后插件会自动恢复，不需要手动改 `.disabled`。如果插件不应要求这么高，把 `min_api_level` 降到实际最低依赖，并对可选功能用 `mod.pluginApiLevel` / `typeof xxx !== "undefined"` 做降级。

**Q: `init_plugin_with_hook_api` 里读 `hook_api->abiVersion` 或 `structSize` 在旧宿主上得到垃圾值/崩溃。**

API 1 旧宿主注入的 `PluginHookAPI` 只有 16 字节，没有这两个字段，读取即越界。用 `PENMODS_HOST_API_LEVEL() >= 2` 判断宿主等级，或直接使用 SDK 已内置判断的 `PLUGIN_HOOK_EX` / `PLUGIN_UNHOOK*` 宏。

**Q: Detour 函数中可以调用 Qt API 吗？**

可以。主进程已经加载了 Qt，插件可以直接使用 Qt 类型。但要注意线程安全——`QObject` 和大多数 Qt GUI 操作必须在主线程执行。
