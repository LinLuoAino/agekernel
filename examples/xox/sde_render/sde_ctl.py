#!/usr/bin/env python3
"""Host/device CLI controller for the SM8750 `sde_render` XOX service.

Packs and unpacks `sde_render_api.h` binary structs and drives `age_bridge`
over `adb shell` (or `--dry-run` locally without a device attached).
"""

from __future__ import annotations

import argparse
import re
import shlex
import struct
import subprocess
import sys
from pathlib import Path
from typing import Iterable, List, Sequence, Tuple

SERVICE_NAME = "sde_render"
SERVICE_UUID = "a6e4c100534445010000000000000001"

METHOD_INFO = 1
METHOD_COMPOSE_PLAN = 5
METHOD_MMIO_READ = 6
METHOD_MMIO_WRITE = 7
METHOD_DRAW_RECT = 8
METHOD_CLEAR_RECT = 9
METHOD_DRAW_BATCH = 10
METHOD_PROBE_HW = 11
METHOD_STATS = 12
METHOD_RESUME = 13

DRAW_FLAG_KEEP_ALIVE = 1 << 0
DRAW_FLAG_AUTO_LM = 1 << 1
AUTO_SELECT = 0xFFFFFFFF
MAX_OVERLAYS = 4
LM_BLEND_FG_SRC_SEL_NONE = 0x0000C0C0

SSPP_NAMES = (
    "VIG0", "VIG1", "VIG2", "VIG3",
    "DMA0", "DMA1", "DMA2", "DMA3", "DMA4", "DMA5",
)

# CTL_PIPE_ACTIVE / CTL_FETCH_PIPE_ACTIVE bit -> SSPP name
ACTIVE_BIT_NAMES = {
    16: "VIG0", 17: "VIG1", 18: "VIG2", 19: "VIG3",
    0: "DMA0", 1: "DMA1", 2: "DMA2", 3: "DMA3", 4: "DMA4", 5: "DMA5",
}

FG_CODE_NAMES = {
    0x40: "VIG0", 0x41: "VIG1", 0x42: "VIG2", 0x43: "VIG3",
    0x00: "DMA0", 0x01: "DMA1", 0x02: "DMA2", 0x03: "DMA3",
    0x04: "DMA4", 0x05: "DMA5",
}

# Struct formats verified against sde_render_api.h (aarch64 little-endian ABI)
FMT_INFO_RESP = "<6I4Q4I"          # 72 bytes
FMT_MMIO_REQ = "<2I"               # 8 bytes
FMT_MMIO_RESP = "<Q2I"             # 16 bytes
FMT_DRAW_REQ = "<6IQ6I"            # 56 bytes
FMT_DRAW_RESP = "<12I"             # 48 bytes
FMT_BATCH_RECT = "<8I"             # 32 bytes
FMT_BATCH_HDR = "<4I"              # 16 bytes
FMT_BATCH_REQ = "<4I" + "8I" * MAX_OVERLAYS   # 144 bytes
FMT_BATCH_RESP = "<8I" + "8I" * MAX_OVERLAYS  # 160 bytes
FMT_PROBE_REQ = "<2I"              # 8 bytes
FMT_PROBE_RESP = "<8I11I11I2I"     # 128 bytes
FMT_STATS_REQ = "<2I"              # 8 bytes
FMT_STATS_RESP = "<12I"            # 48 bytes
FMT_RESUME_RESP = "<4I"            # 16 bytes

