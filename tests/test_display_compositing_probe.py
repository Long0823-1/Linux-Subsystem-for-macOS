import importlib.util
from pathlib import Path
import subprocess
import sys
import unittest
from unittest.mock import patch

spec = importlib.util.spec_from_file_location(
    "display_probe", Path(__file__).with_name("lsm-display-compositing-probe.py"))
probe = importlib.util.module_from_spec(spec)
spec.loader.exec_module(probe)


class DisplayProbeTests(unittest.TestCase):
    def test_marker_detection(self):
        self.assertEqual(probe.count_marker_pixels(
            [255, 0, 255, 255, 255, 255, 255, 255, 200, 30, 220, 255]), 2)
        self.assertEqual(probe.count_marker_pixels([255, 0]), 0)

    def test_no_capture_without_explicit_opt_in(self):
        result = subprocess.run([sys.executable, spec.origin], capture_output=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(b"--isolated-display is required", result.stderr)

    def test_non_macos(self):
        with patch.object(probe.sys, "platform", "linux"):
            self.assertEqual(probe.run(None), "unsupported-platform")

    def test_marker_requires_new_pixels(self):
        self.assertEqual(probe.count_marker_pixels([0, 0, 0, 255]), 0)


if __name__ == "__main__":
    unittest.main()
