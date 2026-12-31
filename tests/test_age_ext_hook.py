from __future__ import annotations

import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).parents[1]


class ArroganceExtHookTests(unittest.TestCase):
    def test_harness(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            executable = Path(temporary) / "age_ext_hook_harness"
            subprocess.run(
                [
                    "cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-function", f"-I{ROOT}",
                    f"-I{ROOT / 'include'}", "-ffunction-sections",
                    "-fdata-sections",
                    str(ROOT / "tests" / "age_ext_hook_harness.c"),
                    str(ROOT / "resident" / "age_resident_ext.c"),
                    "-Wl,--gc-sections", "-o", str(executable),
                ],
                check=True, cwd=ROOT,
            )
            completed = subprocess.run(
                [str(executable)], check=True, cwd=ROOT,
                capture_output=True, text=True)
            self.assertEqual(completed.stdout.strip(),
                             "age ext hook harness: OK")


if __name__ == "__main__":
    unittest.main()
