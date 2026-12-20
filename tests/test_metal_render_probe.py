import importlib.util
from pathlib import Path
import unittest
from unittest.mock import patch

spec = importlib.util.spec_from_file_location(
    "render_probe", Path(__file__).with_name("lsm-metal-render-probe.py"))
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)


class RenderProbeTests(unittest.TestCase):
    def test_texture_pattern(self):
        data = module.texture_pattern()
        self.assertEqual(len(data), module.WIDTH * module.HEIGHT * 4)
        self.assertEqual(data[:4], bytes((0, 0, 0, 255)))
        self.assertEqual(data[4:8], bytes((17, 0, 17, 255)))
        self.assertEqual(data[-4:], bytes((255, 255, 0, 255)))

    def test_presentation_requires_all_stages(self):
        stages = dict.fromkeys(("window", "drawable", "submit", "presented_time"), "passed")
        self.assertTrue(module.presentation_confirmed(stages))
        stages["presented_time"] = "unconfirmed"
        self.assertFalse(module.presentation_confirmed(stages))
        self.assertFalse(module.presentation_confirmed({}))

    def test_pixels(self):
        data = module.PIXEL * (module.WIDTH * module.HEIGHT)
        self.assertTrue(module.pixels_match(data))
        self.assertFalse(module.pixels_match(data[:-1]))
        self.assertFalse(module.pixels_match(bytes(len(data))))

    def test_unsupported_does_not_claim_rendering(self):
        with patch.object(module.sys, "platform", "linux"):
            report = module.probe()
        self.assertEqual(report["result"], "unsupported-platform")
        self.assertEqual(report["stages"]["draw"], "not-run")
        self.assertEqual(report["stages"]["screen_compositing"], "not-tested")


if __name__ == "__main__":
    unittest.main()
