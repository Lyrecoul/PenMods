#!/usr/bin/env python3
"""Checks for the optional zram swap feature (no device or compiled app needed).

Verifies that:
- the QML switch lives in the 系统微调 page (SystemTweakSettingPage) packed in
  the committed qrc_qml.h and is wired to the zramSwap context property;
- Config.cpp defaults and Mod.cpp registration are present;
- the swapon priority ABI is the low-15-bit SWAP_FLAG_PREFER form;
- the embedded /etc/init.d/S23PenModsZram boot script behaves correctly against
  a fake root (fresh boot, already active, missing zram, stop, swapon fallback).
"""
import os
import re
import subprocess
import tempfile
from pathlib import Path

from unpack_qrc import extract

ROOT = Path(__file__).resolve().parents[1]
QRC = ROOT / "resource/models/YDP02X/qrc_qml.h"
CONFIG = ROOT / "src/mod/Config.cpp"
MOD = ROOT / "src/mod/Mod.cpp"
ZRAM = ROOT / "src/helper/ZramSwap.cpp"

DEFAULT_SIZE_MB = 192


def require(condition, message):
    if not condition:
        raise SystemExit("check_zram_swap: " + message)


def check_qml():
    resources = {
        path: data.decode("utf-8")
        for path, data, _ in extract(QRC.read_text(encoding="utf-8"))
        if path.endswith(".qml")
    }
    page = resources.get("qml/settingpages/SystemTweakSettingPage.qml")
    require(page is not None, "SystemTweakSettingPage.qml is missing from qrc_qml.h")
    idx = page.find("switchOn: zramSwap.enabled")
    require(idx != -1, "zram switch is not bound to zramSwap.enabled in SystemTweakSettingPage")
    near = page[max(0, idx - 360):idx + 360]
    require("YSettingSwitchItem" in near, "zram switch is not a YSettingSwitchItem")
    require("zramSwap.enabled = switchOn" in near, "zram switch does not write zramSwap.enabled")
    require("zramSwap.supported" in near, "zram switch ignores zramSwap.supported")

    settings = resources.get("qml/YSettingPage.qml")
    require(settings is not None, "YSettingPage.qml is missing from qrc_qml.h")
    require(
        re.search(
            r'settingIndex:\s*203,(?:(?!\}).)*?label:\s*qsTr\("系统微调"\)(?:(?!\}).)*?'
            r'page:\s*"settingpages/SystemTweakSettingPage"',
            settings,
            re.S,
        )
        is not None,
        "YSettingPage no longer maps settingIndex 203 (系统微调) to SystemTweakSettingPage",
    )


def check_wiring():
    config = CONFIG.read_text(encoding="utf-8")
    match = re.search(r'\{"zram",\s*\{(.*?)\}\}', config, re.S)
    require(match is not None, "Config.cpp has no zram defaults")
    block = match.group(1)
    require(re.search(r'\{"enabled",\s*false\}', block), "zram.enabled default must be false")
    require(re.search(r'\{"size_mb",\s*192\}', block), "zram.size_mb default must be 192")

    mod = MOD.read_text(encoding="utf-8")
    require('#include "helper/ZramSwap.h"' in mod, "Mod.cpp does not include ZramSwap.h")
    require("INSTANCE(ZramSwap);" in mod, "Mod.cpp does not register ZramSwap")

    zram = ZRAM.read_text(encoding="utf-8")
    require('"/etc/init.d/S23PenModsZram"' in zram, "boot script path changed unexpectedly")
    require("0x8000" in zram and "0x7fff" in zram, "swapon prefer flag/mask constants missing")
    require("<< 16" not in zram, "swapon priority must stay in the low 15 bits, not << 16")


def extract_boot_script():
    source = ZRAM.read_text(encoding="utf-8")
    match = re.search(r'R"SH\((.*?)\)SH"', source, re.S)
    require(match is not None, "embedded init script literal not found in ZramSwap.cpp")
    return match.group(1)


