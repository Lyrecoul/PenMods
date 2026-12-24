# external/ffmpeg-player —— 上游代码与本仓库的改动

本目录是 [`Haikure/ffmpeg-player`](https://github.com/Haikure/ffmpeg-player) 的 **vendor 副本**
（面向 RK3326 / AArch64 / Qt 5.15 的 QML 视频播放器插件），用来给 PenMods 提供
「画在 Qt 场景图里」的视频播放能力（跟随左右手旋转、画面内控件、ASS/LRC 字幕）。

- 上游版本: **v1.0.7**（commit `e6bfb92`，tag `v1.0.7`），新增 `videoOutputEnabled` 支持仅音频后台播放。
- 同步状态: `src/`、`examples/`、`patches/` 与 `CHANGELOG.md` 已与上游 **v1.0.7**（`ce30498` / `e6bfb92`）同步，保留 PenMods 构建适配、README 集成说明与设备库。
- 许可: **GPL-3.0**（与 PenMods 的 GPL-3.0-only 兼容）
- 可行性分析、设备实测与坑位记录: [`doc/FFMPEG_PLAYER_ANALYSIS.md`](../../doc/FFMPEG_PLAYER_ANALYSIS.md)

```
external/ffmpeg-player/
├── xmake.lua          上游工程文件（已做少量适配，见下）
├── patches/           上游对 FFmpeg 3.4.8 的补丁（构建时按文件名顺序应用）
├── src/               插件实现（header-only）+ src/qml/qmldir
├── examples/          上游的宿主接入示例（Player.qml 等，可作 PenMods 播放页参考）
└── external/
    ├── alsa-lib-1.1.5/include/   ALSA 头文件
    ├── rkmpp/                    Rockchip MPP / libdrm 头文件 + 本地 pkg-config
    └── dictpen/                  从设备拉取的 libasound / libdrm / librockchip_mpp
                                  （**git 里是符号链接**，zip 下载会退化成文本文件）
```

## 上游 v1.0.1 相对 v1.0.0 的改动

同步自上游 4 个 commit（`48ca849..62905fb`）：

| 上游 commit | 内容 | 对 PenMods 的影响 |
|---|---|---|
| `6ce356c` fix(audio): preserve playback continuity during rate changes | 变速不再 `seek()` 重定位。新增 `src/AudioTimeline.hpp`（按倍速分段的待播 PCM 时间线）；`Clock` 由 `pts_drift` 改为 `last_pts + last_updated`，新增 `SetAudioClock()`；`AudioTempo::SetRate()` 用 `avfilter_process_command("tempo")` 在原滤镜实例上换速；音频线程在 PCM 输出边界切倍速，纯视频才立即切；`AudioDevice` 用 `fed_frames_`/`released_frames_` 精确报告延迟，`Read()` 带回 generation | **QML API 未变**（`playbackRate`/`boostRate`/`beginBoost()`/`endBoost()` 都在），`ExternalPlayerEmbedded.qml` 无需改。行为变化：切倍速不再跳转、`endBoost()` 总是回到 1.0x、变速不变调 |
| `2c72e00` build(deps): preserve OpenSSL cross-compilation flags | 自带一份 `ffplayer-openssl3` 包（`set_base("openssl3")` + 自定义 `on_install`），把 `buildenvs` 的 `CFLAGS`/`ASFLAGS` 显式传给 make，不再依赖 xmake-repo 的 openssl3 配方 | PenMods 只把版本钉在本地仓库有的 `3.5.6`；包名变化会新建一份 OpenSSL 安装 |
| `4c31f0f` fix(build): refresh FFmpeg dependency compatibility | ffmpeg 包的依赖由 `openssl3` 改名到 `ffplayer-openssl3`，并加 `set_policy("package.librarydeps.strict_compatibility", true)`（依赖名/配置变化后不复用旧安装记录） | ffmpeg 包哈希变化 → **旧缓存变体不再复用，需重编一次 FFmpeg** |
| `62905fb` fix(example): improve player controls | 仅 `examples/Player.qml`：缩放/关闭按钮加按下底色、去掉进度条 `bottomMargin` | 示例文件，宿主未引用，无影响 |

## 上游 v1.0.2 相对 v1.0.1 的改动

完整变更：[v1.0.1...v1.0.2](https://github.com/Haikure/ffmpeg-player/compare/v1.0.1...v1.0.2)。此版本包含：

| 上游 commit | 内容 | 对 PenMods 的影响 |
|---|---|---|
| `06c6e8f` feat(video): add adaptive downsampling and pin OpenSSL 3.5.6 | 按源视频尺寸、显示尺寸和设备像素比进行自适应降采样，并将 FFmpeg 的静态 OpenSSL 依赖固定为 `ffplayer-openssl3 3.5.6` | 改善高分辨率视频缩小后的画质；双方依赖版本一致 |
| `8ee79cc` fix(video): handle sampling mode switches | 新增 `VideoPlayer.downsamplingEnabled`，修复缩放和暂停状态下切换采样模式时的渲染问题 | `ExternalPlayerEmbedded.qml` 可在缩放时关闭降采样与平滑过滤 |
| `0542f84` ci: add FFmpegPlayer release workflow | 增加上游发布构建工作流 | 不影响 PenMods 集成 |
| `4986bed` fix(ci): build host qmake for Qt SDK | 修复上游 Qt SDK 环境下的 qmake 构建 | 不影响 PenMods 集成 |

## 上游 v1.0.3 相对 v1.0.2 的改动

完整变更：[v1.0.2...v1.0.3](https://github.com/Haikure/ffmpeg-player/compare/v1.0.2...v1.0.3)。

`d7733e3` 将纹理过滤与多点降采样解耦：关闭 `downsamplingEnabled` 后，GL 与 CPU 回退仍按 `smooth` 选择线性或最近邻过滤。
示例改为 `downsamplingEnabled: !zoomMode`、`smooth: true`，缩放时以原始纹理做双线性采样；普通模式保持原有降采样行为。
PenMods 的 `qrc_qml.h` 同步纳入对应页面适配。此版本未更改构建配方、依赖、`patches/` 或设备库。

## 上游 v1.0.5 相对 v1.0.3 的改动

完整变更：[v1.0.3...v1.0.5](https://github.com/Haikure/ffmpeg-player/compare/v1.0.3...v1.0.5)。

| 上游 commit | 内容 | 对 PenMods 的影响 |
|---|---|---|
| `c053ced` feat(player): improve buffering, seeking, and A/V sync | 引入共享压缩包缓存、初始缓冲、后台预取、缓冲状态、网速统计和视频单独恢复；补充变速滤镜源进度与视频减负逻辑 | 同步 `src/` 新增缓存/缓冲实现和 QML 属性，完整重编插件 |
| `908e9d7` fix(ffmpeg): prevent audio-only seek crash | 初始化 FFmpeg seek 索引位置变量，避免纯音频文件 seek 后负数索引越界 | 对应补丁归位为 `patches/0011-avformat-init-seek-positions.patch`，`network_revision` 使用 10 |
| `b98a8ea` chore(release): release v1.0.5 | 发布 v1.0.5 及更新日志 | PenMods vendor 文档与 changelog 同步到 v1.0.5 |

同步包含 `patches/0008-network-byte-counter-and-seek-reset.patch`、`0009-hls-backward-seek-prefix.patch`、`0010-atempo-source-timestamps.patch` 和 `0011-avformat-init-seek-positions.patch`。原 PenMods 本地编号为 `0008` 的 seek 补丁内容未丢失，只按完整补丁序列重命名为 `0011`。

## 上游 v1.0.6 相对 v1.0.5 的改动

完整变更：[v1.0.5...v1.0.6](https://github.com/Haikure/ffmpeg-player/compare/v1.0.5...v1.0.6)。

| 上游 commit | 内容 | 对 PenMods 的影响 |
|---|---|---|
| `31e0a3c` fix(player): avoid blocking UI during playback shutdown | 播放会话与字幕加载线程异步退出，隔离失效回调，并允许取消解码 | 停止、换源和关闭页面时不再在 GUI 线程等待工作线程 |
| `98acbae` fix(player): align subtitles to physical screen pixels | 根据场景变换和设备像素比生成字幕纹理并对齐位置 | 改善缩放、旋转及高 DPI 下的字幕显示，暂停时也跟随变换更新 |
| `fbe91cf` fix(player): defer frame cleanup during playback shutdown | 关闭时将视频帧释放交给清理线程，增加按需启用的耗时诊断 | 减少硬解缓冲释放对页面返回的阻塞；可定位 GUI 与场景图停顿 |
| `9ffe988` chore(release): release v1.0.6 | 更新本次发布日志 | CHANGELOG 只包含 v1.0.5 → v1.0.6 的内容 |

本次新增 `PlaybackLifecycle.hpp`、`PlaybackSession.hpp`、`ShutdownTrace.hpp` 和 `ShutdownEventProbe.hpp`。
QML 接口、示例、FFmpeg 补丁、依赖及设备库均未变化，PenMods 的 `network_revision` 保持 10；必须全量重编插件。
关闭诊断默认关闭，设置 `FFPLAYER_SHUTDOWN_TRACE=1` 可启用耗时日志；只有显式定义
`FFPLAYER_SHUTDOWN_DIAGNOSTICS` 的诊断构建才安装应用事件探针并写入 `/tmp/ffplayer-shutdown.log`。

## 上游 v1.0.7 相对 v1.0.6 的改动

完整变更：[v1.0.6...v1.0.7](https://github.com/Haikure/ffmpeg-player/compare/v1.0.6...v1.0.7)。

| 上游 commit | 内容 | 对 PenMods 的影响 |
|---|---|---|
| `ce30498` feat(player): add videoOutputEnabled for audio-only playback | 新增 `VideoPlayer.videoOutputEnabled`、`PacketCache::DiscardVideoUpTo()`/`Wake()` 与 `PlaybackSession` 仅音频播放路径，并修复异步打开阶段的 `has_audio_` 数据竞争 | `ExternalPlayerEmbedded.qml` 绑定 `videoOutputEnabled: !backgroundMode && !scanSuspended`，实现后台听视频与扫描挂起时的低开销音频播放；同步后须全量重编插件 |
| `e6bfb92` chore(release): release v1.0.7 | 更新 v1.0.7 发布日志 | PenMods vendor 文档与 `CHANGELOG.md` 同步到 v1.0.7 |

- `src/FFmpegVideoPlayerQml.hpp`：新增 `VideoPlayer.videoOutputEnabled`（默认 `true`）；关闭且存在音轨时清除 `ItemHasContents` 以释放场景图纹理与持有的 `AVFrame`、停用字幕叠加与 `frameReady` 重绘，并在缓冲统计与 `buffer_hold_` 判定中跳过视频轨。
- `src/PacketCache.hpp`：新增 `DiscardVideoUpTo()`、`Wake()`、`Wait(timeoutMs)`，并在 `Push()` 触及容量上限由 `false` 变为 `true` 时广播 `changed_.notify_all()`，避免仅音频播放期间视频包背压阻塞音频。
- `src/PlaybackSession.hpp`：新增 `video_output_enabled_`、`workers_started_` 与 `setVideoOutputEnabled()`；关闭视频输出时冲洗视频解码器并按音频时钟丢弃未读视频包，seek 完成判定与 EOF 排空不阻塞在视频轨；恢复视频输出默认等待下一关键帧以保持音频连续（调用方也可立即 `seek(position)` 换取瞬间出画）。`workers_started_` 避免异步打开阶段并发读取 `has_audio_` 的数据竞争。

本次未改动 FFmpeg 补丁、依赖或设备库，PenMods 的 `network_revision` 保持 `10`（与上游 `12` 一致地未新增补丁）；同步 `src/` 后仍必须全量重编插件（`VideoPlayer` 对象布局有变化）。

## 与上游的差异

以下差异以上游 **v1.0.7** 的独立工程为参照。
`xmake.lua` 仍保留 PenMods 的集成适配，与上游独立工程的版本不同：

| 改动 | 原因 |
|---|---|
| 去掉文件级 `add_rules("mode.debug","mode.release")`；把 `set_languages("c11","c++17")`、`set_optimize("fastest")`、`set_warnings("all","error")` 移进 target 作用域 | 本文件现在由根工程的 `includes()` 载入，文件级设置会污染 PenMods 自己的 target（它是 c++23、且不能把警告当错误） |
| target 内加 `set_pcxxheader()` | 根工程给所有 target 预设了 PCH `src/base/Base.h`，插件不该用它 |
| 所有 `os.scriptdir()` / 相对路径 → `path.join(os.projectdir(), "external", "ffmpeg-player", …)` | 被 `includes()` 载入后，相对路径的基准是根工程目录 |
| `network_revision` 当前为 `10`（独立上游为 `12`） | 该字段参与 ffmpeg 包哈希；PenMods 在 v1.0.5 同步时已更新补丁并使旧变体失效，v1.0.6 未更改补丁或依赖，继续复用同一套静态包 |
| 文件开头加"默认跳过"开关：没有 `PENMODS_WITH_PLAYER=1` 就 `return`，连 `add_requires` 都不声明 | CI 与只编 libPenMods.so 的人不必为一个 40 分钟的依赖链（FFmpeg/OpenSSL3/libass/harfbuzz→meson→python）和容器里的 `unzip`/`perl` 买单；`xmake build` 仍会成功（插件被跳过并打印一行提示） |
| `rkmpp = has_device_libs(...)` → `rkmpp = use_rkmpp`（设备库存在即开启；`PENMODS_FFMPEG_PLAYER_SW=1` 可强制软解） | 保留原语义、去掉隐式行为；不用 xmake option 是因为本机 xmake 在工程加载阶段 `get_config()` 读不到 CLI 传进来的值（实测为 nil） |
| moc 实现头依赖与生成文件路径使用 `external/ffmpeg-player/src/` | 修正 vendor 工程的路径基准，使实现头变化时两个 moc 对象的失效规则指向实际文件 |
| target 加载时显式补充 FFmpeg/libass 的 include 目录 | 确保重建的 moc 编译单元能找到依赖头文件 |

双方现在都使用 `ffplayer-openssl3 3.5.6`，相对原发布基线的版本调整已随 v1.0.2 进入上游，不再属于当前差异。

当前 `src/` 与 `examples/` 已与上游 v1.0.7 同步。此前保留的 v1.0.3 过滤适配包括：

- `VideoRenderNode.hpp`：原有自适应缩小采样，以及缩放时的独立单次采样材质、纹理过滤切换与 CPU 暂停帧保留。
- `FFmpegVideoPlayerQml.hpp`：默认开启的 `downsamplingEnabled` 与继承属性 `smooth` 的更新通知。
- `examples/Player.qml`：缩放状态绑定 `downsamplingEnabled`，保持 `smooth: true`。

从上游 v1.0.6 更新这些文件时，无需再次套用上述修复。关闭诊断使用上游正式实现，发布构建不定义 `FFPLAYER_SHUTDOWN_DIAGNOSTICS`。

v1.0.2 过滤修复的设备测量见 [`doc/FFMPEG_PLAYER_FILTER_PERFORMANCE.md`](../../doc/FFMPEG_PLAYER_FILTER_PERFORMANCE.md)；其中缩放组使用最近邻，不能作为 v1.0.3 双线性缩放的性能结果。下面的画质记录描述原有普通模式降采样，本轮保持其采样数量、位置和颜色转换。

原 v1.0.1 只做一次 `GL_LINEAR` 采样且没有 mipmap：视频分辨率高于屏幕时，每个输出像素只采
2×2 纹素，高频折叠成摩尔纹——1080p 缩到 302×170 实测高频能量是正确缩放的 **13 倍**，
观感像整幅画面被"锐化"（360p 只缩小 2.1 倍，所以以前没被发现）。
已进入上游 `06c6e8f` 的降采样改动：把 `GlVideoMaterial`/`GlVideoShader` 的片元着色器改为按模式动态拼接，
缩小时沿 footprint 做 **N×N 加权抽样**（N = 缩小倍数，上限 External 8 / NV12 6 / I420 5，
放大时 `taps=1` 走原来的单次采样），并在 `GlVideoNode::UpdateTapParams()` 里由
`纹理尺寸 / 显示尺寸(devicePixel)` 算出 N 与抽样间距。保留 dma-buf 零拷贝与硬解。
参数变化时会打一行 `Video downsample: taps=…x… source=…x… display=…x…` 便于现场确认。

- 原有降采样段落的 `// PENMODS PATCH` 注释保留其来源，不代表当前仍是尚未回传的本地补丁。
- 实测（同一素材，拉普拉斯方差作高频指标，画面区 302×170）：1080p 修改前 **88 620** → 修改后
  **5 877**（`taps=7×7`；理想面积平均 6 739、设备上的 mpv/swscale 4 719）；720p 67 429 → 6 627（`taps=5×5`）；
  360p 62 851 → 14 772（`taps=3×3`）；256×144 放大时 `taps=1×1`，与上游单次采样相关性 0.992（无回归）。
- `FFPLAYER_GL=0` 仍可退回 CPU RGBA 路径。CPU 普通模式
  保持 swscale 先缩到显示尺寸，关闭降采样时改用原尺寸转换，显示过滤由 `smooth` 独立控制。

构建（`xmake f` / `xmake build` 会自动装依赖，不需要 `xmake require`）：

```sh
# 本子工程默认不参与工程解析（依赖链很重，见下表），需要 PENMODS_WITH_PLAYER=1 显式开启
PENMODS_WITH_PLAYER=1 xmake f -c <原有配置...> -y
PENMODS_WITH_PLAYER=1 xmake build ffmpegplayerplugin   # 产物 build/<plat>/<arch>/<mode>/qml/FFmpegPlayer/

# 只出纯软解版本（不链接 MPP/DRM）：
PENMODS_FFMPEG_PLAYER_SW=1 xmake f -c <原有配置...> -y && xmake build ffmpegplayerplugin
# 或者直接让 external/dictpen/librockchip_mpp.so.1 + libdrm.so.2 不存在
```

> ⚠️ 不要在 PenMods 工程里跑 `xmake require ffmpeg`（上游 README 这么写是因为它只在
> 自己的工程里构建）：该命令按 **recipe 默认值**（`network_revision = 10`、`rkmpp = false`）
> 再装一个 ffmpeg 变体，紧接着的 `xmake build` 就会链接这个软解变体，
> 表现为"配置里明明开了硬解，产物却没有 librockchip_mpp"。`xmake f` / `xmake build` 本身
> 已会按工程配置自动安装依赖，不需要 `xmake require`。

## ⚠️ 纯音频 seek 崩溃与 0011 补丁（务必保留）

issue #29：没有视频轨的文件（例如 flac 改名成 `.mp4`）拖动进度条时，**seek 成功后继续播放会在
`ff_seek_frame_binary()` 里段错误**（`unhandled level 0 translation fault`，故障地址 = 堆指针 + 0x17FFFFFFE8）。
有视频轨的文件不触发。

根因在 vendored 的 FFmpeg 3.4.8 源码，不在播放器线程时序里：

```c
int64_t av_uninit(pos_min), av_uninit(pos_max), pos, pos_limit;
...
index = av_index_search_timestamp(st, target_ts, flags & ~AVSEEK_FLAG_BACKWARD);
av_assert0(index < st->nb_index_entries);
if (index >= 0) { pos_max = e->pos; ts_max = e->timestamp; pos_limit = pos_max - e->min_distance; }
...
pos = ff_gen_search(s, stream_index, target_ts, pos_min, pos_max, pos_limit, ...);
```

`av_uninit(x)` 在 clang/zig 下展开成 `x`（只有 GCC 才是 `x=x`），所以第一次查找失败或第二次查找返回
`-1` 时，`pos_min`/`pos_max` 是**真正未初始化**的，却仍然作为实参传给 `ff_gen_search()`——这本身就是
C 未定义行为，优化器因此有权认为"`index < 0` 的那条路径不可能发生"，把 `if (index >= 0)` 整个删掉。
编译结果里于是就变成：

```
cmp w0, w26        ; av_assert0(index < nb_index_entries)
b.ge  <abort>
umaddl x8, w0, #24, x25   ; 直接 &st->index_entries[index]，w0 = -1 时按无符号扩展
ldp   x26, x25, [x8]      ; ← 崩溃点（0x17FFFFFFE8 = 4294967295 * 24）
```

纯音频文件缺少视频索引项，第二次（向后）查找会返回 `-1`，因此只有它们踩到这条路径。

`patches/0011-avformat-init-seek-positions.patch` 把这两个变量初始化成 `0`，消除 UB 后编译器重新生成
`tbnz w0, #31` 的负数分支，越界读取不再执行。**验证方法**（不需要设备，几分钟）：

```sh
# 取 FFmpeg 3.4.8 源码，打补丁前后各编译一次 libavformat/utils.c，比较反汇编
zig cc -target aarch64-linux-gnu.2.27 -Os -fno-sanitize=all -c libavformat/utils.c
aarch64-linux-gnu-objdump -d libavformat/utils.o | sed -n '/<ff_seek_frame_binary>:/,/^$/p'
# 打补丁前：umaddl 前只有 cmp w0,w26 / b.ge，没有符号位检查 → 会崩
# 打补丁后：多出 tbnz w0, #31 → 负数索引被跳过
```

已实测：未打补丁的源码用本工程的 zig/arm64 配置编译，机器码与设备上出问题的
`libffmpegplayerplugin.so`（`build/linux/arm64-v8a/release/`，SHA-256 `d5ea7374…`）逐条一致，
因此这不是猜测而是可复现的编译结果。

- `network_revision` 当前为 10：该字段参与 ffmpeg 包哈希，升级后旧的（有缺陷的）静态包不会被复用。
- 改动只在宿主构建时生效，**必须重新编译 ffmpeg 依赖包**（`PENMODS_WITH_PLAYER=1 xmake f -c ...` 之后
  `xmake build ffmpegplayerplugin`），只重编插件本身仍然链接旧的 `libavformat.a`。
- `tools/test_ffmpeg_seek_patch.py` 断言补丁存在、`network_revision` 已升级；给出 FFmpeg 3.4.8 源码路径
  （`PENMODS_FFMPEG_SRC`）时还会真的打补丁并检查负数分支。

## ⚠️ 硬解与宿主门控（务必保留）

出厂固件的设备树把 VPU 关掉了（`/proc/device-tree/vpu_combo` = `disabled`），
此时 **厂商 MPP 会在 `mpp_init()` 里段错误**（`PC is at 0x0`），而 MPP 的能力预检
`mpp_check_support_format()` 仍然返回 0，所以进程内的播放器会直接崩掉整个宿主。
宿主的对策在 [`src/mod/Mod.cpp`](../../src/mod/Mod.cpp)：启动时如果没有
`/dev/vpu_service` 就 `qputenv("FFPLAYER_HWDEC","0")`，让插件走软解。

- 内核/设备树启用 VPU（`vpu_combo.status = "okay"`）之后，门控自动放行，插件会使用
  `h264_rkmpp`/`hevc_rkmpp`，`hardwareDecoding` 变为 true。
- 在任何**其它**进程里加载本插件（例如用 `qmlscene` 做冒烟测试）也必须自己设
  `FFPLAYER_HWDEC=0`，否则同样会崩。
- 注意设备上 `adbd` 的环境里可能已经带着 `FFPLAYER_HWDEC=0`（本次实测的机器就是），
  从 `adb shell` 起的进程会被它影响。

## 与上游同步

在 PenMods 根目录执行，`<upstream>` 指向上游 v1.0.6 的检出目录。先预览源码、示例和补丁的变化：

```sh
rsync -rlpc --dry-run --itemize-changes \
  <upstream>/src/ external/ffmpeg-player/src/
rsync -rlpc --dry-run --itemize-changes \
  <upstream>/examples/ external/ffmpeg-player/examples/
rsync -rlpc --dry-run --itemize-changes <upstream>/patches/ external/ffmpeg-player/patches/
```

核对后移除 `--dry-run` 执行同步，再审阅 `git diff`。这些命令仅同步 `src/`、示例和补丁，不删除目标额外文件，
也不覆盖 PenMods 的 `xmake.lua`、`UPSTREAM.md` 或本地构建产物。上游删除或重命名文件时，按差异单独处理。

`xmake.lua` 按上面的差异表单独合并：先比较旧、新上游版本，确认构建或依赖变化，再应用到 PenMods 的适配版本。
保留 `PENMODS_WITH_PLAYER` 门控、`path.join(os.projectdir(), …)` 路径基准、软解开关与 moc 构建适配。
向独立上游回传代码时同样保留其独立工程的 `xmake.lua`，不要整份互相覆盖。
`patches/` 与 `external/` 在上游确有变更时另行核对；v1.0.3 → v1.0.5 同步包含 `0008` 至 `0011` 四个补丁，本次 v1.0.5 → v1.0.6 没有新增补丁。
若同步源是尚未包含回传修复的旧 tag 或提交，应先比较上述三个文件，保留当前共享实现。

## 构建与验证

```sh
PENMODS_WITH_PLAYER=1 xmake f -c --qt="<Qt 5.15.2 安装目录>" --arch=arm64-v8a \
  --build-platform=YDP02X --target-channel=dev --toolchain=zig -m release -vD \
  --cross=aarch64-linux-gnu.2.27 --force-debug-log=false -y
PENMODS_WITH_PLAYER=1 xmake build ffmpegplayerplugin
```

换依赖之后（例如 v1.0.0 → v1.0.1 的 `openssl3` → `ffplayer-openssl3`）第一次构建会重新下载/编译
OpenSSL 3.5.6 并重编 FFmpeg（约 3 min）；之后只改 `src/` 时，`xmake build ffmpegplayerplugin`
只重编插件本身（约 15 s）。

### ⚠️ 同步 `src/` 后必须全量重编插件

`moc_FFmpegPlayerPlugin.cpp.o` 由 `FFmpegPlayerPlugin.hpp` 生成——v1.0.2 改动了它间接包含的
`FFmpegVideoPlayerQml.hpp`，xmake 的增量依赖可能不重编它。结果就是一个 **混编 `.so`**：
同一个 `VideoPlayer` 在两个编译单元里布局不同（当前版本的 `Clock` 多了一个
`AudioTimeline` 成员）。

实测（2026-10-11，v1.0.0 → v1.0.1）：混编产物在 QML 创建 `VideoPlayer` 的瞬间
`libc++abi: terminating` + `Aborted`，**直接带走宿主进程**（对照：把 `src/` 全量重编后同一份源码
播放正常）。所以同步上游 `src/` 或依赖之后，先删掉插件的对象文件再编：

```sh
rm -rf build/.objs/ffmpegplayerplugin build/.gens/ffmpegplayerplugin \
       build/linux/arm64-v8a/release/libffmpegplayerplugin.so \
       build/linux/arm64-v8a/release/qml/FFmpegPlayer
PENMODS_WITH_PLAYER=1 xmake build ffmpegplayerplugin     # 期望看到 3 个 compiling 单元
```

注意 `xmake f -c` **只清配置缓存，不清 `build/` 里的对象文件**，不能用来代替上面的删除。
