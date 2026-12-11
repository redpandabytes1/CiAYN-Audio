#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Bit-exact comparison of this version's effect chain with CiAYN 1.1.0.

CiAYN 1.2 only widens two ranges (reverb.dry up to 2.0, surround.width up
to 5.0). Every configuration that 1.1 accepts must therefore sound exactly
as in 1.1. The reference signals of v10_render_compare.py (sines, a log
sweep, pink noise, impulses, a hot signal; 44.1 and 48 kHz; blocks 256,
1024 and 37) are rendered with: neutral, demo, the two presets written by
ciayn-presets 1.1.0 (tests/fixtures/v1.1: "V11 Custom" and "V11 Max", the
1.1 maxima dry 1.0 / width 2.0).

Always checked with this version's ciayn_render:
  * the new maxima (dry 2.0, width 5.0 on demo, limiter on) render finite
    output within the limiter ceiling for every signal.
With a second argument (ciayn_render built from the v1.1.0 tree):
  * every v1.1 configuration renders byte-identically to CiAYN 1.1.0;
  * the 1.1.0 renderer refuses the new maxima (they are 1.2-only values).

Usage: v11_render_compare.py CIAYN_RENDER [CIAYN_RENDER_1_1_0]
"""

import array
import json
import math
import os
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from v10_render_compare import render, signals  # noqa: E402  (same directory, same reference signals)

FIX = os.path.join(HERE, "..", "fixtures", "v1.1", "library")
FAILURES = []


def check(ok, name):
    print(("[PASS] " if ok else "[FAIL] ") + name)
    if not ok:
        FAILURES.append(name)


def fixture(pid):
    with open(os.path.join(FIX, pid + ".json")) as f:
        return json.load(f)["parameters"]


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    new = sys.argv[1]
    old = sys.argv[2] if len(sys.argv) > 2 and sys.argv[2] else None
    custom = fixture("4ef8bc05a528af073d5cfbbea555f7a2")
    maxima = fixture("f8a13ce31d5d479948b11a63055cafb4")
    configs = [("neutral", None, "neutral"), ("demo", None, "demo"),
               ("neutral", custom, "V11 Custom"), ("neutral", maxima, "V11 Max")]
    v12 = {"reverb.dry": 2.0, "surround.width": 5.0, "limiter.ceiling_db": -1.0}
    ceiling = 10 ** (-1.0 / 20)
    compared = identical = 0
    hot_ok = True
    refused = True
    with tempfile.TemporaryDirectory() as tmp:
        for fs in (44100, 48000):
            for sig_name, data in signals(fs).items():
                src = os.path.join(tmp, f"{sig_name}-{fs}.f32")
                with open(src, "wb") as f:
                    data.tofile(f)
                for preset, values, label in configs:
                    for block in ((256, 1024, 37) if sig_name in ("pink", "sweep") else (256,)):
                        tag = f"{label} {sig_name} {fs} Hz block {block}"
                        a, info = render(new, preset, values, fs, block, src, os.path.join(tmp, "a.f32"))
                        if a is None:
                            check(False, f"{tag}: render failed ({info})")
                            continue
                        if old:
                            c, oinfo = render(old, preset, values, fs, block, src, os.path.join(tmp, "c.f32"))
                            compared += 1
                            if c == a:
                                identical += 1
                            else:
                                diff = max(abs(x - y) for x, y in zip(array.array("f", a), array.array("f", c))) \
                                    if c is not None and len(c) == len(a) else float("nan")
                                check(False, f"{tag}: differs from CiAYN 1.1.0 (max |diff| {diff}; {oinfo})")
                # The new maxima: finite, within the ceiling.
                h, info = render(new, "demo", v12, fs, 256, src, os.path.join(tmp, "h.f32"))
                samples = array.array("f", h) if h is not None else array.array("f")
                ok = h is not None and len(samples) == len(data) \
                    and all(math.isfinite(x) and abs(x) <= ceiling * (1 + 1e-6) for x in samples)
                if not ok:
                    hot_ok = False
                    print(f"    dry 2.0 / width 5.0 {sig_name} {fs} Hz: render {info}")
                if old:
                    r, _ = render(old, "demo", v12, fs, 256, src, os.path.join(tmp, "r.f32"))
                    refused = refused and r is None
    check(hot_ok, "dry 2.0 and width 5.0 (demo, limiter on, ceiling -1 dB): every render finite and within the ceiling")
    if old:
        print(f"    {identical} of {compared} renders byte-identical to CiAYN 1.1.0")
        check(compared > 0 and identical == compared,
              f"bit-exact with CiAYN 1.1.0: {identical}/{compared} (neutral, demo, V11 Custom, V11 Max; 44.1/48 kHz; "
              "blocks 256/1024/37)")
        check(refused, "the 1.1.0 renderer refuses dry 2.0 / width 5.0 (1.2-only values)")
    else:
        print("(no CiAYN 1.1.0 renderer given: the bit-exact comparison is skipped)")
    if FAILURES:
        print(f"\n{len(FAILURES)} check(s) failed.")
        return 1
    print("\nAll v1.1 render comparisons passed.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
