#!/usr/bin/env python3
"""Increment the eternal build counter (build_count.h) before each build.

Runs from make.bat before the WDK harness. The counter is a plain integer
that only moves forward; zhapp.rc includes this header and exposes the
count as a VERSIONINFO string, so zhapp.exe self-reports release (hand-
maintained in zhapp.rc) and build (here) with no version literal in C++.
Failed builds still consume a number (gaps are fine, monotonic holds).

Always bumps; touching zhapp.rc forces the resource recompile, which is
the only compile the counter needs.
"""

from __future__ import print_function

import os
import re

BODY = ("// Build counter: incremented by scripts\\bump_build.py on every\n"
        "// make.bat run. Do not hand-edit; bump the build by building.\n"
        "#define ZHAPP_BUILD_COUNT %d\n"
        "#define ZHAPP_BUILD_COUNT_STR \"%d\"\n")


def main():
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    path = os.path.join(root, "build_count.h")
    try:
        with open(path, "r") as stream:
            text = stream.read()
    except IOError:
        text = ""
    match = re.search(r"#define\s+ZHAPP_BUILD_COUNT\s+(\d+)", text)
    count = int(match.group(1)) + 1 if match else 1
    with open(path, "w", newline="") as stream:
        stream.write(BODY % (count, count))
    os.utime(os.path.join(root, "zhapp.rc"), None)
    print("build count bumped: %d" % count)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