DEMO_PATTERNS = {
    # 1 cross-LM-split red bar (splits into LM0 + LM1 = 2 slots) + green left + blue right = 4 slots
    "cross": [
        (652, 240, 600, 180, 0xE6FF2828),  # spans x=952 split (652..1252)
        (80, 560, 420, 220, 0xCC18E060),   # left LM0
        (1120, 560, 420, 220, 0xCC2080FF), # right LM1
    ],
    # 4 vertical color blocks (2 on LM0, 2 on LM1)
    "bars": [
        (64, 300, 360, 480, 0xFFFF2020),
        (500, 300, 360, 480, 0xFF20E040),
        (1044, 300, 360, 480, 0xFF2070FF),
        (1480, 300, 360, 480, 0xE6FFD020),
    ],
    # 4 corner alignment markers on 1904x3040 panel
    "corners": [
        (48, 120, 240, 240, 0xFFFF3030),
        (1616, 120, 240, 240, 0xFF30FF30),
        (48, 2680, 240, 240, 0xFF3080FF),
        (1616, 2680, 240, 240, 0xFFFFFF30),
    ],
}

CALL_HEADER_RE = re.compile(
    r"call\s+service=\S+\s+method=(\d+)\s+status=(-?\d+)\s+resp_len=(\d+)"
)
HEXDUMP_LINE_RE = re.compile(r"^\s*([0-9a-fA-F]{4}):\s+([0-9a-fA-F ]+)\s*$")


def parse_u32(text: str) -> int:
    val = int(text, 0)
    if val < 0 or val > 0xFFFFFFFF:
        raise ValueError(f"uint32 out of range: {text}")
    return val


def pack_mmio_req(offset: int, value: int = 0) -> bytes:
    return struct.pack(FMT_MMIO_REQ, offset, value)


def unpack_mmio_resp(data: bytes) -> dict:
    phys_addr, offset, value = struct.unpack_from(FMT_MMIO_RESP, data, 0)
    return {"phys_addr": phys_addr, "offset": offset, "value": value}


def unpack_info_resp(data: bytes) -> dict:
    vals = struct.unpack_from(FMT_INFO_RESP, data, 0)
    keys = (
        "abi_version", "panel_width", "panel_height", "sspp_count",
        "lm_count", "ctl_count", "mdp_phys_base", "sde_top_phys",
        "attached_rm_va", "swapper_pgd_pa", "pinned_count",
        "pinned_blk_type", "pinned_blk_id", "direct_mmio_ready",
    )
    return dict(zip(keys, vals))


def pack_draw_req(
    x: int,
    y: int,
    width: int,
    height: int,
    argb8888: int,
    sspp_index: int = 9,
    lm_index: int = 0,
    ctl_index: int = 0,
    blend_stage: int = 10,
    flags: int = 0,
    stride_bytes: int = 0,
    fb_iova: int = 0,
) -> bytes:
    return struct.pack(
        FMT_DRAW_REQ,
        x, y, width, height, argb8888, stride_bytes,
        fb_iova,
        sspp_index, lm_index, ctl_index, blend_stage, flags, 0,
    )


def unpack_draw_resp(data: bytes) -> dict:
    vals = struct.unpack_from(FMT_DRAW_RESP, data, 0)
    keys = (
        "applied_writes", "sspp_index", "lm_index", "ctl_index",
        "blend_stage", "local_x", "fg_src_sel", "ctl_pipe_active",
        "ctl_fetch_active", "ctl_flush_mask", "keep_alive", "refresh_count",
    )
    return dict(zip(keys, vals))


def pack_batch_req(
    rects: Sequence[Tuple[int, int, int, int, int, int, int]],
    ctl_index: int = 0,
    flags: int = 0,
) -> bytes:
    if not rects or len(rects) > MAX_OVERLAYS:
        raise ValueError(f"rect_count must be 1..{MAX_OVERLAYS}, got {len(rects)}")
    buf = bytearray(struct.pack(FMT_BATCH_HDR, ctl_index, flags, len(rects), 0))
    for i in range(MAX_OVERLAYS):
        if i < len(rects):
            x, y, w, h, color, sspp, stage = rects[i]
            buf += struct.pack(FMT_BATCH_RECT, x, y, w, h, color, sspp, stage, 0)
        else:
            buf += struct.pack(FMT_BATCH_RECT, 0, 0, 0, 0, 0, 0, 0, 0)
    return bytes(buf)


