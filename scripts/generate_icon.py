#!/usr/bin/env python3
"""Create the checked-in build artifact used by the native resource script.

The project intentionally avoids an image dependency.  This small renderer
produces a transparent, multi-resolution ICO containing a white Z on a blue
rounded square.  It uses only Python's standard library so both the WDK build
wrapper and the Linux/MinGW build can reproduce the icon from a clean tree.
"""

from __future__ import print_function

import os
import struct
import zlib


SIZES = (16, 24, 32, 48, 64, 128, 256)


def chunk(kind, data):
    return (struct.pack(">I", len(data)) + kind + data +
            struct.pack(">I", zlib.crc32(kind + data) & 0xffffffff))


def png(width, height):
    pixels = bytearray()
    center = (width - 1) / 2.0
    margin = max(1.0, width * 0.12)
    radius = max(1.0, width * 0.16)
    bar = max(1.0, width * 0.16)
    left = margin
    right = width - 1 - margin
    top = margin
    bottom = height - 1 - margin

    def rounded_square(x, y):
        if left + radius <= x <= right - radius:
            return top <= y <= bottom
        if top + radius <= y <= bottom - radius:
            return left <= x <= right
        corner_x = left + radius if x < left + radius else right - radius
        corner_y = top + radius if y < top + radius else bottom - radius
        dx = x - corner_x
        dy = y - corner_y
        return dx * dx + dy * dy <= radius * radius

    def polygon(x, y, points):
        inside = False
        previous = points[-1]
        for current in points:
            if ((current[1] > y) != (previous[1] > y) and
                    x < ((previous[0] - current[0]) *
                         (y - current[1]) / (previous[1] - current[1]) +
                         current[0])):
                inside = not inside
            previous = current
        return inside

    diagonal = [
        (right - bar, top), (right, top),
        (left + bar, bottom), (left, bottom),
    ]
    for y in range(height):
        pixels.append(0)  # PNG filter: none
        for x in range(width):
            xf = x + 0.5
            yf = y + 0.5
            alpha = 255 if rounded_square(xf, yf) else 0
            if alpha:
                # Deep blue background with a subtle lighter center.
                distance = abs(xf - center) / max(1.0, width)
                blue = int(190 + 35 * (1.0 - distance))
                red = 20
                green = int(95 + 20 * (1.0 - distance))
                if (top <= yf <= top + bar or
                        bottom - bar <= yf <= bottom or
                        polygon(xf, yf, diagonal)):
                    red, green, blue = 245, 250, 255
                pixels.extend((red, green, blue, alpha))
            else:
                pixels.extend((0, 0, 0, 0))

    header = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    return (b"\x89PNG\r\n\x1a\n" +
            chunk(b"IHDR", header) +
            chunk(b"IDAT", zlib.compress(bytes(pixels), 9)) +
            chunk(b"IEND", b""))


def make_ico():
    images = [png(size, size) for size in SIZES]
    header = struct.pack("<HHH", 0, 1, len(images))
    offset = 6 + 16 * len(images)
    entries = bytearray()
    for size, image in zip(SIZES, images):
        encoded_size = 0 if size == 256 else size
        entries.extend(struct.pack(
            "<BBBBHHII", encoded_size, encoded_size, 0, 0, 1, 32,
            len(image), offset))
        offset += len(image)
    return header + bytes(entries) + b"".join(images)


def main():
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    target = os.path.join(root, "zhapp.ico")
    image = make_ico()
    try:
        with open(target, "rb") as stream:
            unchanged = stream.read() == image
    except IOError:
        unchanged = False
    if not unchanged:
        with open(target, "wb") as stream:
            stream.write(image)
        # The WDK dependency scanner follows the .rc source. Make a changed
        # generated icon visible to an incremental resource build as well.
        os.utime(os.path.join(root, "zhapp.rc"), None)
        print("generated %s" % target)
    else:
        print("icon is current: %s" % target)


if __name__ == "__main__":
    main()
