"""Turn a --dump-y / --psnr luma file (qr/bench/qr_ycmp.h) into a greyscale PNG, optionally a crop
and its difference from another: python -I qr/tools/ydump_png.py IN.y OUT.png [--diff REF.y]
[--crop X,Y,W,H]. With --diff the PNG is |IN - REF| x 4, so damage shows white on black."""
import argparse
import struct
import zlib


def read(path):
    data = open(path, "rb").read()
    if data[:4] != b"QRY1":
        raise SystemExit(f"{path}: not a luma dump")
    w, h = struct.unpack_from("<II", data, 4)
    return w, h, data[16:16 + w * h]


def png(path, w, h, rows):
    raw = b"".join(b"\x00" + r for r in rows)

    def chunk(kind, body):
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body) & 0xFFFFFFFF)

    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n")
        f.write(chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 0, 0, 0, 0)))
        f.write(chunk(b"IDAT", zlib.compress(raw, 6)))
        f.write(chunk(b"IEND", b""))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("src")
    ap.add_argument("out")
    ap.add_argument("--diff")
    ap.add_argument("--crop")
    a = ap.parse_args()
    w, h, y = read(a.src)
    ref = None
    if a.diff:
        rw, rh, ref = read(a.diff)
        if (rw, rh) != (w, h):
            raise SystemExit("sizes differ")
    x0, y0, cw, ch = (0, 0, w, h)
    if a.crop:
        x0, y0, cw, ch = (int(v) for v in a.crop.split(","))
        cw, ch = min(cw, w - x0), min(ch, h - y0)
    rows = []
    for r in range(y0, y0 + ch):
        line = y[r * w + x0:r * w + x0 + cw]
        if ref is not None:
            base = ref[r * w + x0:r * w + x0 + cw]
            line = bytes(min(255, abs(a_ - b_) * 4) for a_, b_ in zip(line, base))
        rows.append(line)
    png(a.out, cw, ch, rows)


if __name__ == "__main__":
    main()
