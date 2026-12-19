import importlib.util
from pathlib import Path
import unittest
from unittest.mock import patch

spec = importlib.util.spec_from_file_location(
    "metal_probe", Path(__file__).with_name("lsm-metal-compute-probe.py"))
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)


class MetalProbeTests(unittest.TestCase):
    def test_gate_result(self):
        self.assertEqual(module.gate_state([{
            "RgfxGateInstallResult": 6 | (28 << 8), "RgfxGateInstallDone": True
        }]), {"state": "failed", "errno": 28, "done": True})
        self.assertEqual(module.gate_state([{
            "RgfxGateInstallResult": 7, "RgfxGateInstallDone": True
        }])["state"], "no-data-volume")

    def test_missing_gate(self):
        self.assertIsNone(module.gate_state([{}]))

    def test_stages_do_not_claim_compositing(self):
        missing = module.stages("no-device")
        self.assertEqual(missing["device"], "failed")
        self.assertEqual(missing["shader_compile"], "not-run")
        success = module.stages("ok")
        self.assertEqual(success["gpu_readback"], "passed")
        self.assertEqual(success["screen_compositing"], "not-tested")
        failure = module.stages("shader-compile-failed")
        self.assertEqual(failure["device"], "passed")
        self.assertEqual(failure["shader_compile"], "failed")
        self.assertEqual(failure["gpu_readback"], "not-run")

    def test_non_macos(self):
        with patch.object(module.sys, "platform", "linux"):
            self.assertEqual(module.probe(), "unsupported-platform")
            self.assertIsNone(module.read_gate())


if __name__ == "__main__":
    unittest.main()