def unpack_batch_resp(data: bytes) -> dict:
    hdr = struct.unpack_from("<8I", data, 0)
    slot_count = hdr[0]
    slots = []
    off = 32
    for i in range(min(slot_count, MAX_OVERLAYS)):
        s = struct.unpack_from("<8I", data, off + i * 32)
        slots.append({
            "sspp_index": s[0],
            "lm_index": s[1],
            "blend_stage": s[2],
            "local_x": s[3],
            "y": s[4],
            "width": s[5],
            "height": s[6],
            "fg_src_sel": s[7],
        })
    return {
        "slot_count": slot_count,
        "applied_writes": hdr[1],
        "ctl_index": hdr[2],
        "ctl_pipe_active": hdr[3],
        "ctl_fetch_active": hdr[4],
        "ctl_flush_mask": hdr[5],
        "keep_alive": hdr[6],
        "refresh_count": hdr[7],
        "slots": slots,
    }


def pack_probe_req(ctl_index: int = 0) -> bytes:
    return struct.pack(FMT_PROBE_REQ, ctl_index, 0)


def pack_stats_req(reset: bool = False) -> bytes:
    return struct.pack(FMT_STATS_REQ, 1 if reset else 0, 0)


def unpack_stats_resp(data: bytes) -> dict:
    vals = struct.unpack_from(FMT_STATS_RESP, data, 0)
    keys = (
        "vsync_frames", "pre_repairs", "flush_repairs", "sspp_repairs",
        "vsync_dirty_latches", "vsync_gap_crossings", "yield_count",
        "max_gap_us", "last_frame", "last_line", "last_flush",
        "last_dirty_reason",
    )
    return dict(zip(keys, vals))


def unpack_resume_resp(data: bytes) -> dict:
    vals = struct.unpack_from(FMT_RESUME_RESP, data, 0)
    return {
        "resumed_kind": vals[0],
        "slot_count": vals[1],
        "keep_alive": vals[2],
        "reserved": vals[3],
    }


def unpack_probe_resp(data: bytes) -> dict:
    vals = struct.unpack_from(FMT_PROBE_RESP, data, 0)
    return {
        "mdss_hw_rev": vals[0],
        "sde_top_hw_rev": vals[1],
        "ctl_index": vals[2],
        "ctl_fetch_active": vals[3],
        "ctl_pipe_active": vals[4],
        "ctl_lm_active": vals[5],
        "lm0_out_size": vals[6],
        "lm1_out_size": vals[7],
        "lm0_stage_sel": list(vals[8:19]),
        "lm1_stage_sel": list(vals[19:30]),
        "active_overlay_count": vals[30],
        "refresh_count": vals[31],
    }


def parse_age_bridge_call_output(output: str) -> Tuple[int, int, bytes]:
    """Parse `age_bridge call` stdout into (status, resp_len, raw_bytes)."""
    m = CALL_HEADER_RE.search(output)
    if not m:
        raise RuntimeError(f"unexpected age_bridge output:\n{output.strip()}")
    status = int(m.group(2))
    resp_len = int(m.group(3))
    raw = bytearray()
    for line in output.splitlines():
        hm = HEXDUMP_LINE_RE.match(line)
        if not hm:
            continue
        for tok in hm.group(2).split():
            raw.append(int(tok, 16))
    return status, resp_len, bytes(raw[:resp_len])


def decode_active_pipes(mask: int) -> str:
    names = [name for bit, name in sorted(ACTIVE_BIT_NAMES.items()) if mask & (1 << bit)]
    return ",".join(names) if names else "(none)"


def decode_fg_sel(val: int) -> str:
    if val == LM_BLEND_FG_SRC_SEL_NONE or val == 0:
        return "NONE"
    code = val & 0xFF
    rec = "rec1" if (code & 0x10) else "rec0"
    base = code & ~0x10
    name = FG_CODE_NAMES.get(base, f"0x{code:02x}")
    return f"{name}:{rec}(0x{val:04x})"


