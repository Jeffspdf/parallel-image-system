#!/usr/bin/env python3
"""Compare two 24-bit BI_RGB BMPs using a whole-image reference operation."""
import argparse
from pathlib import Path
import struct
import sys


def read_bmp(path):
    data = Path(path).read_bytes()
    if len(data) < 54 or data[:2] != b"BM":
        raise ValueError(f"{path}: invalid BMP header")
    offset, dib, width, height, planes, depth, compression = struct.unpack_from(
        "<IIiiHHI", data, 10
    )
    if (dib < 40 or offset < 14 + dib or width <= 0 or height == 0
            or (planes, depth, compression) != (1, 24, 0)):
        raise ValueError(f"{path}: expected a 24-bit uncompressed BMP")
    stride = (3 * width + 3) & ~3
    if offset + abs(height) * stride > len(data):
        raise ValueError(f"{path}: incomplete pixel data")
    rows = [data[start:start + 3 * width]
            for start in range(offset, offset + abs(height) * stride, stride)]
    if height > 0:
        rows.reverse()
    return width, rows


def reference(width, rows, op):
    height = len(rows)
    for y, row in enumerate(rows):
        result = bytearray(len(row))
        if op == "invert":
            yield bytes(255 - byte for byte in row)
            continue
        for x in range(width):
            pos = 3 * x
            if op == "grayscale":
                b, g, r = row[pos:pos + 3]
                gray = (299 * r + 587 * g + 114 * b) // 1000
                result[pos:pos + 3] = bytes([gray]) * 3
            else:
                neighbors = [
                    rows[j][3 * i:3 * i + 3]
                    for j in range(max(0, y - 1), min(height, y + 2))
                    for i in range(max(0, x - 1), min(width, x + 2))
                ]
                result[pos:pos + 3] = bytes(
                    sum(channel) // len(neighbors) for channel in zip(*neighbors)
                )
        yield result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input", help="original BMP")
    parser.add_argument("output", help="BMP exported by the server")
    parser.add_argument("--operation", required=True, choices=("grayscale", "invert", "blur"))
    args = parser.parse_args()
    try:
        width, source = read_bmp(args.input)
        got_width, actual = read_bmp(args.output)
    except (OSError, ValueError) as exc:
        print(exc, file=sys.stderr)
        return 2
    if (width, len(source)) != (got_width, len(actual)):
        print(f"MISMATCH: expected {width}x{len(source)}, got {got_width}x{len(actual)}")
        return 1
    for y, expected in enumerate(reference(width, source, args.operation)):
        if expected == actual[y]:
            continue
        x = next(i for i, (a, b) in enumerate(zip(expected, actual[y])) if a != b) // 3
        span = slice(3 * x, 3 * x + 3)
        print(f"MISMATCH at ({x}, {y}): expected RGB {tuple(expected[span][::-1])}, "
              f"got {tuple(actual[y][span][::-1])}")
        return 1
    print(f"MATCH: {width * len(source)} pixels ({width}x{len(source)}, {args.operation})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
