#!/usr/bin/env python3
"""Check that the fixture's adjacent color markers appear in an X11 XWD image."""

import argparse
import struct
import sys

COLORS = (0x17c58d, 0xed579c, 0x365de9)


def find_markers(data):
    if len(data) < 100:
        raise ValueError("truncated XWD header")
    h = struct.unpack_from(">25I", data)
    size, version, fmt, depth, width, height, xoffset, order = h[:8]
    bits, stride, visual, red, green, blue, _, _, colors = h[11:20]
    if (size < 100 or version != 7 or fmt != 2 or depth != 24 or xoffset or
            order not in (0, 1) or bits not in (24, 32) or visual not in (4, 5) or
            (red, green, blue) != (0xff0000, 0xff00, 0xff)):
        raise ValueError("expected 24-bit RGB ZPixmap XWD")
    offset = size + colors * 12
    if (not width or not height or stride < width * (bits // 8) or
            offset + stride * height != len(data)):
        raise ValueError("invalid XWD pixel dimensions")
    step = bits // 8
    byteorder = "little" if order == 0 else "big"
    marker = COLORS[0].to_bytes(3, byteorder)
    shift = int(step == 4 and order == 1)
    previous = {}
    for y in range(height):
        row = offset + y * stride
        end = row + width * step
        current = {}
        pos = row
        while (pos := data.find(marker, pos, end)) != -1:
            start = pos - shift
            pos += 1
            if start < row or (start - row) % step:
                continue
            cursor = start
            lengths = []
            for color in COLORS:
                count = 0
                while cursor + step <= end:
                    pixel = int.from_bytes(data[cursor:cursor + step], byteorder) & 0xffffff
                    if pixel != color or count > 64:
                        break
                    count += 1
                    cursor += step
                lengths.append(count)
            if min(lengths) < 8 or max(lengths) > 64 or len(set(lengths)) != 1:
                continue
            key = ((start - row) // step, lengths[0])
            current[key] = previous.get(key, 0) + 1
            if current[key] >= 8:
                return key[0], y - current[key] + 1
            pos = cursor
        previous = current
    return None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("capture", type=argparse.FileType("rb"))
    args = parser.parse_args()
    try:
        marker = find_markers(args.capture.read())
    except ValueError as error:
        print(error, file=sys.stderr)
        return 2
    if marker is None:
        print("Chrome page markers absent from X11 screen capture", file=sys.stderr)
        return 1
    print(f"Chrome page markers visible at {marker[0]},{marker[1]}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
