# SM8750 SDE Direct Hardware Rendering (`sde_render`)

`examples/xox/sde_render/` is an EL1 XOX module targeting Qualcomm Snapdragon 8
Elite (SM8750 / DPU 11.x, Lenovo Legion Tab Y700 Gen 4 `tb322fc`). It renders
hardware solid-fill color blocks / rectangle overlays directly through SDE MMIO
from AGE EL1 without going through Linux DRM commits.

## Verified SM8750 / DPU 12.0 Hardware Map (`tb322fc`)

Verified directly against `dist/tb322fc/running.dtb`, disassembly of
`dist/tb322fc/msm_drm.ko`, and live on-device MMIO probes (`mdss_rev = 0xC0000000`):

- **MDSS MMIO Window**: `0x0AE00000`, size `0x00093800` (page-aligned `0x94000`,
  exposed via `AGE_MMIO_ALLOW_BASE` / `AGE_MMIO_ALLOW_SIZE` on `tb322fc`).
- **Base Address Rule**: `sde_kms->mmio` maps `0x0AE00000` (`mdp_phys`). All
  block offsets (`SSPP`, `LM`, `CTL`) are directly relative to `0x0AE00000`
  (only `MDP_TOP` uses `qcom,sde-off = 0x1000` -> `0x0AE01000`):
  - `CTL0 = 0x0AE16000`, `LM0 = 0x0AE45000`, `LM1 = 0x0AE46000`
  - `VIG0..3 = 0x0AE05000..0x0AE0B000`, `DMA0..5 = 0x0AE25000..0x0AE2F000`
- **Panel Geometry**: Dual-LM DSI video mode, `1904 x 3040` total
  (`LM0 = [0, 952)`, `LM1 = [952, 1904)`). On `tb322fc`, `LM1_OP_MODE` sets
  bit 31 (`0x80000000`, `SPLIT_LEFT_RIGHT`), so right-half SSPPs use global
  panel X coordinates (`952..1903`).
- **DPU 12.0 Registers**:
  - `SSPP_CLK_CTRL (+0x330)` bit 0 forces the SSPP clock on while active and is
    restored on clear.
  - `SSPP_SRC_FORMAT (+0x30)` bit 22 (`0x00400000`) enables hardware `SOLID_FILL`,
    paired with `SSPP_SRC_CONSTANT_COLOR (+0x3C)` and `SSPP_SRC_OP_MODE (+0x38) = 0x80000000`.
  - Layer Mixer stages `0..10` live at `0x40 + stage * 0x30`:
    `+0x00 LM_BLENDn_OP` (requires bit 30 `COLOR3_EN = 0x40000000`: `0x40000100`
    const alpha, `0x40000602` src-over),
    `+0x04 LM_BLENDn_FG_SRC_SEL_V1` (`0xC0C0` empty, `0xC000..0xC005` DMA0..5,
    `0xC040..0xC043` VIG0..3), `+0x08 LM_BLENDn_CONST_ALPHA_V1`
    (10-bit `(fg_alpha10 << 16) | bg_alpha10`, `0x3FF` = 100%).
  - `CTL0` active & flush registers: `CTL_FETCH_PIPE_ACTIVE (+0xFC)`,
    `CTL_PIPE_ACTIVE (+0x12C)`, `CTL_LM_ACTIVE (+0x130)`, `CTL_FLUSH (+0x18)`
    (video mode auto-latches and clears to `0` on next VSYNC).

## Service Methods (`sde_render`, UUID `a6e4c100-5344-4501-0000-000000000001`)

| ID | Method | Purpose |
| --- | --- | --- |
| 1 | `SDE_METHOD_INFO` | Reports panel geometry, MMIO base, `direct_mmio_ready`, and RM pin state |
| 2 | `SDE_METHOD_SCAN_RM` | Walks Linux `swapper_pg_dir` to enumerate `struct sde_rm` blocks |
| 3 | `SDE_METHOD_PIN_BLK` | Pins an idle block in `sde_rm_hw_blk->rsvp` (zero KCFI risk) |
| 4 | `SDE_METHOD_UNPIN_BLK` | Restores original `rsvp` pointer |
| 5 | `SDE_METHOD_COMPOSE_PLAN` | Computes the verified MMIO register write sequence without writing |
| 6 | `SDE_METHOD_MMIO_READ` | Guarded 32-bit read inside `0x0AE00000 + 0x93800` |
| 7 | `SDE_METHOD_MMIO_WRITE` | Reserved for ABI compatibility. Always returns `AGE_EPERM` with no response payload. |
| 8 | `SDE_METHOD_DRAW_RECT` | Draws a single solid-fill or IOVA rectangle overlay on one LM |
| 9 | `SDE_METHOD_CLEAR_RECT` | Clears all active overlay slots and restores LM, `SSPP_CLK_CTRL`, and CTL bits |
| 10 | `SDE_METHOD_DRAW_BATCH` | Renders up to 4 hardware slots with automatic cross-`x=952` dual-LM split, idle SSPP/stage auto-selection, single atomic `CTL_FLUSH`, and VSYNC-synchronized EL1 keep-alive thread |
| 11 | `SDE_METHOD_PROBE_HW` | Read-only hardware probe (`HW_REV`, `CTL` active pipes, `LM0`/`LM1` 11 stages) |
| 12 | `SDE_METHOD_STATS` | Read-only (or `--reset`) EL1 VSYNC & keep-alive telemetry (`vsync_frames`, `pre_repairs`, `flush_repairs`, `vsync_dirty_latches`, `vsync_gap_crossings`, `max_gap_us`) |
| 13 | `SDE_METHOD_RESUME` | Restores the last suspended overlay snapshot with fresh idle SSPP/LM auto-allocation after display wake (idempotent if already active; returns `AGE_ESTATE` while display timing or Linux pipes are not ready, `AGE_ENOENT` if cleared) |

