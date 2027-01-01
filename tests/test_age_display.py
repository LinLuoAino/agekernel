from __future__ import annotations

import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).parents[1]


class ArroganceDisplayHarnessTests(unittest.TestCase):
    def test_harness(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            executable = Path(temporary) / "age_display_harness"
            sources = [
                ROOT / "tests" / "age_display_harness.c",
                ROOT / "resident" / "age_resident_display.c",
            ]
            subprocess.run(
                [
                    "cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-pedantic", f"-I{ROOT / 'include'}",
                    *(str(source) for source in sources),
                    "-o", str(executable),
                ],
                check=True, cwd=ROOT,
            )
            completed = subprocess.run(
                [str(executable)], check=True, cwd=ROOT,
                capture_output=True, text=True)
            self.assertEqual(completed.stdout.strip(),
                             "age display harness: OK")


if __name__ == "__main__":
    unittest.main()