def decode_dim(val: int) -> str:
    return f"{val & 0xFFFF}x{(val >> 16) & 0xFFFF}"


def parse_rect_spec(spec: str) -> Tuple[int, int, int, int, int, int, int]:
    """Parse `x,y,w,h,argb8888[,sspp[,stage]]` into a batch rect tuple."""
    parts = [p.strip() for p in spec.split(",")]
    if len(parts) < 5 or len(parts) > 7:
        raise ValueError(f"expected x,y,w,h,color[,sspp[,stage]], got: {spec}")
    x, y, w, h, color = (parse_u32(p) for p in parts[:5])
    sspp = parse_u32(parts[5]) if len(parts) >= 6 else AUTO_SELECT
    stage = parse_u32(parts[6]) if len(parts) >= 7 else AUTO_SELECT
    return (x, y, w, h, color, sspp, stage)


def build_adb_cmd(args: argparse.Namespace, remote_cmd: str) -> List[str]:
    cmd = [args.adb]
    if args.serial:
        cmd += ["-s", args.serial]
    if args.su_mode == "su-c":
        cmd += ["shell", f"su -c {shlex.quote(remote_cmd)}"]
    else:
        cmd += ["shell", remote_cmd]
    return cmd


def invoke_service(
    args: argparse.Namespace,
    method_id: int,
    req_bytes: bytes = b"",
) -> Tuple[int, int, bytes]:
    remote = f"{args.bridge} call {args.service} {method_id}"
    if req_bytes:
        remote += f" {req_bytes.hex()}"
    cmd = build_adb_cmd(args, remote)
    if args.dry_run:
        print("DRY-RUN:", " ".join(cmd))
        if req_bytes:
            print(f"REQ ({len(req_bytes)} bytes): {req_bytes.hex()}")
        return 0, 0, b""
    proc = subprocess.run(cmd, capture_output=True, text=True)
    combined = (proc.stdout or "") + (proc.stderr or "")
    if proc.returncode != 0 and "call service=" not in combined:
        raise RuntimeError(f"adb/age_bridge failed (rc={proc.returncode}):\n{combined.strip()}")
    return parse_age_bridge_call_output(combined)


def cmd_deploy(args: argparse.Namespace) -> int:
    xox_path = Path(args.xox)
    if not xox_path.is_file():
        raise FileNotFoundError(f"module.xox not found: {xox_path}")
    push_cmd = [args.adb] + (["-s", args.serial] if args.serial else []) + [
        "push", str(xox_path), args.remote_xox
    ]
    load_cmd = build_adb_cmd(args, f"{args.bridge} load {args.remote_xox}")
    if args.dry_run:
        print("DRY-RUN:", " ".join(push_cmd))
        print("DRY-RUN:", " ".join(load_cmd))
        return 0
    for c in (push_cmd, load_cmd):
        proc = subprocess.run(c, capture_output=True, text=True)
        sys.stdout.write(proc.stdout)
        sys.stderr.write(proc.stderr)
        if proc.returncode != 0:
            return proc.returncode
    return 0


def cmd_info(args: argparse.Namespace) -> int:
    st, rlen, raw = invoke_service(args, METHOD_INFO)
    if args.dry_run:
        return 0
    print(f"status={st} resp_len={rlen}")
    if st != 0 or len(raw) < struct.calcsize(FMT_INFO_RESP):
        return 1
    info = unpack_info_resp(raw)
    print(
        f"abi=0x{info['abi_version']:x} panel={info['panel_width']}x{info['panel_height']} "
        f"sspp={info['sspp_count']} lm={info['lm_count']} ctl={info['ctl_count']}"
    )
    print(
        f"mdp_phys=0x{info['mdp_phys_base']:x} sde_top=0x{info['sde_top_phys']:x} "
        f"direct_mmio_ready={info['direct_mmio_ready']}"
    )
    print(
        f"rm_va=0x{info['attached_rm_va']:x} pgd_pa=0x{info['swapper_pgd_pa']:x} "
        f"pinned={info['pinned_count']} (type={info['pinned_blk_type']} id={info['pinned_blk_id']})"
    )
    return 0


