#!/usr/bin/env python3
"""Pixel diff for two P6 PPMs. Prints mismatch percentage; exit 0 if within
tolerance, 1 otherwise.

Usage:
    diff_ppm.py <golden.ppm> <actual.ppm> <tolerance_pct>

Tolerance is the maximum allowed share of pixels whose RGB channels differ
from the golden by more than EPSILON in any channel. Tiny per-channel
deltas (font AA jitter, framebuffer init artifacts) below EPSILON are
ignored even at tolerance 0.
"""
import sys

EPSILON = 4   # per-channel tolerance for sub-pixel jitter


def parse(path):
    with open(path, "rb") as f:
        data = f.read()
    # Header: "P6\n<w> <h>\n<max>\n" (whitespace can vary, but we write a
    # canonical form ourselves so this loose parse is fine).
    nl = data.index(b"\n")
    if data[:nl] != b"P6":
        raise SystemExit(f"{path}: not a P6 PPM")
    nl2 = data.index(b"\n", nl + 1)
    w_str, h_str = data[nl + 1 : nl2].split()
    nl3 = data.index(b"\n", nl2 + 1)
    # skip max-value line
    return int(w_str), int(h_str), data[nl3 + 1 :]


def main():
    if len(sys.argv) != 4:
        sys.exit("usage: diff_ppm.py <golden> <actual> <tolerance_pct>")
    gw, gh, gpx = parse(sys.argv[1])
    aw, ah, apx = parse(sys.argv[2])
    tol = float(sys.argv[3])
    if (gw, gh) != (aw, ah):
        print(f"FAIL size mismatch: golden={gw}x{gh} actual={aw}x{ah}")
        sys.exit(1)
    n = gw * gh
    mismatch = 0
    for i in range(n):
        gr, gg_, gb = gpx[i * 3], gpx[i * 3 + 1], gpx[i * 3 + 2]
        ar, ag, ab = apx[i * 3], apx[i * 3 + 1], apx[i * 3 + 2]
        if (abs(gr - ar) > EPSILON or abs(gg_ - ag) > EPSILON
                or abs(gb - ab) > EPSILON):
            mismatch += 1
    pct = (mismatch / n) * 100.0
    if pct <= tol:
        print(f"OK   {pct:.3f}% ({mismatch}/{n}) <= tol {tol}%")
        sys.exit(0)
    print(f"FAIL {pct:.3f}% ({mismatch}/{n}) >  tol {tol}%")
    sys.exit(1)


if __name__ == "__main__":
    main()