def run_case(
    script, swaps, args=("start",), with_zram=True, active_zram=False,
    fail_zram_swapon=False, inspect=None,
):
    """Run the embedded init script against a fake root; return calls with the tmp prefix stripped."""
    with tempfile.TemporaryDirectory(prefix="zram_check_") as tmp:
        root = Path(tmp)
        (root / "dev/block/by-name").mkdir(parents=True)
        (root / "sys/block/zram0").mkdir(parents=True)
        (root / "proc").mkdir()
        (root / "bin").mkdir()
        if with_zram:
            (root / "dev/zram0").write_text("", encoding="utf-8")
        (root / "dev/block/by-name/swap").write_text("", encoding="utf-8")
        base = root.as_posix()
        swaps_text = swaps
        if active_zram:
            swaps_text += f"{base}/dev/zram0\tpartition\t1\t0\t-1\n"
        (root / "proc/swaps").write_text(swaps_text, encoding="utf-8")

        for name in ("mkswap", "swapon", "swapoff"):
            stub = f'#!/bin/sh\necho "{name} $*" >> "$CALL_LOG"\n'
            if name == "swapon":
                stub += 'case "$1" in */zram0) [ -n "$SWAPON_FAIL_ZRAM" ] && exit 1;; esac\n'
            stub += "exit 0\n"
            path = root / "bin" / name
            path.write_text(stub, encoding="utf-8")
            path.chmod(0o755)

        text = script.replace("%1", str(DEFAULT_SIZE_MB * 1024 * 1024))
        for original, replacement in (
            ("/dev/block/by-name/swap", f"{base}/dev/block/by-name/swap"),
            ("/dev/mmcblk1p13", f"{base}/dev/mmcblk1p13"),
            ("/dev/zram0", f"{base}/dev/zram0"),
            ("/sys/block/zram0", f"{base}/sys/block/zram0"),
            ("/proc/swaps", f"{base}/proc/swaps"),
        ):
            text = text.replace(original, str(replacement))
        init = root / "init.sh"
        init.write_text(text, encoding="utf-8")

        log = root / "calls.log"
        env = dict(os.environ)
        env["PATH"] = f"{base}/bin{os.pathsep}{env.get('PATH', '')}"
        env["CALL_LOG"] = f"{base}/calls.log"
        if fail_zram_swapon:
            env["SWAPON_FAIL_ZRAM"] = "1"
        result = subprocess.run(["sh", f"{base}/init.sh", *args], env=env, capture_output=True, text=True)
        require(
            result.returncode == 0,
            f"init script exited {result.returncode}: {result.stderr.strip()}",
        )
        calls = [
            line.replace(base, "")
            for line in (log.read_text(encoding="utf-8").splitlines() if log.exists() else [])
        ]
        if inspect is not None:
            inspect(root)
        return calls


def check_boot_script():
    script = extract_boot_script()
    zram = "/dev/zram0"
    swap = "/dev/block/by-name/swap"
    fresh = "Filename\tType\tSize\tUsed\tPriority\n"

    # Fresh boot: eMMC swap was enabled by S21 while still empty. The script
    # creates zram, then re-adds eMMC after it so zram gets priority -1.
    def verify_fresh(root):
        require(
            (root / "sys/block/zram0/disksize").read_text(encoding="utf-8").strip()
            == str(DEFAULT_SIZE_MB * 1024 * 1024),
            "fresh boot: disksize does not match size_mb",
        )
        require(
            (root / "sys/block/zram0/reset").read_text(encoding="utf-8").strip() == "1",
            "fresh boot: reset was not written before resizing",
        )

    calls = run_case(script, fresh, inspect=verify_fresh)
    require(
        calls == [f"mkswap {zram}", f"swapoff {swap}", f"swapon {zram}", f"swapon {swap}"],
        f"fresh boot: unexpected command order: {calls}",
    )

    # Already active: zram is left alone (no resize / no second swapon).
    calls = run_case(
        script,
        fresh,
        active_zram=True,
        inspect=lambda root: require(
            not (root / "sys/block/zram0/disksize").exists(),
            "already active: script must not touch disksize",
        ),
    )
    require(calls == [], f"already active: expected no commands, got {calls}")

    # No /dev/zram0 (unsupported kernel): silent no-op.
    calls = run_case(script, fresh, with_zram=False)
    require(calls == [], f"missing zram: expected no commands, got {calls}")

    # stop: exit 0 without touching anything (a reboot releases the device).
    calls = run_case(script, fresh, args=("stop",))
    require(calls == [], f"stop: expected no commands, got {calls}")

    # swapon on zram failing must restore the eMMC swap before exiting.
    calls = run_case(script, fresh, fail_zram_swapon=True)
    require(
        calls == [f"mkswap {zram}", f"swapoff {swap}", f"swapon {zram}", f"swapon {swap}"],
        f"swapon fallback: expected eMMC swap to be restored, got {calls}",
    )


def main():
    check_qml()
    check_wiring()
    check_boot_script()
    print("check_zram_swap: OK (QML switch in 系统微调, wiring, boot script scenarios)")


if __name__ == "__main__":
    main()
