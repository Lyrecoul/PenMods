# FFmpegPlayer 更新日志

## v1.0.7

完整变更：[v1.0.6...v1.0.7](https://github.com/Haikure/ffmpeg-player/compare/v1.0.6...v1.0.7)

### 改进

- 新增 `VideoPlayer.videoOutputEnabled` 属性（默认 `true`），支持有音轨媒体在后台或隐藏画面时关闭视频解码、场景图渲染与字幕绘制，仅保持音频连续播放，降低 CPU 与渲染开销。
- 在共享压缩包缓存中增加按播放进度丢弃未读视频包的能力（`DiscardVideoUpTo`）及容量上限唤醒，防止仅音频播放期间视频缓存背压导致音频停滞或死锁。
- 关闭视频输出时同步释放场景图绘制节点（清除 `ItemHasContents`）与待显示帧，并在缓冲统计、seek 完成判定与片尾排空中跳过未启用的视频轨。
- 重新开启视频输出时支持无音频打断地追随下一关键帧恢复画面，也支持由调用方配合 `seek(position)` 立即重建当前位置画面。

### 修复

- 修复异步打开媒体期间切换 `videoOutputEnabled` 可能与打开线程并发读取 `has_audio_` 的数据竞争。