def cmd_probe(args: argparse.Namespace) -> int:
    req = pack_probe_req(args.ctl)
    st, rlen, raw = invoke_service(args, METHOD_PROBE_HW, req)
    if args.dry_run:
        return 0
    print(f"status={st} resp_len={rlen}")
    if st != 0 or len(raw) < struct.calcsize(FMT_PROBE_RESP):
        return 1
    pr = unpack_probe_resp(raw)
    print(
        f"mdss_rev=0x{pr['mdss_hw_rev']:08x} sde_top_rev=0x{pr['sde_top_hw_rev']:08x} "
        f"ctl={pr['ctl_index']} active_overlays={pr['active_overlay_count']} "
        f"refreshes={pr['refresh_count']}"
    )
    print(
        f"ctl_pipe_active=0x{pr['ctl_pipe_active']:08x} [{decode_active_pipes(pr['ctl_pipe_active'])}] "
        f"ctl_fetch_active=0x{pr['ctl_fetch_active']:08x} ctl_lm_active=0x{pr['ctl_lm_active']:08x}"
    )
    print(
        f"lm0_out={decode_dim(pr['lm0_out_size'])} lm1_out={decode_dim(pr['lm1_out_size'])}"
    )
    for lm_name, key in (("LM0", "lm0_stage_sel"), ("LM1", "lm1_stage_sel")):
        entries = [f"s{i}={decode_fg_sel(v)}" for i, v in enumerate(pr[key])]
        print(f"  {lm_name}: " + " ".join(entries))
    return 0


def cmd_read(args: argparse.Namespace) -> int:
    req = pack_mmio_req(parse_u32(args.offset), 0)
    st, rlen, raw = invoke_service(args, METHOD_MMIO_READ, req)
    if args.dry_run:
        return 0
    print(f"status={st} resp_len={rlen}")
    if st != 0 or len(raw) < struct.calcsize(FMT_MMIO_RESP):
        return 1
    resp = unpack_mmio_resp(raw)
    print(f"phys=0x{resp['phys_addr']:08x} off=0x{resp['offset']:x} val=0x{resp['value']:08x}")
    return 0


def cmd_write(args: argparse.Namespace) -> int:
    req = pack_mmio_req(parse_u32(args.offset), parse_u32(args.value))
    st, rlen, raw = invoke_service(args, METHOD_MMIO_WRITE, req)
    if args.dry_run:
        return 0
    print(f"status={st} resp_len={rlen}")
    if st != 0 or len(raw) < struct.calcsize(FMT_MMIO_RESP):
        return 1
    resp = unpack_mmio_resp(raw)
    print(f"phys=0x{resp['phys_addr']:08x} off=0x{resp['offset']:x} wrote=0x{resp['value']:08x}")
    return 0


