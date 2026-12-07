#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Bit-exact comparison of this version's effect chain with CiAYN 1.0.0.

Reference signals (sines, a log sweep, pink noise, impulses, L != R
material, near-full-scale peaks) are rendered with ciayn_render through
the neutral and demo presets and v1.0 custom configurations (the real
1.0.0 preset fixture among them), at 44.1 and 48 kHz and several block
sizes.

Always checked with this version's ciayn_render:
  * every v1.1 parameter given explicitly at its default renders the same
    bytes as leaving it out (the defaults are the v1.0 sound).
With a second argument (ciayn_render built from the v1.0.0 tree):
  * every output is byte-identical to CiAYN 1.0.0.

Usage: v10_render_compare.py CIAYN_RENDER [CIAYN_RENDER_1_0_0]
"""

import array
import hashlib
import json
import math
import os
import random
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
FIXTURE = os.path.join(HERE, "..", "fixtures", "v1.0", "library", "8cf7c9541f5185898a48c2aecb61ab17.json")
FAILURES = []

V11_DEFAULTS = {
    "equalizer.enabled": True, "clarity.enabled": True, "surround.enabled": True,
    "reverb.enabled": True, "limiter.enabled": True,
    "limiter.output_gain_db": 0, "limiter.output_pan": 0,
    "surround.delay_ms": 0, "surround.reverse": False, "surround.mix": 1, "surround.lp_cutoff_hz": 0,
}


def check(ok, name):
    print(("[PASS] " if ok else "[FAIL] ") + name)
    if not ok:
        FAILURES.append(name)


def signals(fs):
    n = fs * 2
    rng = random.Random(1234)
    out = {}

    def stereo(fl, fr):
        a = array.array("f")
        for i in range(n):
            a.append(fl(i))
            a.append(fr(i))
        return a

    out["sines"] = stereo(lambda i: 0.5 * math.sin(2 * math.pi * 1000 * i / fs),
                          lambda i: 0.4 * math.sin(2 * math.pi * 440 * i / fs + 0.3))
    k = math.log(20000 / 20)
    out["sweep"] = stereo(lambda i: 0.7 * math.sin(2 * math.pi * 20 * n / fs / k * (math.exp(k * i / n) - 1)),
                          lambda i: 0.7 * math.cos(2 * math.pi * 20 * n / fs / k * (math.exp(k * i / n) - 1)))
    # Pink-ish noise (Voss-McCartney, 8 rows), independent channels.
    def pink():
        rows = [rng.uniform(-1, 1) for _ in range(8)]
        vals = []
        for i in range(n):
            j = (i & -i).bit_length() - 1 if i else 0
            rows[min(j, 7)] = rng.uniform(-1, 1)
            vals.append(0.12 * sum(rows))
        return vals
    pl, pr = pink(), pink()
    out["pink"] = stereo(lambda i: pl[i], lambda i: pr[i])
    out["impulses"] = stereo(lambda i: 1.0 if i % (fs // 4) == 100 else 0.0,
                             lambda i: -0.8 if i % (fs // 3) == 333 else 0.0)
    out["hot"] = stereo(lambda i: max(-1.0, min(1.0, 1.4 * math.sin(2 * math.pi * 97 * i / fs))),
                        lambda i: 0.99 * math.sin(2 * math.pi * 5003 * i / fs))
    return out


def render(tool, preset, values, fs, block, src, dst):
    cmd = [tool, "--preset", preset, "--rate", str(fs), "--block", str(block)]
    if values:
        cmd += ["--values", json.dumps(values)]
    p = subprocess.run(cmd + [src, dst], capture_output=True, text=True, timeout=120)
    if p.returncode != 0:
        return None, p.stderr.strip()
    with open(dst, "rb") as f:
        return f.read(), p.stdout.strip()


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    new = sys.argv[1]
    old = sys.argv[2] if len(sys.argv) > 2 and sys.argv[2] else None
    fixture = json.load(open(FIXTURE))["parameters"]
    custom2 = dict(fixture)
    custom2.update({"surround.width": 0.4, "surround.depth": 1.0, "limiter.ceiling_db": -6,
                    "limiter.lookahead_ms": 0, "clarity.intensity": 1.0, "reverb.wet": 0.5})
    configs = [("neutral", None), ("demo", None), ("neutral", fixture), ("demo", custom2)]
    compared = identical = 0
    with tempfile.TemporaryDirectory() as tmp:
        for fs in (44100, 48000):
            for sig_name, data in signals(fs).items():
                src = os.path.join(tmp, f"{sig_name}-{fs}.f32")
                with open(src, "wb") as f:
                    data.tofile(f)
                for ci, (preset, values) in enumerate(configs):
                    for block in ((256, 1024, 37) if sig_name in ("pink", "sweep") else (256,)):
                        tag = f"{preset}{'+custom' + str(ci) if values else ''} {sig_name} {fs} Hz block {block}"
                        a, info = render(new, preset, values, fs, block, src, os.path.join(tmp, "a.f32"))
                        if a is None:
                            check(False, f"{tag}: render failed ({info})")
                            continue
                        # v1.1 parameters spelled out at their defaults: same bytes.
                        explicit = dict(values or {})
                        explicit.update(V11_DEFAULTS)
                        b, _ = render(new, preset, explicit, fs, block, src, os.path.join(tmp, "b.f32"))
                        if b != a:
                            check(False, f"{tag}: explicit v1.1 defaults change the output")
                        if old:
                            c, oinfo = render(old, preset, values, fs, block, src, os.path.join(tmp, "c.f32"))
                            compared += 1
                            if c == a:
                                identical += 1
                            else:
                                diff = max(abs(x - y) for x, y in zip(array.array("f", a), array.array("f", c))) \
                                    if c is not None and len(c) == len(a) else float("nan")
                                check(False, f"{tag}: differs from CiAYN 1.0.0 (max |diff| {diff}; {oinfo})")
    check(not FAILURES or all("explicit" not in f for f in FAILURES),
          "v1.1 parameters at their defaults render exactly as when omitted (every case)")
    if old:
        print(f"    {identical} of {compared} renders byte-identical to CiAYN 1.0.0")
        check(compared > 0 and identical == compared,
              f"bit-exact with CiAYN 1.0.0: {identical}/{compared} (neutral, demo, v1.0 custom; 44.1/48 kHz; "
              "blocks 256/1024/37)")
    else:
        print("(no CiAYN 1.0.0 renderer given: the bit-exact comparison is skipped)")
    if FAILURES:
        print(f"\n{len(FAILURES)} check(s) failed.")
        return 1
    print("\nAll v1.0 render comparisons passed.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
