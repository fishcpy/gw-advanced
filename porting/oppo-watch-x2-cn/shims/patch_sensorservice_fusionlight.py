#!/usr/bin/env python3
"""
Patch OPPO OWW251 ARM32 /system/lib/libsensorservice.so to bypass FusionLight::process()
inside SensorService::threadLoop().

Why this patch is required on Samsung SM-L705F:
  OPPO's stock SensorService instantiates FusionLight (`need FusionLight == 1`) and
  runs `mFusionLight->process()` on every SENSOR_TYPE_LIGHT (type == 5) event.
  FusionLight reads OPPO-specific `/sys/class/backlight/panel0-backlight/brightness`
  and `/proc/oppoAls/*` calibration files; when absent on SM-L705F it logs
  `BRIGHTFILE is NULL` and divides by zero, overwriting `event.light` with `inf`
  (`finalLightValue=inf level = 0`), breaking auto-brightness and any light-sensor client.

Why we CANNOT use `setprop fusionlight.fusiontest 1`:
  Setting `fusionlight.fusiontest=1` leaves `mFusionLight` (`[this+0x108]`) as NULL,
  which causes SIGSEGV in `SensorService::enable()` / `disable()` where three
  `mFusionLight->recordConnection()` call sites dereference `[this+0x108]` without a
  NULL check (verified in both A.125 and A.319 ARM32 Thumb-2 disassembly).

Safe 2-byte Thumb-2 patch (pattern-verified across both A.125 and A.319):
  In `SensorService::threadLoop()` right before invoking `mFusionLight->process()`:
    A.125 file offset 0x1ee26 (VA 0x1fe26)
    A.319 file offset 0x1ef4a (VA 0x1ff4a)
    Original:  09 fb 01 02  90 68        05 28        2c d1        14 ac 64 21 2c 96 20 46 00 f9
                            ldr r0,[r2,#8]; cmp r0,#5; bne.n +0x5c
    Patched:   09 fb 01 02  90 68        05 28        2c e0        14 ac 64 21 2c 96 20 46 00 f9
                            ldr r0,[r2,#8]; cmp r0,#5; b.n   +0x5c

  `mFusionLight` remains non-null so `recordConnection()` never faults, while
  `threadLoop()` skips `FusionLight::process()` unconditionally and passes raw
  calibrated SM-L705F STK31E15 lux values straight through to clients.
"""

from __future__ import annotations

import pathlib
import sys

# 20-byte unique Thumb-2 instruction context verified identical in OWW251 A.125 & A.319.
ORIG_SEQ = bytes.fromhex("09fb0102906805282cd114ac64212c96204600f9")
REPL_SEQ = bytes.fromhex("09fb0102906805282ce014ac64212c96204600f9")
BRANCH_OFFSET_IN_SEQ = 8  # `2c d1` (bne.n +0x5c) -> `2c e0` (b.n +0x5c)


def patch_bytes(data: bytes) -> tuple[bytes, int, bool]:
    """Return (patched_bytes, patch_file_offset, already_patched)."""
    orig_hits = []
    start = 0
    while True:
        idx = data.find(ORIG_SEQ, start)
        if idx < 0:
            break
        orig_hits.append(idx)
        start = idx + 1

    repl_hits = []
    start = 0
    while True:
        idx = data.find(REPL_SEQ, start)
        if idx < 0:
            break
        repl_hits.append(idx)
        start = idx + 1

    if len(orig_hits) == 0 and len(repl_hits) == 1:
        return data, repl_hits[0] + BRANCH_OFFSET_IN_SEQ, True

    if len(orig_hits) != 1 or len(repl_hits) != 0:
        raise RuntimeError(
            f"Unexpected FusionLight pattern matches: orig={len(orig_hits)} ({[hex(x) for x in orig_hits]}), "
            f"patched={len(repl_hits)} ({[hex(x) for x in repl_hits]})"
        )

    hit = orig_hits[0]
    buf = bytearray(data)
    buf[hit : hit + len(ORIG_SEQ)] = REPL_SEQ
    return bytes(buf), hit + BRANCH_OFFSET_IN_SEQ, False


def main() -> int:
    if len(sys.argv) not in (2, 3):
        print(f"Usage: {sys.argv[0]} <src/libsensorservice.so> [dst/libsensorservice.so]", file=sys.stderr)
        return 2

    src = pathlib.Path(sys.argv[1])
    dst = pathlib.Path(sys.argv[2]) if len(sys.argv) == 3 else src

    raw = src.read_bytes()
    patched, off, already = patch_bytes(raw)
    dst.parent.mkdir(parents=True, exist_ok=True)
    dst.write_bytes(patched)

    if already:
        print(f"[INFO] Already patched @ 0x{off:x}: FusionLight::process() bypass ({dst})")
    else:
        print(f"[PASS] Patched 0x{off:x} (2cd1 -> 2ce0): bypassed FusionLight::process() in {dst}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