def cmd_draw(args: argparse.Namespace) -> int:
    flags = 0
    if args.keep_alive:
        flags |= DRAW_FLAG_KEEP_ALIVE
    if args.auto_lm:
        flags |= DRAW_FLAG_AUTO_LM
    req = pack_draw_req(
        x=parse_u32(args.x),
        y=parse_u32(args.y),
        width=parse_u32(args.w),
        height=parse_u32(args.h),
        argb8888=parse_u32(args.color),
        sspp_index=args.sspp,
        lm_index=args.lm,
        ctl_index=args.ctl,
        blend_stage=args.stage,
        flags=flags,
    )
    st, rlen, raw = invoke_service(args, METHOD_DRAW_RECT, req)
    if args.dry_run:
        return 0
    print(f"status={st} resp_len={rlen}")
    if st != 0 or len(raw) < struct.calcsize(FMT_DRAW_RESP):
        return 1
    r = unpack_draw_resp(raw)
    sname = SSPP_NAMES[r["sspp_index"]] if r["sspp_index"] < len(SSPP_NAMES) else str(r["sspp_index"])
    print(
        f"applied_writes={r['applied_writes']} pipe={sname} lm={r['lm_index']} "
        f"stage={r['blend_stage']} local_x={r['local_x']} fg_sel=0x{r['fg_src_sel']:04x}"
    )
    print(
        f"ctl_pipe_active=0x{r['ctl_pipe_active']:08x} flush=0x{r['ctl_flush_mask']:08x} "
        f"keep_alive={r['keep_alive']} refreshes={r['refresh_count']}"
    )
    return 0


def _run_batch(args: argparse.Namespace, rects: Sequence[Tuple[int, int, int, int, int, int, int]]) -> int:
    flags = DRAW_FLAG_KEEP_ALIVE if args.keep_alive else 0
    req = pack_batch_req(rects, ctl_index=args.ctl, flags=flags)
    st, rlen, raw = invoke_service(args, METHOD_DRAW_BATCH, req)
    if args.dry_run:
        return 0
    print(f"status={st} resp_len={rlen}")
    if st != 0 or len(raw) < struct.calcsize(FMT_BATCH_RESP):
        return 1
    r = unpack_batch_resp(raw)
    print(
        f"slots={r['slot_count']} writes={r['applied_writes']} ctl={r['ctl_index']} "
        f"pipe_active=0x{r['ctl_pipe_active']:08x} [{decode_active_pipes(r['ctl_pipe_active'])}] "
        f"flush=0x{r['ctl_flush_mask']:08x} keep_alive={r['keep_alive']}"
    )
    for i, slot in enumerate(r["slots"]):
        sname = SSPP_NAMES[slot["sspp_index"]] if slot["sspp_index"] < len(SSPP_NAMES) else str(slot["sspp_index"])
        print(
            f"  slot[{i}]: pipe={sname} lm={slot['lm_index']} stage={slot['blend_stage']} "
            f"rect=({slot['local_x']},{slot['y']},{slot['width']}x{slot['height']}) "
            f"fg_sel=0x{slot['fg_src_sel']:04x}"
        )
    return 0


def cmd_batch(args: argparse.Namespace) -> int:
    rects = [parse_rect_spec(s) for s in args.rect]
    return _run_batch(args, rects)


def cmd_demo(args: argparse.Namespace) -> int:
    pattern = DEMO_PATTERNS[args.pattern]
    rects = [(x, y, w, h, c, AUTO_SELECT, AUTO_SELECT) for (x, y, w, h, c) in pattern]
    return _run_batch(args, rects)


def cmd_clear(args: argparse.Namespace) -> int:
    st, rlen, _ = invoke_service(args, METHOD_CLEAR_RECT)
    if args.dry_run:
        return 0
    print(f"clear status={st} resp_len={rlen}")
    return 0 if st == 0 else 1


def cmd_stats(args: argparse.Namespace) -> int:
    req = pack_stats_req(reset=args.reset)
    st, rlen, raw = invoke_service(args, METHOD_STATS, req)
    if args.dry_run:
        return 0
    print(f"status={st} resp_len={rlen}")
    if st != 0 or len(raw) < struct.calcsize(FMT_STATS_RESP):
        return 1
    d = unpack_stats_resp(raw)
    print(
        f"vsync_frames={d['vsync_frames']} pre_repairs={d['pre_repairs']} "
        f"flush_repairs={d['flush_repairs']} sspp_repairs={d['sspp_repairs']}"
    )
    print(
        f"vsync_dirty_latches={d['vsync_dirty_latches']} "
        f"vsync_gap_crossings={d['vsync_gap_crossings']} "
        f"yields={d['yield_count']} max_gap_us={d['max_gap_us']}"
    )
    print(
        f"last_frame={d['last_frame']} last_line={d['last_line']} "
        f"last_flush=0x{d['last_flush']:08x} last_dirty=0x{d['last_dirty_reason']:x}"
    )
    return 0


