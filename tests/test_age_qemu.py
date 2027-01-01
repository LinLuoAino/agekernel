from __future__ import annotations

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).parents[1]


class ArroganceQemuSmokeTests(unittest.TestCase):
    def _build_and_run(self, name: str, sources: list[Path],
                       expected: str) -> None:
        qemu = os.environ.get("QEMU_SYSTEM_AARCH64") or shutil.which(
            "qemu-system-aarch64")
        if not qemu:
            self.skipTest("qemu-system-aarch64 not installed")
        clang = os.environ.get("CLANG") or shutil.which("clang") or "clang"
        ld_lld = shutil.which("ld.lld") or "ld.lld"
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            flags = [
                "--target=aarch64-none-elf", "-std=gnu11", "-O2", "-Wall",
                "-Wextra", "-ffreestanding", "-nostdlib", "-fno-builtin",
                "-mgeneral-regs-only", "-mstrict-align", "-ffunction-sections",
                "-fdata-sections", f"-I{ROOT / 'tests' / 'age_qemu_include'}",
                f"-I{ROOT}", f"-I{ROOT / 'include'}",
            ]
            objects = []
            for index, source in enumerate(sources):
                obj = directory / f"{index:02d}_{source.stem}.o"
                subprocess.run([clang, *flags, "-c", str(source), "-o",
                                str(obj)], check=True, cwd=ROOT)
                objects.append(str(obj))
            start = directory / "start.o"
            subprocess.run(
                [clang, "--target=aarch64-none-elf", "-c",
                 str(ROOT / "tests" / "age_qemu_start.S"), "-o", str(start)],
                check=True, cwd=ROOT)
            image = directory / f"age_qemu_{name}.elf"
            subprocess.run(
                [ld_lld, "-nostdlib", "--entry=_start", "-Ttext=0x40000000",
                 "--gc-sections", "-o", str(image), str(start), *objects],
                check=True, cwd=ROOT)
            completed = subprocess.run(
                [qemu, "-M", "virt", "-cpu", "cortex-a57", "-nographic",
                 "-semihosting-config", "enable=on,target=native",
                 "-monitor", "none", "-net", "none", "-kernel", str(image)],
                check=True, cwd=ROOT, capture_output=True, text=True,
                timeout=60,
                env={**os.environ, "QEMU_AUDIO_DRV": "none"},
            )
            self.assertIn(expected, completed.stdout)

    def test_bare_metal_smoke(self) -> None:
        self._build_and_run(
            "smoke",
            [
                ROOT / "tests" / "age_qemu_smoke.c",
                ROOT / "core" / "age_arm64_pt.c",
                ROOT / "core" / "age_trace.c",
                ROOT / "core" / "age_physmem.c",
            ],
            "QEMU age smoke: OK",
        )

    def test_task_query_and_batch_harness(self) -> None:
        self._build_and_run(
            "api",
            [
                ROOT / "tests" / "age_api_harness.c",
                ROOT / "tests" / "age_qemu_libc.c",
                ROOT / "core" / "age_api.c",
                ROOT / "core" / "age_model.c",
                ROOT / "core" / "age_task.c",
                ROOT / "core" / "age_trace.c",
                ROOT / "core" / "age_arm64_pt.c",
                ROOT / "core" / "age_kernel_task.c",
                ROOT / "core" / "age_physmem.c",
            ],
            "age api harness: OK",
        )

    def test_display_harness(self) -> None:
        self._build_and_run(
            "display",
            [
                ROOT / "tests" / "age_display_harness.c",
                ROOT / "tests" / "age_qemu_libc.c",
                ROOT / "resident" / "age_resident_display.c",
            ],
            "age display harness: OK",
        )

    def test_hook_harness(self) -> None:
        self._build_and_run(
            "hook",
            [
                ROOT / "tests" / "age_ext_hook_harness.c",
                ROOT / "tests" / "age_qemu_libc.c",
                ROOT / "resident" / "age_resident_ext.c",
            ],
            "age ext hook harness: OK",
        )


if __name__ == "__main__":
    unittest.main()
