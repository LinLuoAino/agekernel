from __future__ import annotations

import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).parents[1]


class ArroganceMmioTests(unittest.TestCase):
    def test_guarded_mmio_loader_interface(self) -> None:
        sources = [
            ROOT / "core" / "age_core.c",
            ROOT / "core" / "age_service.c",
            ROOT / "core" / "age_async.c",
            ROOT / "core" / "age_scheduler.c",
            ROOT / "core" / "age_process.c",
            ROOT / "core" / "age_patch.c",
            ROOT / "core" / "age_fault.c",
            ROOT / "core" / "age_xox_auth.c",
            ROOT / "core" / "age_xox_loader.c",
            ROOT / "xox" / "age_xox_image.c",
            ROOT / "xox" / "age_xox_link.c",
            ROOT / "tests" / "age_mmio_harness.c",
        ]
        with tempfile.TemporaryDirectory() as temporary:
            executable = Path(temporary) / "age_mmio_harness"
            subprocess.run(
                [
                    "cc",
                    "-std=c11",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-pedantic",
                    f"-I{ROOT / 'include'}",
                    f"-I{ROOT / 'core'}",
                    *(str(source) for source in sources),
                    "-o",
                    str(executable),
                ],
                check=True,
                cwd=ROOT,
            )
            completed = subprocess.run(
                [str(executable)],
                check=True,
                cwd=ROOT,
                capture_output=True,
                text=True,
            )
            self.assertEqual(completed.stdout.strip(), "age mmio harness: OK")

    def test_sde_render_direct_mmio_closed_loop(self) -> None:
        sources = [
            ROOT / "core" / "age_core.c",
            ROOT / "core" / "age_service.c",
            ROOT / "core" / "age_async.c",
            ROOT / "core" / "age_scheduler.c",
            ROOT / "core" / "age_process.c",
            ROOT / "core" / "age_patch.c",
            ROOT / "core" / "age_fault.c",
            ROOT / "core" / "age_xox_auth.c",
            ROOT / "core" / "age_xox_loader.c",
            ROOT / "xox" / "age_xox_image.c",
            ROOT / "xox" / "age_xox_link.c",
            ROOT / "examples" / "xox" / "sde_render" / "entry.c",
            ROOT / "tests" / "sde_render_harness.c",
        ]
        with tempfile.TemporaryDirectory() as temporary:
            executable = Path(temporary) / "sde_render_harness"
            subprocess.run(
                [
                    "cc",
                    "-std=gnu11",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    f"-I{ROOT / 'include'}",
                    f"-I{ROOT / 'core'}",
                    f"-I{ROOT / 'examples' / 'xox' / 'sde_render'}",
                    *(str(source) for source in sources),
                    "-o",
                    str(executable),
                ],
                check=True,
                cwd=ROOT,
            )
            completed = subprocess.run(
                [str(executable)],
                check=True,
                cwd=ROOT,
                capture_output=True,
                text=True,
            )
            self.assertEqual(
                completed.stdout.strip(), "sde_render closed-loop harness: OK"
            )

    def test_resident_physmem_mmio_guard(self) -> None:
        sources = [
            ROOT / "resident" / "age_resident_physmem.c",
            ROOT / "tests" / "age_resident_mmio_harness.c",
        ]
        cases = [
            (
                "default_deny",
                [],
                "age resident mmio default-deny harness: OK",
            ),
            (
                "tb322fc_allowlist",
                [
                    "-DAGE_MMIO_ALLOW_BASE=0x0AE00000ULL",
                    "-DAGE_MMIO_ALLOW_SIZE=0x00094000ULL",
                ],
                "age resident mmio allowlist harness: OK",
            ),
        ]
        with tempfile.TemporaryDirectory() as temporary:
            for name, defines, expected in cases:
                executable = Path(temporary) / f"age_resident_mmio_{name}"
                subprocess.run(
                    [
                        "cc",
                        "-std=c11",
                        "-Wall",
                        "-Wextra",
                        "-Werror",
                        f"-I{ROOT}",
                        f"-I{ROOT / 'include'}",
                        *defines,
                        *(str(source) for source in sources),
                        "-o",
                        str(executable),
                    ],
                    check=True,
                    cwd=ROOT,
                )
                completed = subprocess.run(
                    [str(executable)],
                    check=True,
                    cwd=ROOT,
                    capture_output=True,
                    text=True,
                )
                self.assertEqual(completed.stdout.strip(), expected)

    def test_sde_ctl_rejects_raw_write(self) -> None:
        script = ROOT / "examples" / "xox" / "sde_render" / "sde_ctl.py"
        result = subprocess.run(
            ["python3", str(script), "--dry-run", "write", "0", "0"],
            cwd=ROOT,
            capture_output=True,
            text=True,
        )
        self.assertEqual(result.returncode, 2)
        self.assertNotIn("DRY-RUN:", result.stdout)

    def test_sde_ctl_cli_abi_and_dry_run(self) -> None:
        script = ROOT / "examples" / "xox" / "sde_render" / "sde_ctl.py"
        completed = subprocess.run(
            ["python3", str(script), "self-test"],
            check=True,
            cwd=ROOT,
            capture_output=True,
            text=True,
        )
        self.assertEqual(completed.stdout.strip(), "sde_ctl.py self-test: OK")

        for subcmd in (
            ["--dry-run", "info"],
            ["--dry-run", "probe"],
            ["--dry-run", "read", "0"],
            ["--dry-run", "demo", "--pattern", "cross", "--keep-alive"],
            ["--dry-run", "resume"],
            ["--dry-run", "clear"],
        ):
            out = subprocess.run(
                ["python3", str(script), *subcmd],
                check=True,
                cwd=ROOT,
                capture_output=True,
                text=True,
            )
            self.assertIn("DRY-RUN:", out.stdout)


if __name__ == "__main__":
    unittest.main()
