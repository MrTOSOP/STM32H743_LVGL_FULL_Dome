#!/usr/bin/env python3
"""Generate AFN1 LVGL hot-cache font assets from a host font file.

The source font file is not copied into the project. Output is a C include with
portable little-endian glyph records + A8 bitmaps suitable for W25Q64/HAS2.
"""
from __future__ import annotations
import argparse
import struct
from pathlib import Path
from PIL import Image, ImageFont

MAGIC = 0x314E4641  # little-endian bytes: AFN1
VERSION = 1
HEADER_BYTES = 32
RECORD_BYTES = 20
BPP = 8
CODEPOINTS = list(range(0x20, 0x7F)) + [0x00B0, 0x2022]


def align4(v: int) -> int:
    return (v + 3) & ~3


def build_asset(font_path: Path, px: int) -> bytes:
    font = ImageFont.truetype(str(font_path), px)
    ascent, descent = font.getmetrics()
    line_height = int(ascent + descent)
    base_line = int(descent)
    records = []
    bitmap = bytearray()

    for cp in CODEPOINTS:
        ch = chr(cp)
        adv = max(1, int(round(font.getlength(ch))))
        # `getmask2(..., anchor="ls")` gives a bitmap rectangle relative to the
        # baseline anchor, but that rectangle may itself contain fully transparent
        # margins (quotes/degree are common examples). Crop to the actual ink so
        # AFN1 stores LVGL-style box metrics instead of wasting W25Q64/SDRAM rows.
        mask, (mask_x, mask_y) = font.getmask2(ch, mode="L", anchor="ls")
        mask_img = Image.frombytes("L", mask.size, bytes(mask))
        ink = mask_img.getbbox()
        bitmap_off = len(bitmap)
        if ink is None:
            box_w = 0
            box_h = 0
            ofs_x = 0
            ofs_y = 0
            stride = 0
        else:
            x0, y0, x1, y1 = ink
            box_w = int(x1 - x0)
            box_h = int(y1 - y0)
            ofs_x = int(mask_x + x0)
            # LVGL ofs_y is the cropped box bottom measured upward from the baseline.
            # A descender therefore naturally becomes negative.
            ofs_y = int(-(mask_y + y1))
            stride = box_w
            raw = mask_img.crop(ink).tobytes()
            if len(raw) != stride * box_h:
                raise RuntimeError("unexpected cropped A8 raster size")
            bitmap += raw

        for n, lo, hi in (
            ("adv", adv, 0xFFFF), ("box_w", box_w, 0xFFFF),
            ("box_h", box_h, 0xFFFF), ("stride", stride, 0xFFFF),
        ):
            if not (0 <= lo <= hi):
                raise RuntimeError(f"{n} out of range")
        for n, value in (("ofs_x", ofs_x), ("ofs_y", ofs_y)):
            if not (-32768 <= value <= 32767):
                raise RuntimeError(f"{n} out of range")
        records.append((cp, bitmap_off, adv, box_w, box_h, ofs_x, ofs_y, stride))

    records_offset = HEADER_BYTES
    bitmap_offset = align4(records_offset + len(records) * RECORD_BYTES)
    total_bytes = bitmap_offset + len(bitmap)
    if total_bytes > 0xFFFFFFFF:
        raise RuntimeError("asset too large")

    out = bytearray(total_bytes)
    struct.pack_into(
        "<IHHHHHHhBBIII",
        out, 0,
        MAGIC, VERSION, HEADER_BYTES, RECORD_BYTES, len(records),
        px, line_height, base_line, BPP, 0,
        records_offset, bitmap_offset, total_bytes,
    )
    off = records_offset
    for r in records:
        struct.pack_into("<IIHHHhhH", out, off, *r)
        off += RECORD_BYTES
    out[bitmap_offset:] = bitmap
    return bytes(out)


def emit_array(name: str, data: bytes) -> str:
    lines = [f"static const uint8_t {name}[{len(data)}] = {{"]
    for i in range(0, len(data), 16):
        chunk = data[i:i+16]
        lines.append("    " + ", ".join(f"0x{b:02X}U" for b in chunk) + ",")
    lines.append("};")
    return "\n".join(lines)


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--font", required=True, type=Path)
    ap.add_argument("--output", required=True, type=Path)
    ap.add_argument("--sizes", default="14,18,24")
    args = ap.parse_args()
    sizes = [int(x) for x in args.sizes.split(",") if x.strip()]
    assets = {px: build_asset(args.font, px) for px in sizes}

    parts = [
        "/* Auto-generated AFN1 factory payloads. Do not edit by hand.",
        " * Source font bytes are intentionally not included in this project.",
        " * Regenerate with Tools/generate_app_fonts.py and an explicitly supplied font path.",
        " */",
    ]
    for px, data in assets.items():
        parts.append(f"#define APP_FONT_UI_{px}_FACTORY_BYTES {len(data)}UL")
    parts.append("")
    for px, data in assets.items():
        parts.append(emit_array(f"s_app_font_ui_{px}_factory", data))
        parts.append("")
    args.output.write_text("\n".join(parts), encoding="utf-8")
    for px, data in assets.items():
        print(f"UI{px}: {len(data)} bytes")

if __name__ == "__main__":
    main()
