#!/usr/bin/env python3
"""Rewrite PNG documentation captures with the smallest lossless deflate pass.

The simulator writes the panel framebuffer as stored-deflate RGB PNGs, so a
135x240 screenshot is about 97 KB although it holds a flat UI palette of a few
dozen colours. A zlib level 9 recompression of the same filtered scanlines is
roughly 4 KB and decodes to identical pixels. The rewrite is deterministic: the
same input bytes always produce the same output bytes.

Only 8-bit non-interlaced PNGs are rewritten; any other bit depth, colour type
or interlacing is reported and left untouched. The script does not need PIL or
any external tool, and verifies the decoded scanline bytes before replacing a
file.

Usage:
  python3 tools/optimize_png.py docs/img [more directories or files]
"""

from __future__ import annotations

import argparse
from pathlib import Path
import struct
import sys
import zlib

PNG_SIGNATURE = b"\x89PNG\r\n\x1a\n"
CHANNELS = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}


class PngError(ValueError):
  pass


def _paeth(a: int, b: int, c: int) -> int:
  pa = abs(b - c)
  pb = abs(a - c)
  pc = abs(a + b - 2 * c)
  if pa <= pb and pa <= pc:
    return a
  if pb <= pc:
    return b
  return c


def _decode_scanlines(data: bytes, width: int, height: int, channels: int) -> list[bytes]:
  stride = width * channels
  expected = height * (stride + 1)
  if len(data) != expected:
    raise PngError(f"decompressed size {len(data)} != expected {expected}")
  rows: list[bytes] = []
  previous = bytearray(stride)
  offset = 0
  for _ in range(height):
    filter_type = data[offset]
    offset += 1
    row = bytearray(data[offset:offset + stride])
    offset += stride
    if filter_type == 1:
      for x in range(channels, stride):
        row[x] = (row[x] + row[x - channels]) & 0xFF
    elif filter_type == 2:
      for x in range(stride):
        row[x] = (row[x] + previous[x]) & 0xFF
    elif filter_type == 3:
      for x in range(stride):
        left = row[x - channels] if x >= channels else 0
        row[x] = (row[x] + ((left + previous[x]) >> 1)) & 0xFF
    elif filter_type == 4:
      for x in range(stride):
        left = row[x - channels] if x >= channels else 0
        up = previous[x]
        upper_left = previous[x - channels] if x >= channels else 0
        row[x] = (row[x] + _paeth(left, up, upper_left)) & 0xFF
    elif filter_type != 0:
      raise PngError(f"unsupported PNG filter {filter_type}")
    rows.append(bytes(row))
    previous = row
  return rows


def _chunk(kind: bytes, payload: bytes) -> bytes:
  return (struct.pack(">I", len(payload)) + kind + payload
          + struct.pack(">I", zlib.crc32(kind + payload) & 0xFFFFFFFF))


def optimize_png(path: Path) -> tuple[bool, int, int]:
  """Return (changed, before_bytes, after_bytes) for one PNG file."""
  original = path.read_bytes()
  if not original.startswith(PNG_SIGNATURE):
    raise PngError("missing PNG signature")
  chunks: list[tuple[bytes, bytes]] = []
  offset = len(PNG_SIGNATURE)
  while offset + 8 <= len(original):
    length = struct.unpack(">I", original[offset:offset + 4])[0]
    kind = original[offset + 4:offset + 8]
    payload = original[offset + 8:offset + 8 + length]
    if offset + 12 + length > len(original):
      raise PngError(f"truncated {kind!r} chunk")
    chunks.append((kind, payload))
    offset += 12 + length
  if offset != len(original):
    raise PngError("trailing bytes after IEND")
  ihdr = [payload for kind, payload in chunks if kind == b"IHDR"]
  if len(ihdr) != 1 or len(ihdr[0]) != 13:
    raise PngError("missing or invalid IHDR")
  width, height, depth, color_type, compression, filter_method, interlace = struct.unpack(
      ">IIBBBBB", ihdr[0])
  if (depth != 8 or color_type not in CHANNELS or compression != 0 or filter_method != 0
      or interlace != 0):
    return (False, len(original), len(original))
  idat = b"".join(payload for kind, payload in chunks if kind == b"IDAT")
  if not idat:
    raise PngError("missing IDAT")
  rows = _decode_scanlines(zlib.decompress(idat), width, height, CHANNELS[color_type])
  raw = b"".join(b"\x00" + row for row in rows)
  compressed = zlib.compress(raw, 9)
  if zlib.decompress(compressed) != raw:
    raise PngError("round-trip verification failed")
  rebuilt = bytearray(PNG_SIGNATURE)
  wrote_idat = False
  for kind, payload in chunks:
    if kind == b"IDAT":
      if not wrote_idat:
        rebuilt += _chunk(b"IDAT", compressed)
        wrote_idat = True
      continue
    rebuilt += _chunk(kind, payload)
  if len(rebuilt) >= len(original):
    return (False, len(original), len(original))
  path.write_bytes(bytes(rebuilt))
  return (True, len(original), len(rebuilt))


def iter_pngs(paths: list[Path]) -> list[Path]:
  result: list[Path] = []
  for path in paths:
    if path.is_dir():
      result.extend(sorted(p for p in path.rglob("*.png") if p.is_file()))
    elif path.is_file():
      result.append(path)
    else:
      raise FileNotFoundError(path)
  return result


def main(argv: list[str] | None = None) -> int:
  parser = argparse.ArgumentParser(description=__doc__)
  parser.add_argument("paths", nargs="+", type=Path, metavar="PATH")
  parser.add_argument("--quiet", action="store_true")
  args = parser.parse_args(argv)
  totals = [0, 0]
  changed = 0
  skipped = 0
  for png in iter_pngs(args.paths):
    try:
      did_change, before, after = optimize_png(png)
    except (OSError, PngError, zlib.error) as error:
      print(f"optimize_png: skip {png}: {error}", file=sys.stderr)
      skipped += 1
      continue
    if did_change:
      changed += 1
      totals[0] += before
      totals[1] += after
      if not args.quiet:
        print(f"optimize_png: {png}: {before} -> {after} bytes")
  if not args.quiet:
    print(f"optimize_png: {changed} rewritten, {skipped} skipped, "
          f"{totals[0]} -> {totals[1]} bytes")
  return 1 if skipped else 0


if __name__ == "__main__":
  raise SystemExit(main())
