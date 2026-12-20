import importlib.util
from pathlib import Path
import unittest
import stat
from types import SimpleNamespace
from unittest.mock import patch

spec = importlib.util.spec_from_file_location(
    "metal_probe", Path(__file__).with_name("lsm-metal-compute-probe.py"))
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)


class MetalProbeTests(unittest.TestCase):
    def test_extended_workload(self):
        values = module.expected_values(True)
        self.assertEqual(len(values), 256)
        self.assertEqual(len(values) % module.EXTENDED_GROUP_SIZE, 0)
        self.assertEqual(values[0], 1013904223 ^ module.VALUE)
        self.assertEqual(values[1], (1664525 + 1013904223) ^ module.VALUE)
        self.assertEqual(len(set(values)), len(values))
        self.assertEqual(module.expected_values(False), [module.VALUE])

    def test_gate_result(self):
        self.assertEqual(module.gate_state([{
            "RgfxGateInstallResult": 6 | (28 << 8), "RgfxGateInstallDone": True
        }]), {"state": "failed", "errno": 28, "done": True, "data_wait": None})
        self.assertEqual(module.gate_state([{
            "RgfxGateInstallResult": 7, "RgfxGateInstallDone": True
        }])["state"], "no-data-volume")

    def test_data_wait_diagnostic(self):
        # Preferences stage, lookup errno 2 (ENOENT), 300 s: the wait timed
        # out looking for /Library/Preferences, not for IOBSD.
        packed = 1 | (2 << 8) | (300 << 16)
        state = module.gate_state([{
            "RgfxGateInstallResult": 7, "RgfxGateInstallDone": True,
            "RgfxGateDataWait": packed}])
        self.assertEqual(state["data_wait"], {
            "stage": "preferences", "lookup_errno": 2, "elapsed_seconds": 300})
        # Ready after 69 s, the Golden Gate mount time that outlasted the
        # old ~60 s wait.
        self.assertEqual(module.data_wait(
            {"RgfxGateDataWait": 2 | (2 << 8) | (69 << 16)}),
            {"stage": "ready", "lookup_errno": 2, "elapsed_seconds": 69})
        self.assertEqual(module.data_wait({"RgfxGateDataWait": 0}),
                         {"stage": "iobsd", "lookup_errno": 0,
                          "elapsed_seconds": 0})
        self.assertIsNone(module.data_wait({}))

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

    def test_volume_observation(self):
        def fake_stat(path):
            if path == "/":
                return SimpleNamespace(st_mode=stat.S_IFDIR, st_dev=1)
            return SimpleNamespace(st_mode=stat.S_IFDIR, st_dev=2)

        def fake_vfs(path):
            return SimpleNamespace(f_flag=1 if path == "/" else 0)

        with patch.object(module.sys, "platform", "darwin"):
            result = module.volume_observation(fake_stat, fake_vfs)
        self.assertTrue(result["root"]["read_only"])
        self.assertFalse(result["root"]["same_device_as_data"])
        self.assertTrue(result["preferences"]["same_device_as_data"])
        self.assertNotIn("st_dev", str(result))

    def test_missing_data_does_not_infer_mount(self):
        def fake_stat(path):
            if path == "/System/Volumes/Data":
                raise FileNotFoundError()
            return SimpleNamespace(st_mode=stat.S_IFDIR, st_dev=1)

        def unavailable(path):
            raise OSError()

        with patch.object(module.sys, "platform", "darwin"):
            result = module.volume_observation(fake_stat, unavailable)
        self.assertFalse(result["data"]["available"])
        self.assertIsNone(result["preferences"]["same_device_as_data"])
        self.assertIsNone(result["root"]["read_only"])

    def test_non_macos(self):
        with patch.object(module.sys, "platform", "linux"):
            self.assertEqual(module.probe(), "unsupported-platform")
            self.assertIsNone(module.read_gate())


if __name__ == "__main__":
    unittest.main()