### Register write policy

Treat requests forwarded by `age_bridge` as user input. The Linux gateway's
module ID and the MDSS address allowlist cannot authorize register writes.
Each SDE method must validate its inputs and determine the registers and
permitted values internally. Never expose caller-selected register writes
through a service method, including debug or batch operations.

Method 7 stays disabled for all callers. The CLI has no `write` command.
Use `draw`, `demo`, `clear` or `resume` for overlay changes. Run
`python3 -m unittest discover -s tests -p test_age_mmio.py` from the project
root to check that denied requests make zero MMIO writes.

### Anti-Flicker & Suspend Safety (`--keep-alive`)

- **Zero-Premature-Flush Sync**: While `CTL_FLUSH == 0` (Linux mid-commit), EL1 silently pre-heals `LM`/`CTL_PIPE_ACTIVE` without writing `CTL_FLUSH`; once Linux writes `CTL_FLUSH != 0`, EL1 immediately ORs the overlay flush bits before VSYNC latch.
- **Early-Scanout Safe IPC Yield**: The EL1 guard thread only yields back to `age_resident_run()` inside `INTF1_LINE_COUNT` `[80..1500]` (leaving `>= 2.8 ms` before VSYNC at 165 Hz) when either idle or the current frame's `CTL_FLUSH` already carries all overlay bits.
- **Display Suspend Auto-Park & Wake Resume**: If `INTF1_TIMING_ENGINE_EN` drops `1 -> 0`, `CTL_LM_ACTIVE == 0`, or Linux clears all of its own `CTL_PIPE_ACTIVE` / `CTL_FETCH_PIPE_ACTIVE` bits for `>= 2 ms`, the guard thread snapshots the active request, releases CTL active bits, and parks with zero MDSS MMIO traffic before MDSS GDSC power collapse. On wake, `sde_resume_daemon.sh` waits until MDSS `runtime_status == active`, DSI-1 `dpms == On`, and panel backlight `> 0`, then invokes `SDE_METHOD_RESUME` (method 13).

## Build & Host Verification

```bash
# Build module.xox (requires Android NDK Clang in PATH)
make -C examples/xox/sde_render clean all verify

# Build tb322fc firmware with guarded MMIO allowlist enabled
make PLATFORM=tb322fc AGE_FAILOVER=1 -j8 all verify layout-check

# Verify host CLI struct layout and age_bridge response parser
python3 examples/xox/sde_render/sde_ctl.py self-test
```

## On-Device Acceptance (`tb322fc`)

Keep the screen awake before issuing MMIO commands so the MDSS power domain and
clocks remain powered.

1. Repack a temporary unsigned boot image (never overwrite `boot_a_backup_orig.img`):
   ```bash
   make PLATFORM=tb322fc AGE_FAILOVER=1 unsigned-boot \
       BOOT_TEMPLATE=dist/tb322fc/boot_a_backup_orig.img \
       BOOT_OUTPUT=dist/tb322fc/boot_a_age_mmio_test.img
   ```
2. Boot temporarily via `fastboot boot` (unlocked bootloader):
   ```bash
   adb reboot bootloader
   fastboot boot dist/tb322fc/boot_a_age_mmio_test.img
   ```
3. Load `age_ring_map.ko` (if not already loaded) and deploy `module.xox`:
   ```bash
   adb shell su -c "insmod /data/local/tmp/age/age_ring_map.ko"
   python3 examples/xox/sde_render/sde_ctl.py deploy
   ```
4. Verify guarded MMIO readiness and probe live SDE hardware state:
   ```bash
   python3 examples/xox/sde_render/sde_ctl.py info
   python3 examples/xox/sde_render/sde_ctl.py probe
   ```
5. Render test-data color blocks directly via SDE MMIO (including cross-`x=952`
   dual-LM split) and verify visual display, then clear cleanly:
   ```bash
   python3 examples/xox/sde_render/sde_ctl.py demo --pattern cross --keep-alive
   python3 examples/xox/sde_render/sde_ctl.py probe
   python3 examples/xox/sde_render/sde_ctl.py stats
   python3 examples/xox/sde_render/sde_ctl.py clear
   ```
