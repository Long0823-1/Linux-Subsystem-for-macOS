import importlib.util
from pathlib import Path
import subprocess
import sys
import unittest

TESTS = Path(__file__).resolve().parent
ROOT = TESTS.parent
COMMON = ROOT / "src/lsm-guest/arm64/lsm_arm64_common.py"


def load_common():
    spec = importlib.util.spec_from_file_location("lsm_arm64_common", COMMON)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class ElectronLaunchArgsTests(unittest.TestCase):
    def test_vscode_gets_jitless_and_no_sandbox(self):
        c = load_common()
        self.assertEqual(
            c.electron_launch_args("com.microsoft.VSCode", True),
            ("--js-flags=--jitless", "--no-sandbox"))

    def test_other_electron_gets_jitless_only(self):
        c = load_common()
        self.assertEqual(
            c.electron_launch_args("com.github.GitHubDesktop", True),
            ("--js-flags=--jitless",))

    def test_non_electron_gets_nothing(self):
        c = load_common()
        self.assertEqual(c.electron_launch_args("org.videolan.vlc", False), ())

    def test_format_launch_args_validates(self):
        c = load_common()
        text = c.format_launch_args([
            ("/Users/u/Applications/Visual Studio Code.app/Contents/MacOS/Code",
             ("--js-flags=--jitless", "--no-sandbox"))])
        self.assertIn("\t--no-sandbox\n", text)
        for bad in [(("relative/path", ("--js-flags=--jitless",))),
                    (("/a/b", ("--evil;rm",))),
                    (("/a\tb", ("--js-flags=--jitless",)))]:
            with self.assertRaises(c.RegistryError):
                c.format_launch_args([bad])


class LauncherScriptTests(unittest.TestCase):
    def test_electron_launcher_vscode_no_sandbox(self):
        source = (ROOT / "scripts/lsm-electron-launch.sh").read_text()
        self.assertIn("com.microsoft.VSCode", source)
        self.assertIn("LSM_ELECTRON_NO_SANDBOX", source)
        self.assertIn("--no-sandbox", source)

    def test_homebrew_script_shape(self):
        script = ROOT / "scripts/lsm-homebrew-arm64.sh"
        source = script.read_text()
        for needle in ("HOMEBREW_FORCE_PROCESSOR=arm64",
                       "HOMEBREW_PHYSICAL_PROCESSOR",
                       "arm64_golden_gate",
                       "/opt/homebrew"):
            self.assertIn(needle, source)
        proc = subprocess.run(["sh", "-n", str(script)],
                              capture_output=True, text=True, timeout=30)
        self.assertEqual(proc.returncode, 0, proc.stderr)


if __name__ == "__main__":
    unittest.main()