def cmd_resume(args: argparse.Namespace) -> int:
    st, rlen, raw = invoke_service(args, METHOD_RESUME)
    if args.dry_run:
        return 0
    print(f"status={st} resp_len={rlen}")
    if st != 0 or len(raw) < struct.calcsize(FMT_RESUME_RESP):
        return 1
    d = unpack_resume_resp(raw)
    kind_names = {0: "already_active", 1: "draw_rect", 2: "draw_batch"}
    print(
        f"resumed={kind_names.get(d['resumed_kind'], d['resumed_kind'])} "
        f"slots={d['slot_count']} keep_alive={d['keep_alive']}"
    )
    return 0


def self_test() -> int:
    assert struct.calcsize(FMT_INFO_RESP) == 72
    assert struct.calcsize(FMT_MMIO_REQ) == 8
    assert struct.calcsize(FMT_MMIO_RESP) == 16
    assert struct.calcsize(FMT_DRAW_REQ) == 56
    assert struct.calcsize(FMT_DRAW_RESP) == 48
    assert struct.calcsize(FMT_BATCH_REQ) == 144
    assert struct.calcsize(FMT_BATCH_RESP) == 160
    assert struct.calcsize(FMT_PROBE_REQ) == 8
    assert struct.calcsize(FMT_PROBE_RESP) == 128
    assert struct.calcsize(FMT_STATS_REQ) == 8
    assert struct.calcsize(FMT_STATS_RESP) == 48
    assert struct.calcsize(FMT_RESUME_RESP) == 16

    raw_draw = pack_draw_req(64, 128, 320, 160, 0xCCFF2010, flags=DRAW_FLAG_KEEP_ALIVE | DRAW_FLAG_AUTO_LM)
    assert len(raw_draw) == 56

    raw_batch = pack_batch_req(
        [(x, y, w, h, c, AUTO_SELECT, AUTO_SELECT) for (x, y, w, h, c) in DEMO_PATTERNS["cross"]],
        ctl_index=0,
        flags=DRAW_FLAG_KEEP_ALIVE,
    )
    assert len(raw_batch) == 144

    # Verify hexdump round-trip parsing matches age_bridge output format
    sample_resp = struct.pack(FMT_MMIO_RESP, 0x0AE01000, 0x1000, 0xB0000001)
    sample_text = (
        "call service=sde_render method=6 status=0 resp_len=16\n"
        "  0000: " + " ".join(f"{b:02x}" for b in sample_resp) + "\n"
    )
    st, rlen, parsed = parse_age_bridge_call_output(sample_text)
    assert st == 0 and rlen == 16 and parsed == sample_resp
    info = unpack_mmio_resp(parsed)
    assert info["phys_addr"] == 0x0AE01000 and info["value"] == 0xB0000001
    print("sde_ctl.py self-test: OK")
    return 0


