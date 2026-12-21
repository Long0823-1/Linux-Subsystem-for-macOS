import json
from pathlib import Path
import subprocess
import sys
import unittest

TESTS = Path(__file__).resolve().parent
ROOT = TESTS.parent


class MetalTimingProbeTests(unittest.TestCase):
    def test_unsupported_platform_is_reported_not_faked(self):
        if sys.platform == "darwin":
            self.skipTest("probe measures a real Metal device on macOS")
        proc = subprocess.run(
            [sys.executable, str(TESTS / "lsm-metal-timing-probe.py")],
            capture_output=True, text=True, timeout=30)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(json.loads(proc.stdout),
                         {"result": "unsupported-platform"})

    def test_probe_measures_the_reported_quantities(self):
        source = (TESTS / "lsm-metal-timing-probe.py").read_text()
        for key in ("shader_compile_cold_ms", "shader_compile_warm_ms",
                    "dispatch_4M_x1_wall_ms_min",
                    "dispatch_256_private_wall_ms_min",
                    "render_1080p_light_wall_ms_min",
                    "opengl_accelerated_value", "refresh_hz"):
            self.assertIn(key, source)


class ElectronLaunchScriptTests(unittest.TestCase):
    def test_gpu_stays_enabled_by_default(self):
        source = (ROOT / "scripts" / "lsm-electron-launch.sh").read_text()
        # Jitless is required (HaoExec cannot run generated arm64 code);
        # --disable-gpu must stay behind the explicit opt-in fallback so
        # hardware compositing is not silently lost.
        self.assertIn("--js-flags=--jitless", source)
        self.assertIn("LSM_ELECTRON_DISABLE_GPU", source)
        default_exec = [line for line in source.splitlines()
                        if line.startswith("exec ")][-1]
        self.assertNotIn("--disable-gpu", default_exec)

    def test_launcher_rejects_missing_bundle(self):
        proc = subprocess.run(
            ["sh", str(ROOT / "scripts" / "lsm-electron-launch.sh"),
             "/nonexistent/App.app"],
            capture_output=True, text=True, timeout=30)
        self.assertNotEqual(proc.returncode, 0)


if __name__ == "__main__":
    unittest.main()
