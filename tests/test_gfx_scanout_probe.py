import importlib.util
from pathlib import Path
import unittest

spec = importlib.util.spec_from_file_location(
    "scanout_probe", Path(__file__).with_name("lsm-gfx-scanout-probe.py"))
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)


class ScanoutProbeTests(unittest.TestCase):
    def test_marker_count(self):
        image = b"P6\n2 1\n255\n" + b"\xff\x00\xff" + b"\x20\x00\x00"
        self.assertEqual(module.count_marker(image), 1)
        with self.assertRaises(ValueError):
            module.count_marker(image[:-1])
        with self.assertRaises(ValueError):
            module.count_marker(b"not a PPM")

    def test_requires_appearance_and_disappearance(self):
        self.assertTrue(module.marker_observed(20, 4116, 20))
        self.assertFalse(module.marker_observed(20, 4116, 4100))
        self.assertFalse(module.marker_observed(20, 100, 20))


if __name__ == "__main__":
    unittest.main()
