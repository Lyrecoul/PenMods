# Optional zram swap

The kernel (4.4.159, lzo only) ships zram built-in (`/dev/zram0`,
`/sys/block/zram0/*`). The firmware enables a 1 GiB eMMC swap partition
(`/dev/block/by-name/swap` → `/dev/mmcblk1p13`) from `S21mountall.sh`, and it is
the only swap on the tested YDP02X. Under memory pressure that device is slow:
sequentially faulting 400 MB of anonymous pages back in took ~29 s with eMMC swap
vs ~14 s with zram.

zram is **opt-in** (`config.json`: `zram.enabled`, default `false`) because it
always costs RAM: compressed pages still live in RAM, and on a 460 MB device the
idle `MemAvailable` is only ~180 MB. Keeping it off by default leaves the stock
memory layout untouched for users who never hit swap pressure.

## Toggle

更多设置 → 系统微调 → 内存 → **ZRAM 压缩交换** (`zramSwap.enabled` in QML,
`helper/ZramSwap`). The item is disabled when `/dev/zram0` is missing or the
process is not root (`zramSwap.supported`), and QEMU builds report it as
unsupported.

`size_mb` (default 192, clamped to 64..512) is only in `config.json`; it takes
effect the next time zram is enabled (immediately after toggling off/on, or
after a reboot with the switch left on). 256 MB was used for the measurements
below; 128–192 MB is the safer range on 460 MB devices.

Toggling applies immediately without an app restart:

- **on**: writes `/etc/init.d/S23PenModsZram`, then initializes `/dev/zram0`
  (`reset` → `disksize` → `mkswap` → `swapon` with `SWAP_FLAG_PREFER`, priority
  100) on a one-thread pool. If the kernel rejects the prefer flag it falls back
  to a plain `swapon`, then removes and re-adds the eMMC swap so zram still ends
  up with the higher (less negative) priority.
- **off**: removes the init script, `swapoff`s `/dev/zram0`, and resets the
  device to release its memory.

If the runtime step fails, the persisted preference is rolled back to match
what is actually active and a toast reports the error. A newer toggle request
supersedes older rollbacks (`m_requestSeq`).

## Boot script

`/etc/init.d/S23PenModsZram` is written atomically (`QSaveFile`, mode 0755,
retrying after `mount -o remount,rw /` on read-only rootfs), the same way
`BluetoothStorage` installs `S22PenModsBluetooth`. It runs after S21 has mounted
`/userdata` and enabled the eMMC swap (still empty at that point), and before
any UI process starts:

```sh
[ -e /dev/zram0 ] || exit 0
grep -q '/dev/zram0' /proc/swaps 2>/dev/null && exit 0
...
echo 1 > /sys/block/zram0/reset 2>/dev/null
echo <size_mb * 1048576> > /sys/block/zram0/disksize 2>/dev/null || exit 0
mkswap /dev/zram0 >/dev/null 2>&1 || exit 0
swapoff "$swap" 2>/dev/null
swapon /dev/zram0 2>/dev/null || { swapon "$swap" 2>/dev/null; exit 0; }
swapon "$swap" 2>/dev/null
```

The kernel gives non-preferred swap devices successive negative priorities (-1,
-2, …), and busybox `swapon` has no `-p`. Swapping the (still empty) eMMC swap
off and re-adding it after zram therefore leaves zram at -1 and eMMC at -2, so
zram is filled first. The script is idempotent: an already-active zram swap is
left alone, and `stop` is a no-op because a reboot releases the device anyway.

At `beforeUiInitialization`, `ZramSwap::reconcile()` aligns the script with the
config and applies any runtime difference (e.g. the switch was enabled by
hand-editing `config.json`, or the script was removed by a firmware reflash).
When the preference is off and `S23PenModsZram` is absent, startup leaves
existing swap alone. A device can already use zram through another boot script.
Explicitly switching PenMods zram on and then off still releases it.

## Measurements (YDP02X, 4×A35, 460 MB RAM, 256 MB logical zram)

| Metric | eMMC swap | zram (lzo) |
|---|---|---|
| Random single-page fault-in after 400 MB pressure | 0.29 ms (p50 0.27) | 0.03 ms (p50 0.03) |
| 400 MB workload: allocate + touch (swap out/in) | 17.2 s | 4.1 s |
| Same: scan 400 MB back | 11.7 s | 9.8 s |
| Total extreme-pressure run | 28.9 s | 13.9 s |
| Compression ratio | — | ~4:1 anonymous, ~1.8:1 real binaries |
| Throughput (4K blocks, single thread) | seq read 107 MB/s | compress ~44 MB/s, decompress ~109 MB/s |

Costs and notes:

- Each compressed page still occupies RAM; at the default 192 MB logical size
  expect ~40–65 MB resident once filled (~4:1), worst case ~192 MB for
  incompressible data. zram spills to the eMMC swap when full.
- Compression runs on the 4×A35 cores; in the extreme-pressure test total time
  was still ~2× better than eMMC, and the eMMC write wear is reduced.
- An active zram swap is only measured in real use; the numbers above come from
  the 256 MB experiment. Defaults (192 MB) were not separately benchmarked.
- Normal boot with the feature enabled: ~10.9 MB swapped out compressed to
  ~1.8 MB resident, eMMC swap usage 0.
- Firmware reflash may remove `/etc/init.d/S23PenModsZram`; the switch stays on
  and PenMods reinstalls it on the next start, with zram applied at runtime.

## Verification

Host-side checks (no device needed, run in CI):

```sh
python3 scripts/check_zram_swap.py
```

It unpacks the committed `qrc_qml.h` to assert the switch is in
`SystemTweakSettingPage` (系统微调) and wired to `zramSwap`, checks the config
defaults and `SWAP_FLAG_PREFER` ABI, then runs the embedded boot script against
a fake root (fresh boot order, already-active no-op, missing zram, `stop`, and
the `swapon` fallback).

On a device:

```sh
cat /proc/swaps                                   # /dev/zram0 should come first
cat /sys/block/zram0/mm_stat                      # orig_data_size / compr_data_size
grep -E 'MemFree|MemAvailable|SwapFree' /proc/meminfo
```

Toggling the switch in Settings should change `/proc/swaps` immediately; after
a reboot it should still be listed and the init script should exist. Use
`grep ZramSwap /userdata/applog/DictPen_*.log` for the helper's log lines.
