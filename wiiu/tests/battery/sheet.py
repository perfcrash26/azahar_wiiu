#!/usr/bin/env python3
"""Contact sheets and difference images from battery frame dumps (dump=1), python 3 stdlib only.

usage: sheet.py <out.png> <columns> <item>...
  item  RUNDIR@FRAME          top screen of that frame (RUNDIR holds frame-<frame>-<screen>-<w>x<h>.rgba files:
                              a console run folder, or a cemu.sh result's NN-<run>/dump with DUMPS=1)
        RUNDIR@FRAME@b        bottom screen
        RUNA~RUNB@FRAME[@b]   difference: white = pixel differs, else A darkened; prints the count and bounding box
Cells are 400x240 (the bottom screen's 320 columns are padded). Run it in Docker on hosts without python, e.g.
  docker run --rm -v "$PWD":/w -w /w python:3.12-alpine python wiiu/tests/battery/sheet.py out.png 4 ...
"""
import glob
import os
import struct
import sys
import zlib

W, H = 400, 240
BLANK = [bytes(W * 3)] * H


def load(rundir, frame, screen):
    paths = glob.glob(os.path.join(rundir, f"frame-{frame}-{screen}-*.rgba"))
    if not paths:
        print(f"{rundir}@{frame} ({screen}): no dump", file=sys.stderr)
        return None
    w, h = map(int, os.path.basename(paths[0])[:-5].split("-")[-1].split("x"))
    data = open(paths[0], "rb").read()
    v = min(w, W)
    rows = []
    for y in range(min(h, H)):
        row = bytearray()
        for x in range(v):
            p = (y * w + x) * 4
            row += data[p:p + 3]
        rows.append(bytes(row) + bytes((W - v) * 3))
    return rows + [bytes(W * 3)] * (H - len(rows))


def diff(a, b, label):
    out, n, xs, ys = [], 0, [], []
    for y in range(H):
        row = bytearray()
        for x in range(W):
            pa, pb = a[y][x * 3:x * 3 + 3], b[y][x * 3:x * 3 + 3]
            if pa != pb:
                n += 1
                xs.append(x)
                ys.append(y)
                row += b"\xff\xff\xff"
            else:
                row += bytes(c // 4 for c in pa)
        out.append(bytes(row))
    box = (min(xs), min(ys), max(xs), max(ys)) if n else ""
    print(label, n, "px differ", box)
    return out


def cell(item):
    parts = item.split("@")
    if len(parts) < 2:
        sys.exit(f"bad item {item}: RUNDIR@FRAME[@b]")
    run, frame = parts[0], parts[1]
    screen = "bottom" if len(parts) > 2 and parts[2] == "b" else "top"
    if "~" not in run:
        return load(run, frame, screen) or BLANK
    ra, rb = run.split("~", 1)
    a, b = load(ra, frame, screen), load(rb, frame, screen)
    return diff(a, b, item) if a and b else BLANK


def png(path, width, height, raw):
    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data))
    head = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", head) + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b""))


def main():
    if len(sys.argv) < 4:
        sys.exit(__doc__)
    out, cols, items = sys.argv[1], int(sys.argv[2]), sys.argv[3:]
    cells = [cell(i) for i in items]
    while len(cells) % cols:
        cells.append(BLANK)
    sep = b"\xff\x00\xff" * 4   # magenta 4-pixel gap between columns
    raw = b"".join(b"\0" + b"".join(cells[r + c][y] + sep for c in range(cols))
                   for r in range(0, len(cells), cols) for y in range(H))
    png(out, cols * (W + 4), len(cells) // cols * H, raw)
    print("wrote", out)


if __name__ == "__main__":
    main()
