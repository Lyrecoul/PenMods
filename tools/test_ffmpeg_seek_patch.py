#!/usr/bin/env python3
"""Issue #29 and player seek regressions for the RK3326 build.

PENMODS_WITH_PLAYER=1 xmake build ffmpegplayer-regression
python3 tools/test_ffmpeg_seek_patch.py

Optional overrides: PENMODS_FFMPEG_SRC (6.1.7 source), PENMODS_AVFORMAT
(libavformat.a), PENMODS_PLAYER_PROBE (regression binary), QEMU_LD_PREFIX
(ARM64 rootfs). Tests never download sources or connect to the pen.
"""
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
import os
from pathlib import Path
import re
import shutil
import subprocess
import tarfile
import tempfile
import threading
import unittest

ROOT = Path(__file__).resolve().parents[1]
PLAYER = ROOT / "external/ffmpeg-player"
XMAKE = (PLAYER / "xmake.lua").read_text(encoding="utf-8")
VERSION = "6.1.7"
REVISION = 13
CACHE = Path.home() / ".xmake"


def seek_source():
    if source := os.getenv("PENMODS_FFMPEG_SRC"):
        return (Path(source) / "libavformat/seek.c").read_text(encoding="utf-8")
    archives = sorted(CACHE.glob(f"cache/packages/*/f/ffmpeg/{VERSION}/ffmpeg-{VERSION}.tar.gz"))
    if not archives:
        raise unittest.SkipTest("set PENMODS_FFMPEG_SRC to an FFmpeg 6.1.7 source tree")
    with tarfile.open(archives[-1]) as archive:
        member = next(m for m in archive if m.name.endswith("/libavformat/seek.c"))
        return archive.extractfile(member).read().decode()


def avformat_library():
    if filename := os.getenv("PENMODS_AVFORMAT"):
        return Path(filename)
    for manifest in CACHE.glob(f"packages/f/ffmpeg/{VERSION}/*/manifest.txt"):
        config = manifest.read_text(encoding="utf-8")
        if (f"network_revision = {REVISION}," in config and "rkmpp = true" in config
                and 'arch = "arm64-v8a"' in config):
            return manifest.parent / "lib/libavformat.a"
    raise unittest.SkipTest("build the patched RK3326 FFmpeg package first")


def fixtures(root):
    def ffmpeg(*args):
        subprocess.run(["ffmpeg", "-v", "error", "-nostdin", *args], cwd=root, check=True)

    silence = "anullsrc=r=44100:cl=stereo:d=5"
    ffmpeg("-f", "lavfi", "-i", "color=c=green:s=320x176:r=30:d=5",
           "-f", "lavfi", "-i", silence, "-c:v", "libx264", "-g", "30", "-bf", "0",
           "-threads", "2", "-c:a", "aac", "-movflags", "faststart", "base.mp4")
    ffmpeg("-itsoffset", "2", "-i", "base.mp4", "-i", "base.mp4",
           "-map", "0:v", "-map", "1:a", "-c", "copy", "delayed.mp4")
    ffmpeg("-f", "lavfi", "-i", silence, "-c:a", "flac", "audio.flac")
    for folder, fmt in (("ts", "mpegts"), ("mp4", "fmp4")):
        (root / folder).mkdir()
        ffmpeg("-i", "base.mp4", "-c", "copy", "-hls_time", "1", "-hls_list_size", "0",
               "-hls_segment_type", fmt, f"{folder}/video.m3u8")


class FixtureHandler(SimpleHTTPRequestHandler):
    def log_message(self, *args):
        pass


class SeekPatchTest(unittest.TestCase):
    def test_recipe(self):
        self.assertRegex(XMAKE, rf'add_requires\("ffmpeg\s+{re.escape(VERSION)}"')
        self.assertRegex(XMAKE, rf"\bnetwork_revision\s*=\s*{REVISION}\b")
        self.assertIn("cortex_a35", XMAKE)
        self.assertIn("aarch64-linux-gnu.2.27", XMAKE)
        self.assertIn("reopen_mov_after_seek", (PLAYER / "patches/0004-hls-backward-seek-prefix.patch").read_text())

    def test_upstream_initializes_positions(self):
        # FFmpeg 6.1.7 already contains the fix previously carried by patch 0011.
        body = seek_source().split("int ff_seek_frame_binary(", 1)[1].split("\n}", 1)[0]
        self.assertRegex(body, r"int64_t\s+pos_min\s*=\s*0,\s*pos_max\s*=\s*0\b")
        self.assertRegex(body, r"if\s*\(index >= 0\)\s*\{\s*e = &sti->index_entries\[index\]")

    def test_arm64_index_guard(self):
        # Lower the actual LTO member from the package with its target CPU.
        llc = shutil.which("llc-20") or shutil.which("llc")
        if not llc or not shutil.which("ar"):
            self.skipTest("requires LLVM llc and ar")
        obj = subprocess.check_output(["ar", "p", avformat_library(), "seek.o"])
        self.assertTrue(obj, "missing seek.o")
        if not obj.startswith(b"BC"):
            self.skipTest("this check requires the release LTO archive")
        asm = subprocess.check_output([llc, "-mcpu=cortex-a35", "-o", "-", "-"], input=obj).decode()
        body = asm.split("\nff_seek_frame_binary:", 1)[1].split(".Lfunc_end", 1)[0]
        # A check on stream_index at function entry cannot satisfy this guard.
        calls = re.split(r"\bbl\s+(?:av|ff)_index_search_timestamp\b", body)
        self.assertGreaterEqual(len(calls), 3)
        self.assertRegex(calls[-1], r"\btbnz\s+w0, #31|\bb\.(?:lt|mi)\b")

    def test_player_fixtures(self):
        probe = Path(os.environ.get("PENMODS_PLAYER_PROBE",
                                   ROOT / "build/linux/arm64-v8a/release/ffmpegplayer-regression"))
        if not probe.exists() or not shutil.which("ffmpeg") or not shutil.which("qemu-aarch64"):
            self.skipTest("requires ffmpegplayer-regression, ffmpeg and qemu-aarch64")
        device_root = ROOT.parent / "pen/qemu_rootfs"
        default_root = device_root if device_root.is_dir() else Path("/usr/aarch64-linux-gnu")
        prefix = Path(os.getenv("QEMU_LD_PREFIX", default_root))
        if not (prefix / "lib/ld-linux-aarch64.so.1").is_file():
            self.skipTest("set QEMU_LD_PREFIX to the device ARM64 rootfs")
        libs = str(PLAYER / "external/dictpen")
        with tempfile.TemporaryDirectory() as tmp:
            fixtures(Path(tmp))
            handler = partial(FixtureHandler, directory=tmp)
            with ThreadingHTTPServer(("127.0.0.1", 0), handler) as server:
                thread = threading.Thread(target=server.serve_forever)
                thread.start()
                try:
                    run = subprocess.run(
                        ["qemu-aarch64", "-L", prefix, "-E", f"LD_LIBRARY_PATH={libs}",
                         probe, tmp, f"http://127.0.0.1:{server.server_port}"],
                        capture_output=True, text=True, timeout=60,
                    )
                finally:
                    server.shutdown()
                    thread.join()
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("stage=metadata-fast-path", run.stderr)
            self.assertNotIn("sequence may have been wrapped", run.stderr)


if __name__ == "__main__":
    unittest.main()
