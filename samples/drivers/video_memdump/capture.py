#!/usr/bin/env python3
# Copyright (C) Alif Semiconductor - All Rights Reserved.
# Use, distribution and modification of this code is permitted under the
# terms stated in the Alif Semiconductor Software License Agreement
#
# You should have received a copy of the Alif Semiconductor Software
# License Agreement with this file. If not, please write to:
# contact@alifsemi.com, or visit: https://alifsemi.com/license
#
# Copyright (C) 2026 Alif Semiconductor
# SPDX-License-Identifier: Apache-2.0

"""Reconstruct the first framed JPEG in a video_memdump UART log."""

import argparse
import re
from pathlib import Path


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path, help="UART log containing a framed hex dump")
    parser.add_argument("output", type=Path, help="destination JPEG file")
    args = parser.parse_args()

    try:
        text = args.log.read_text(encoding="utf-8", errors="replace")
    except OSError as exc:
        parser.exit(1, f"Cannot read UART log {args.log}: {exc}\n")

    match = re.search(
        r"==JPEG_BEGIN size=(\d+)==\s*(.*?)\s*==JPEG_END==", text, re.S
    )
    if not match:
        parser.exit(1, "No complete JPEG dump found; capture both BEGIN and END markers.\n")

    try:
        data = bytes.fromhex(re.sub(r"\s", "", match.group(2)))
    except ValueError:
        parser.exit(1, "Invalid hex payload; check the UART log for dropped messages.\n")

    expected_size = int(match.group(1))
    if len(data) != expected_size:
        parser.exit(
            1,
            f"Incomplete JPEG dump: expected {expected_size} bytes, got {len(data)}.\n",
        )
    if not data.startswith(b"\xff\xd8") or not data.endswith(b"\xff\xd9"):
        parser.exit(1, "Invalid JPEG: missing SOI or EOI marker.\n")

    try:
        args.output.write_bytes(data)
    except OSError as exc:
        parser.exit(1, f"Cannot write JPEG {args.output}: {exc}\n")
    print(f"Wrote {args.output} ({len(data)} bytes)")


if __name__ == "__main__":
    main()
