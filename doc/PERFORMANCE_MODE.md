# Performance mode on YDP02X

Open **更多设置 → 系统 → 系统微调** (More settings → System → System tweaks). The **性能** (Performance) section sits directly above **内存** (Memory). Toggle **性能模式** to apply the setting immediately. It defaults to off and persists across restarts in `battery.performance_mode` (0 or 1). Keeping the screen on with this mode enabled can increase power use and heat.

## Frequency limits

The controller requests CPU and GPU minimum frequencies on compatible RK3326 devices. It works with the CPU's existing `interactive` or `ondemand` governor and leaves governors, maximum frequencies, voltage and thermal protection unchanged. For each mode, it selects the highest CPU frequency from the kernel's table that does not exceed the target below. For example, a pen whose table tops out at 1200 MHz uses 1200 MHz for scanning.

| State | CPU minimum target | GPU minimum | Duration |
| --- | ---: | ---: | --- |
| Screen on | 816 MHz | 400 MHz | Between interactions |
| Touch, drag or key press | 1200 MHz | 520 MHz | About 720 ms after the last event |
| Scanning | 1296 MHz | 400 MHz | Takes precedence over touch. Ends about 350 ms after scan stop or after about 15 s if the stop event is missing |
| Screen off, paused or disabled | Original value | Original value | Until resumed or enabled again |

- Pause if the SoC or GPU reaches 61 °C or the battery reaches 42 °C. Resume when both chip sensors are below 55 °C and the battery is below 39 °C.
- Pause at 12% charge or less and resume at 16%. Also pause if the kernel caps either clock below the requested minimum.
- Reject unsupported device layouts, governors and frequency tables. If either minimum is already at or above its screen-on setting, leave both alone. If a governor changes or another program changes a minimum while the mode is active, stop and restore only values that still match the controller's last writes.

## Lifecycle and verification

The controller uses existing `ScreenManager` input and screen events, plus `ocrStarted` and `ocrStopped`. Enabling the mode starts one BusyBox sh process. The UI sends fixed state names over a pipe and renews the request once per second while the screen is on. The child restores the original minimums if the pipe closes or the UI misses about three seconds of heartbeats. It blocks while the screen is off and exits when disabled. No boot script is installed. [Zram swap](ZRAM_SWAP.md) has a separate switch.

Run `python3 scripts/check_performance_mode.py` to exercise the worker against temporary files and check the packed settings page. On a device, record the two minimums below before enabling the mode. Check them during touch, scanning, screen off, wake and an app restart. Disable the mode and verify that both original values return.

```sh
cat /sys/devices/system/cpu/cpufreq/policy0/scaling_min_freq
cat /sys/class/devfreq/ff400000.gpu/min_freq
```
