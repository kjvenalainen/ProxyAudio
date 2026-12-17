#!/usr/bin/env python3
"""Package a macOS iconset's PNG renditions into an ICNS file."""

import struct
import sys
from pathlib import Path


def main() -> None:
    if len(sys.argv) != 3:
        raise SystemExit("Usage: create_icns.py source.iconset output.icns")

    iconset = Path(sys.argv[1])
    output = Path(sys.argv[2])
    renditions = [
        ("icp4", "icon_16x16.png"),
        ("icp5", "icon_32x32.png"),
        ("ic07", "icon_128x128.png"),
        ("ic08", "icon_256x256.png"),
        ("ic09", "icon_512x512.png"),
        ("ic10", "icon_512x512@2x.png"),
        ("ic11", "icon_16x16@2x.png"),
        ("ic12", "icon_32x32@2x.png"),
        ("ic13", "icon_128x128@2x.png"),
        ("ic14", "icon_256x256@2x.png"),
    ]
    chunks = []
    for chunk_type, filename in renditions:
        png = (iconset / filename).read_bytes()
        chunks.append(chunk_type.encode("ascii") + struct.pack(">I", len(png) + 8) + png)

    contents = b"".join(chunks)
    output.write_bytes(b"icns" + struct.pack(">I", len(contents) + 8) + contents)


if __name__ == "__main__":
    main()
