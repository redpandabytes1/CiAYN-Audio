#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Checks ciayn-preset-info JSON against the preset definitions (deterministic).

Usage: preset_info_test.py <ciayn-preset-info>
"""

import json
import subprocess
import sys

FAILURES = []


def check(ok, name):
    print(("[PASS] " if ok else "[FAIL] ") + name)
    if not ok:
        FAILURES.append(name)


def info(tool, *args):
    r = subprocess.run([tool, *args], capture_output=True, text=True, timeout=30)
    return r.returncode, (json.loads(r.stdout) if r.returncode == 0 else None), r.stderr


def main():
    tool = sys.argv[1]
    rc, n, _ = info(tool, "--preset", "neutral")
    e = n["effects"]
    check(rc == 0 and n["preset"] == "neutral" and n["sample_rate"] == 48000
          and n["latency_samples"] == 751,
          "neutral at 48 kHz: total latency 751 samples (511 FIR + 240 limiter)")
    check(e["equalizer"]["tap_count"] == 1023 and e["equalizer"]["latency_samples"] == 511
          and e["equalizer"]["bands"] == [] and not e["equalizer"]["active"],
          "neutral EQ: 1023 taps, no bands")
    resp = e["equalizer"]["response"]
    check(len(resp) == 160 and max(abs(db) for _, db in resp) < 0.01
          and abs(resp[0][0] - 20) < 1e-6,
          "neutral EQ response from real coefficients is flat (< 0.01 dB), 160 points from 20 Hz")
    check(not e["clarity"]["active"] and not e["surround"]["active"] and not e["reverb"]["active"]
          and e["reverb"]["wet"] == 0,
          "neutral: clarity, surround and reverb are bypassed")
    check(e["limiter"]["ceiling_db"] == -1 and e["limiter"]["latency_samples"] == 240
          and abs(e["limiter"]["ceiling_linear"] - 0.891251) < 1e-5,
          "neutral limiter: -1 dBFS ceiling, 5 ms lookahead = 240 samples")

    rc, d, _ = info(tool, "--preset", "demo", "--rate", "48000")
    e = d["effects"]
    check(rc == 0 and [b["frequency_hz"] for b in e["equalizer"]["bands"]] == [80, 3000, 10000]
          and [b["gain_db"] for b in e["equalizer"]["bands"]] == [3, -2, 2],
          "demo EQ bands 80 Hz +3, 3 kHz -2, 10 kHz +2 dB")
    resp = dict((round(f), db) for f, db in e["equalizer"]["response"])
    near = lambda hz: min(e["equalizer"]["response"], key=lambda p: abs(p[0] - hz))[1]
    check(1.5 < near(80) < 3.5 and -2.5 < near(3000) < -1.0 and 1.0 < near(10000) < 2.5,
          f"demo EQ response follows the bands ({near(80):.2f} / {near(3000):.2f} / {near(10000):.2f} dB)")
    c = e["clarity"]
    b = {x["name"]: x for x in c["bands"]}
    check(c["active"] and c["intensity"] == 0.6 and [x["name"] for x in c["bands"]]
          == ["low_mid", "presence", "detail"] and b["low_mid"]["role"] == "detector",
          "demo clarity: intensity 0.6; bands low-mid (detector), presence, detail")
    check(abs(b["low_mid"]["lower_hz"] - 200) < 0.01 and abs(b["low_mid"]["upper_hz"] - 1500) < 0.01
          and abs(b["presence"]["lower_hz"] - 1500) < 0.01 and abs(b["presence"]["upper_hz"] - 5000) < 0.01
          and abs(b["detail"]["lower_hz"] - 5000) < 0.01 and abs(b["detail"]["upper_hz"] - 12000) < 0.01,
          "clarity band edges from the real filters: 200-1500 / 1500-5000 / 5000-12000 Hz at 48 kHz")
    import math
    expect = 20 * math.log10(1 + 0.6 * (10 ** (3.0 / 20) - 1))
    check(abs(b["presence"]["max_effective_boost_db"] - expect) < 1e-4
          and b["low_mid"]["max_effective_boost_db"] == 0,
          f"clarity effective maximum boost = 1 + intensity(10^(dB/20) - 1): {expect:.3f} dB for presence")
    check(e["surround"]["active"] and e["surround"]["width"] == 1.3 and e["surround"]["depth"] == 0.4
          and len(e["surround"]["break_frequencies_hz"]) > 0,
          "demo surround: width 1.3, depth 0.4, all-pass break frequencies reported")
    r = e["reverb"]
    check(r["active"] and r["wet"] == 0.15 and r["decay_time_seconds"] == 1.2
          and r["pre_delay_samples"] == 480,
          "demo reverb: wet 0.15, decay 1.2 s, 10 ms pre-delay = 480 samples")
    check(d["latency_samples"] == 751, "demo total latency also 751 samples")

    rc, h, _ = info(tool, "--preset", "neutral", "--rate", "44100")
    check(rc == 0 and h["sample_rate"] == 44100 and h["effects"]["limiter"]["latency_samples"] == 221,
          "44.1 kHz: limiter lookahead 221 samples")
    rc, _, _ = info(tool, "--preset", "loud")
    rc2, _, _ = info(tool, "--rate", "12x")
    check(rc == 2 and rc2 == 2, "invalid preset or rate: exit 2")

    # --values (M16): parameter values applied on top of the preset, with the
    # runtime-control registry's validation.
    vals = {"limiter.ceiling_db": -6, "surround.width": 0.5,
            "equalizer.bands": [{"frequency_hz": 1000, "gain_db": 6, "bandwidth_octaves": 1}]}
    rc, v, _ = info(tool, "--preset", "neutral", "--values", json.dumps(vals))
    e = v["effects"] if v else {}
    near = lambda hz: min(e["equalizer"]["response"], key=lambda p: abs(p[0] - hz))[1]
    check(rc == 0 and v["values_applied"] is True and e["limiter"]["ceiling_db"] == -6
          and abs(e["limiter"]["ceiling_linear"] - 0.501187) < 1e-5 and e["surround"]["width"] == 0.5
          and e["equalizer"]["active"] and 5.5 < near(1000) < 6.5,
          f"--values: ceiling -6 dB, width 0.5, EQ +6 dB at 1 kHz from the real coefficients ({near(1000):.2f} dB)")
    rc, plain, _ = info(tool, "--preset", "demo")
    check(rc == 0 and "values_applied" not in plain, "without --values: output unchanged (no values_applied)")
    bad = [("limiter.ceiling_db", 3), ("equalizer.tap_count", 1024), ("nope", 1), ("surround.width", "x")]
    rcs = [info(tool, "--values", json.dumps({k: x}))[0] for k, x in bad]
    rc44, _, err = info(tool, "--rate", "44100", "--values", json.dumps({"reverb.damping_frequency_hz": 20000}))
    check(rcs == [2, 2, 2, 2] and rc44 == 2 and "damping" in err,
          "--values: out-of-range, even taps, unknown parameter, wrong type, damping >= 0.45 fs: exit 2")

    # v1.1 effect switches: every effect reports "enabled"; a switched-off
    # effect is inactive whatever its settings; latency is unchanged.
    rc, d, _ = info(tool, "--preset", "demo")
    check(rc == 0 and all(d["effects"][k]["enabled"] is True and d["effects"][k]["active"]
                          for k in ("clarity", "surround", "reverb", "limiter")),
          "demo: every effect enabled and active")
    off = {f"{k}.enabled": False for k in ("equalizer", "clarity", "surround", "reverb", "limiter")}
    rc, v, _ = info(tool, "--preset", "demo", "--values", json.dumps(off))
    e = v["effects"] if v else {}
    check(rc == 0 and all(e[k]["enabled"] is False and e[k]["active"] is False for k in e)
          and e["surround"]["width"] == 1.3 and e["limiter"]["ceiling_db"] == -1 and v["latency_samples"] == 751,
          "all switched off: inactive, settings kept, latency still 751 samples")
    rc, _, _ = info(tool, "--values", json.dumps({"reverb.enabled": 1}))
    check(rc == 2, "--values: a switch given as a number: exit 2 (booleans only)")

    if FAILURES:
        print(f"\n{len(FAILURES)} preset-info test(s) failed.")
        return 1
    print("\nAll preset-info tests passed.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
