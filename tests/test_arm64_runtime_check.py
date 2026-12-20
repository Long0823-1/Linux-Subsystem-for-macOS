import importlib.util
from pathlib import Path
import subprocess
import sys
import unittest

spec = importlib.util.spec_from_file_location(
    "runtime_check", Path(__file__).with_name("lsm-arm64-runtime-check.py"))
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)


class RuntimeCheckTests(unittest.TestCase):
    def run_python(self, code, timeout=5):
        return module.check([sys.executable, "-c", code], timeout)

    def test_success_exit_with_unresolved_import(self):
        code, timeout, counts = self.run_python(
            "import os,time; os.write(1,b'hao: unres'); time.sleep(.05); "
            "os.write(1,b'olved import foo\\nhao-refusal\\n')")
        self.assertEqual((code, timeout, counts), (0, False, [1, 0, 1]))

    def test_large_output_and_marker_boundaries(self):
        code, timeout, counts = self.run_python(
            "import os; os.write(1, b'x'*65530+b'call to unresolved import'+b'x'*70000)")
        self.assertEqual((code, timeout, counts), (0, False, [0, 1, 0]))

    def test_timeout(self):
        _, timeout, counts = self.run_python("import time; time.sleep(10)", .1)
        self.assertTrue(timeout)
        self.assertEqual(counts, [0, 0, 0])

    def test_max_unresolved_tolerance(self):
        checker = Path(__file__).with_name("lsm-arm64-runtime-check.py")
        emit = ("import os; os.write(1, b'hao: unresolved import a\\n'"
                "b'hao: unresolved import b\\n')")
        for limit, expected in ((2, 0), (1, 1), (0, 1)):
            result = subprocess.run(
                [sys.executable, str(checker), "--timeout", "5",
                 "--max-unresolved", str(limit), "--",
                 sys.executable, "-c", emit],
                capture_output=True, text=True)
            self.assertEqual(result.returncode, expected, result.stdout)
            self.assertIn("unresolved=2", result.stdout)

    def test_nonzero_exit(self):
        code, timeout, counts = self.run_python("raise SystemExit(7)")
        self.assertEqual((code, timeout, counts), (7, False, [0, 0, 0]))


if __name__ == "__main__":
    unittest.main()
