#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Installed binaries must not embed the source or build directory.

An absolute path compiled into a binary makes two builds of the same commit
in different directories differ (different installed tree hash, hence a
different ciayn-install version id) and leaks the builder's local paths.
Checked as UTF-8 and as UTF-16LE (QStringLiteral).

Usage: no_build_paths_test.py SOURCE_DIR BINARY_DIR BINARY...
"""
import os
import sys


def main(argv):
    if len(argv) < 4:
        print(__doc__)
        return 2
    paths = {os.path.realpath(argv[1]), os.path.abspath(argv[1]), os.path.realpath(argv[2]), os.path.abspath(argv[2])}
    needles = []
    for p in sorted(paths):
        needles.append((p, p.encode()))
        needles.append((p + " (UTF-16)", p.encode("utf-16-le")))
    failures = 0
    for binary in argv[3:]:
        with open(binary, "rb") as f:
            data = f.read()
        found = [label for label, n in needles if n in data]
        ok = not found
        failures += not ok
        print(f"[{'PASS' if ok else 'FAIL'}] {os.path.basename(binary)}: "
              + ("no source/build directory embedded" if ok else "embeds " + ", ".join(found)))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