def build_parser() -> argparse.ArgumentParser:
    default_xox = str(Path(__file__).resolve().parent / "module.xox")
    p = argparse.ArgumentParser(description="Control SM8750 sde_render XOX service via age_bridge")
    p.add_argument("--adb", default="adb", help="Path to adb executable")
    p.add_argument("--serial", default="", help="Optional adb device serial")
    p.add_argument("--bridge", default="/data/local/tmp/age/age_bridge", help="Remote age_bridge path")
    p.add_argument("--service", default=SERVICE_NAME, help="Service name or UUID")
    p.add_argument("--su-mode", choices=("su-c", "direct"), default="su-c", help="How to invoke remote shell")
    p.add_argument("--dry-run", action="store_true", help="Print adb commands without executing")

    sub = p.add_subparsers(dest="cmd", required=True)

    sp = sub.add_parser("deploy", help="Push module.xox and load it via age_bridge")
    sp.add_argument("--xox", default=default_xox)
    sp.add_argument("--remote-xox", default="/data/local/tmp/age/sde_render.xox")
    sp.set_defaults(func=cmd_deploy)

    sp = sub.add_parser("info", help="Query sde_render service info & direct_mmio_ready")
    sp.set_defaults(func=cmd_info)

    sp = sub.add_parser("probe", help="Read-only probe of MDSS HW_REV, CTL active pipes, LM0/LM1 stages")
    sp.add_argument("--ctl", type=int, default=0)
    sp.set_defaults(func=cmd_probe)

    sp = sub.add_parser("read", help="Read 32-bit SDE MMIO register (offset from 0x0AE00000)")
    sp.add_argument("offset")
    sp.set_defaults(func=cmd_read)

    sp = sub.add_parser("write", help="Write 32-bit SDE MMIO register (offset from 0x0AE00000)")
    sp.add_argument("offset")
    sp.add_argument("value")
    sp.set_defaults(func=cmd_write)

    sp = sub.add_parser("draw", help="Draw single solid-fill rectangle overlay")
    sp.add_argument("--x", required=True)
    sp.add_argument("--y", required=True)
    sp.add_argument("--w", required=True)
    sp.add_argument("--h", required=True)
    sp.add_argument("--color", default="0xE6FF2020", help="ARGB8888 color (e.g. 0xE6FF2020)")
    sp.add_argument("--sspp", type=int, default=9, help="SSPP index 0..9 (default 9 = DMA5)")
    sp.add_argument("--lm", type=int, default=0, help="LM index 0..7 (default 0)")
    sp.add_argument("--ctl", type=int, default=0, help="CTL index 0..5 (default 0)")
    sp.add_argument("--stage", type=int, default=10, help="Blend stage 0..10 (default 10)")
    sp.add_argument("--keep-alive", action="store_true", help="Re-apply on AGE_XOX_TICK")
    sp.add_argument("--auto-lm", action="store_true", help="Auto-select LM0/LM1 from x")
    sp.set_defaults(func=cmd_draw)

    sp = sub.add_parser("batch", help="Draw multiple rectangles with auto cross-952 LM split")
    sp.add_argument("--rect", action="append", required=True, help="x,y,w,h,color[,sspp[,stage]]")
    sp.add_argument("--ctl", type=int, default=0)
    sp.add_argument("--keep-alive", action="store_true")
    sp.set_defaults(func=cmd_batch)

    sp = sub.add_parser("demo", help="Render built-in test-data color blocks (cross|bars|corners)")
    sp.add_argument("--pattern", choices=tuple(DEMO_PATTERNS.keys()), default="cross")
    sp.add_argument("--ctl", type=int, default=0)
    sp.add_argument("--keep-alive", action="store_true")
    sp.set_defaults(func=cmd_demo)

    sp = sub.add_parser("clear", help="Clear all active overlays and restore LM/CLK/CTL registers")
    sp.set_defaults(func=cmd_clear)

    sp = sub.add_parser("stats", help="Read EL1 VSYNC & repair telemetry counters")
    sp.add_argument("--reset", action="store_true", help="Reset counters after reading")
    sp.set_defaults(func=cmd_stats)

    sp = sub.add_parser("resume", help="Restore last parked overlay after display wake")
    sp.set_defaults(func=cmd_resume)

    sp = sub.add_parser("self-test", help="Verify ABI struct sizes and age_bridge parser locally")
    sp.set_defaults(func=lambda _a: self_test())

    return p


def main(argv: Sequence[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    return int(args.func(args))


if __name__ == "__main__":
    raise SystemExit(main())
