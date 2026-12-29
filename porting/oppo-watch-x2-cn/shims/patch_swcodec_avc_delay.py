#!/usr/bin/env python3
"""Patch Android 11 OWW251 mediaswcodec libcodec2_soft_avcdec.so initial output.delay 8 -> 16.

Root cause (verified on SM-L705F 2026-12-29 logcat + ARM32 disassembly):
  In Android 11 C2SoftAvcDec::IntfImpl, C2PortActualDelayTuning::output is initialized
  to 8 frames with withRange(0, 16):
      0x2057c (file 0x1f57c): f04f 0908  mov.w r9, #8
      0x20586 (file 0x1f586): e9c4 5000  strd  r5, r0, [r4]      ; size=12, index=0x5000080e
      0x2058a (file 0x1f58a): 2010       movs  r0, #16
      0x2058c (file 0x1f58c): f8c4 9008  str.w r9, [r4, #8]      ; output.delay = 8
      0x20590 (file 0x1f590): f035 edbe  blx   operator new(16)  ; uses r0 = 16
      ...
      0x205e2 (file 0x1f5e2): e9cd 0960  strd  r0, r9, [sp,#384] ; reuses r9 = 8 (field offset!)

  For H.264 streams whose SPS VUI has bitstream_restriction_flag=0 (notably OPPO
  HeyRelax res/gl.mp4, res/5h.mp4, res/WA.mp4 and HeyOxygen res/MP.mp4), ITU-T H.264
  requires ih264d to allocate MaxDpbFrames = 16 before emitting the first output frame.
  With initial output.delay = 8, Android 11 CCodecBufferChannel caps in-flight input
  buffers at ~12..13 frames (8 + 4 pipeline slack), deadlocking before frame #16 can
  ever be queued. HeyRelax's MediaPlayerView waits forever for MEDIA_INFO_VIDEO_RENDERING_START
  (what=3) and stays frozen on the "1分钟 自然呼吸 [开始]" screen, and HeyOxygen's
  measuring animation MP.mp4 never starts rendering.

Fix (surgical 1-byte Thumb-2 patch at file offset 0x1f58e):
  At 0x2058c, r0 is ALREADY loaded with #16 (by 0x2058a: movs r0, #16) and r9 MUST remain #8
  for 0x205e2. Replacing `str.w r9, [r4, #8]` (c4 f8 08 90) with `str.w r0, [r4, #8]`
  (c4 f8 08 00) sets initial output.delay = 16 (matching the existing [0, 16] range),
  keeps r0 == 16 for operator new(16), and keeps r9 == 8 intact for C2ParamField.
  Once SPS is parsed, ih264d still dynamically lowers output.delay (e.g. to 2 for m5.mp4).
"""
from __future__ import annotations

import pathlib
import sys

FILE_OFF_START = 0x1F58A
ORIG_SEQ = bytes.fromhex("1020c4f8089035f0")
PATCH_SEQ = bytes.fromhex("1020c4f8080035f0")


def patch_libcodec2_soft_avcdec(src_path: pathlib.Path, dst_path: pathlib.Path) -> None:
    data = bytearray(src_path.read_bytes())
    end = FILE_OFF_START + len(ORIG_SEQ)
    if len(data) < end or data[:4] != b"\x7fELF":
        raise SystemExit(
            f"[ERROR] {src_path} is not a valid OWW251 libcodec2_soft_avcdec.so ELF"
        )

    cur = bytes(data[FILE_OFF_START:end])
    if cur == PATCH_SEQ:
        print(
            f"[PASS] {dst_path.name} C2SoftAvcDec output.delay already patched at "
            f"0x{FILE_OFF_START + 2:x} (c4f80890 -> c4f80800, delay 8 -> 16)"
        )
    elif cur == ORIG_SEQ:
        data[FILE_OFF_START:end] = PATCH_SEQ
        print(
            f"[PASS] Patched {dst_path.name} C2SoftAvcDec output.delay at "
            f"0x{FILE_OFF_START + 2:x} (str.w r9,[r4,#8] -> str.w r0,[r4,#8], delay 8 -> 16)"
        )
    else:
        raise SystemExit(
            f"[ERROR] Unexpected bytes at 0x{FILE_OFF_START:x} in {src_path}: "
            f"got {cur.hex()}, expected {ORIG_SEQ.hex()}"
        )

    dst_path.parent.mkdir(parents=True, exist_ok=True)
    dst_path.write_bytes(data)


def main() -> int:
    if len(sys.argv) not in (2, 3):
        print(
            f"Usage: {sys.argv[0]} <src_libcodec2_soft_avcdec.so> [dst_libcodec2_soft_avcdec.so]",
            file=sys.stderr,
        )
        return 2
    src = pathlib.Path(sys.argv[1])
    dst = pathlib.Path(sys.argv[2]) if len(sys.argv) == 3 else src
    patch_libcodec2_soft_avcdec(src, dst)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
