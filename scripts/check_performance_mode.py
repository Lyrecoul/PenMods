#!/usr/bin/env python3
"""Exercise the YDP02X frequency worker against temporary files, never the host's sysfs."""

from pathlib import Path
import subprocess
import tempfile
import time
import unittest

from unpack_qrc import extract

ROOT = Path(__file__).resolve().parents[1]
CPU = "sys/devices/system/cpu/cpufreq/policy0"
GPU = "sys/class/devfreq/ff400000.gpu"
THERMAL = "sys/class/thermal/thermal_zone"
BATTERY = "sys/class/power_supply/battery/capacity"
DPMS = "sys/class/drm/card0-DPI-1/dpms"
CMIN = f"{CPU}/scaling_min_freq"
GMIN = f"{GPU}/min_freq"


class PerformanceTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        for path, value in {
            f"{CPU}/scaling_governor": "interactive",
            f"{CPU}/scaling_available_frequencies": "408000 600000 816000 1200000 1296000",
            f"{CPU}/scaling_max_freq": 1296000,
            f"{GPU}/governor": "simple_ondemand",
            f"{GPU}/available_frequencies": "200000000 400000000 520000000",
            f"{GPU}/max_freq": 0,
            CMIN: 408000,
            GMIN: 0,
            DPMS: "On",
            BATTERY: 75,
        }.items():
            self.put(path, value)
        for i, name in enumerate(("soc-thermal", "gpu-thermal", "battery")):
            self.put(f"{THERMAL}{i}/type", name)
            self.put(f"{THERMAL}{i}/temp", 35000)

    def put(self, name, value):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        staged = path.with_suffix(".new")
        staged.write_text(f"{value}\n")
        staged.replace(path)

    def start(self):
        source = (ROOT / "src/system/battery/PerformanceMode.cpp").read_text(encoding="utf-8")
        script = source.split('R"SH(', 1)[1].split(')SH"', 1)[0]
        script = script.replace("/sys/", "./sys/").replace("/tmp/", "./tmp/")
        # bash and the device's BusyBox ash both support read -t.
        self.worker = subprocess.Popen(
            ["bash", "-c", script], cwd=self.root, text=True,
            stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
        )
        self.addCleanup(self.finish)

    def finish(self, status=0):
        worker, self.worker = self.worker, None
        if worker is not None:
            worker.stdin.close()
            worker.wait(timeout=5)
            with worker.stderr:
                self.assertEqual(worker.returncode, status, worker.stderr.read())

    def send(self, mode):
        self.worker.stdin.write(mode + "\n")
        self.worker.stdin.flush()

    def expect(self, cpu, gpu, timeout=2):
        until = time.monotonic() + timeout
        while True:
            pair = tuple((self.root / p).read_text().strip() for p in (CMIN, GMIN))
            want = str(cpu), str(gpu)
            if pair == want or time.monotonic() >= until:
                self.assertEqual(pair, want)
                return
            time.sleep(0.01)

    def test_modes_and_restore_previous_limits(self):
        self.put(CMIN, 600000)
        self.put(GMIN, 200000000)
        self.start()
        for mode, cpu, gpu in (
            ("display", 816000, 400000000), ("touch", 1200000, 520000000),
            ("scan", 1296000, 400000000), ("sleep", 600000, 200000000),
            ("display", 816000, 400000000),
        ):
            self.send(mode)
            self.expect(cpu, gpu)
        self.finish()
        self.expect(600000, 200000000)

    def test_stock_ondemand_profile(self):
        governor = f"{CPU}/scaling_governor"
        self.put(governor, "ondemand")
        self.put(f"{CPU}/scaling_available_frequencies", "408000 600000 816000 1008000 1200000 ")
        self.put(f"{CPU}/scaling_max_freq", 1200000)
        self.start()
        for mode, cpu, gpu in (
            ("display", 816000, 400000000), ("touch", 1200000, 520000000),
            ("scan", 1200000, 400000000), ("sleep", 408000, 0),
        ):
            self.send(mode)
            self.expect(cpu, gpu)
        self.finish()
        self.assertEqual((self.root / governor).read_text().strip(), "ondemand")

    def test_sparse_frequency_table_never_exceeds_mode_target(self):
        self.put(f"{CPU}/scaling_available_frequencies", "1416000 1008000 408000 600000")
        self.put(f"{CPU}/scaling_max_freq", 1416000)
        self.start()
        for mode, cpu, gpu in (
            ("display", 600000, 400000000), ("touch", 1008000, 520000000),
            ("scan", 1008000, 400000000),
        ):
            self.send(mode)
            self.expect(cpu, gpu)
        self.finish()
        self.expect(408000, 0)

    def test_guards_and_hysteresis(self):
        self.start()
        self.send("touch")
        self.expect(1200000, 520000000)
        for node, trip, hold, resume in (
            (BATTERY, 12, 15, 16),
            (f"{THERMAL}0/temp", 61000, 55000, 54000),
            (f"{THERMAL}1/temp", 61000, 55000, 54000),
            (f"{THERMAL}2/temp", 42000, 39000, 38000),
            (f"{CPU}/scaling_max_freq", 816000, 1008000, 1296000),
            (f"{GPU}/max_freq", 200000000, 400000000, 0),
            (DPMS, "Off", "Off", "On"),
        ):
            self.put(node, trip)
            self.send("touch")
            self.expect(408000, 0)
            self.put(node, hold)
            self.send("touch")
            time.sleep(0.05)
            self.expect(408000, 0)
            self.put(node, resume)
            self.send("touch")
            self.expect(1200000, 520000000)

    def test_interrupted_ui_and_recovery(self):
        self.start()
        self.send("scan")
        self.expect(1296000, 400000000)
        self.expect(408000, 0, timeout=5)
        self.send("display")
        self.expect(816000, 400000000)

    def test_external_owner(self):
        self.start()
        self.send("touch")
        self.expect(1200000, 520000000)
        self.put(GMIN, 200000000)
        self.send("display")
        self.finish(1)
        self.expect(408000, 200000000)

    def test_existing_boost_at_startup(self):
        self.put(CMIN, 816000)
        self.put(GMIN, 400000000)
        self.start()
        self.finish(1)
        self.expect(816000, 400000000)

    def test_governor_changed_during_use(self):
        self.start()
        self.send("display")
        self.expect(816000, 400000000)
        self.put(f"{CPU}/scaling_governor", "ondemand")
        self.send("touch")
        self.finish(1)
        self.expect(408000, 0)

    def test_sensor_error(self):
        self.start()
        self.send("scan")
        self.expect(1296000, 400000000)
        self.put(f"{THERMAL}1/temp", "invalid")
        self.send("scan")
        self.finish(1)
        self.expect(408000, 0)

    def test_unsupported_governor(self):
        self.put(f"{CPU}/scaling_governor", "powersave")
        self.start()
        self.finish(1)
        self.expect(408000, 0)

    def test_unsupported_frequencies(self):
        self.put(f"{GPU}/available_frequencies", "200000000 400000000 5200000000")
        self.start()
        self.finish(1)
        self.expect(408000, 0)

    def test_packed_switch(self):
        header = (ROOT / "resource/models/YDP02X/qrc_qml.h").read_text(encoding="utf-8")
        page = next(data.decode() for path, data, _ in extract(header)
                    if path == "qml/settingpages/SystemTweakSettingPage.qml")
        self.assertIn("enabled: batteryInfo.performanceSupported", page)
        self.assertIn("batteryInfo.performanceMode = switchOn", page)
        self.assertIn("batteryInfo.performanceNotice", page)
        config = (ROOT / "src/mod/Config.cpp").read_text(encoding="utf-8")
        self.assertRegex(config, r'\{"performance_mode",\s*0\}')


if __name__ == "__main__":
    unittest.main()
