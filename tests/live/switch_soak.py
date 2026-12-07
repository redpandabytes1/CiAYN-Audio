#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""v1.1 soak on a private PipeWire stack: random live effect switching.

Usage: switch_soak.py <ciayn-audio> <ciayn-presets> <work> [minutes]   (default 60)

On a private stack (tests/live/measure_rig.py; the real session is only
read), routing runs the demo preset while a looped noise/tone signal plays
through CiAYN into a test sink. Every 2-5 s a random change is sent with
ciayn-ctl: one or more effect switches, or one of the v1.1 parameters
(limiter output gain / pan, surround delay / reverse / mix / LP cutoff).
Every 30 s: engine MainPID and restart count, VmRSS of the engine process,
status (processing, latency), pw-top errors on CiAYN's nodes. At the end, a
10 s recording of the sink monitor is checked (finite, not silent).

Pass: every change applied; the same engine process throughout (no restart);
latency constant; RSS growth after the first 5 minutes < 2 MiB; 0 pw-top
errors on CiAYN's nodes; finite output; the real session unchanged.
"""

import json
import os
import random
import signal
import subprocess
import sys
import time

import importlib.machinery
import importlib.util

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
SINK = "ciayn-test-soak"
CTL = os.path.join(ROOT, "tools", "ciayn-ctl")
RATE = 48000
CIAYN_NODES = ("ciayn-audio-sink", "ciayn-audio-capture", "ciayn-audio-output")
FAILURES = []


def check(ok, name):
    print(("[PASS] " if ok else "[FAIL] ") + name, flush=True)
    if not ok:
        FAILURES.append(name)
    return ok


def load(name, path):
    loader = importlib.machinery.SourceFileLoader(name, path)
    spec = importlib.util.spec_from_loader(name, loader)
    module = importlib.util.module_from_spec(spec)
    loader.exec_module(module)
    return module


rv = load("routing_validation", os.path.join(ROOT, "tools", "routing_validation.py"))
pv = rv.pv
sys.path.insert(0, HERE)
import measure_rig  # noqa: E402

SWITCHES = ["equalizer.enabled", "clarity.enabled", "surround.enabled", "reverb.enabled", "limiter.enabled"]


def random_change(rng):
    k = rng.random()
    if k < 0.55:
        return [f"{s}={'on' if rng.random() < 0.5 else 'off'}" for s in rng.sample(SWITCHES, rng.randint(1, 3))]
    choice = rng.randrange(6)
    if choice == 0:
        return [f"limiter.output_gain_db={rng.uniform(-12, 12):.1f}"]
    if choice == 1:
        return [f"limiter.output_pan={rng.uniform(-1, 1):.2f}"]
    if choice == 2:
        return [f"surround.delay_ms={rng.uniform(0, 20):.1f}"]
    if choice == 3:
        return [f"surround.reverse={'on' if rng.random() < 0.5 else 'off'}"]
    if choice == 4:
        return [f"surround.mix={rng.uniform(0, 1):.2f}"]
    return [f"surround.lp_cutoff_hz={0 if rng.random() < 0.3 else round(rng.uniform(200, 20000))}"]


def rss_kib(pid):
    try:
        for line in open(f"/proc/{pid}/status"):
            if line.startswith("VmRSS:"):
                return int(line.split()[1])
    except OSError:
        pass
    return None


def main():
    if len(sys.argv) not in (4, 5):
        print(__doc__)
        return 2
    binary, presets, work = (os.path.abspath(a) for a in sys.argv[1:4])
    minutes = float(sys.argv[4]) if len(sys.argv) == 5 else 60.0
    os.makedirs(work, exist_ok=True)
    signal.signal(signal.SIGTERM, rv._terminate)
    signal.signal(signal.SIGHUP, rv._terminate)
    rig = measure_rig.Rig(binary, presets, sinks=(SINK,))
    guardian = rv.Guardian(rig.guardian_cmds())
    procs = rv.Procs()
    problems = ["not closed"]
    rng = random.Random(1101)
    try:
        rc, _ = rig.enable("demo")
        _, t = rv.wait_for(lambda g: g.id("ciayn-audio-sink") is not None, 8)
        pid0 = rig.main_pid()
        restarts0 = rig.n_restarts()
        check(rc == 0 and t is not None and pid0, f"routing enabled (demo), engine MainPID {pid0}")
        # 120 s of loud/quiet noise bursts and a tone, looped.
        x = np.random.default_rng(7).uniform(-0.5, 0.5, size=(120 * RATE, 2))
        tt = np.arange(120 * RATE) / RATE
        x[:, 0] += 0.3 * np.sin(2 * np.pi * 440 * tt)
        x *= (np.mod(tt, 2.0) < 1.2)[:, None]
        wav = os.path.join(work, "loop.wav")
        pv.write_wav_f32(wav, x.astype(np.float32), RATE)
        st = {}
        player = None
        for _ in range(120):
            st = rig.status()
            if st.get("control_socket") and st.get("latency_samples") is not None:
                break
            if player is None:
                player = rv.player(procs, "ciayn-soak-play", wav)
            time.sleep(0.25)
        sock = st.get("control_socket")
        latency0 = st.get("latency_samples")
        env = rig.tool_env()

        def ctl(*args):
            r = subprocess.run([sys.executable, "-I", CTL, "--socket", sock, "--json", *args], capture_output=True,
                               text=True, env=env, timeout=30)
            return r.returncode, r.stdout

        if player is None:
            player = rv.player(procs, "ciayn-soak-play", wav)
        t_end = time.monotonic() + minutes * 60
        next_poll = time.monotonic() + 30
        rss = []
        changes = failed = 0
        xrun_rows = []
        latencies = set()
        while time.monotonic() < t_end:
            if player.poll() is not None:   # loop the signal
                player = rv.player(procs, "ciayn-soak-play", wav)
            change = random_change(rng)
            rc, out = ctl("set", *change)
            changes += 1
            if rc != 0:
                failed += 1
                print(f"    set {change} failed: {out.strip()[:200]}", flush=True)
            time.sleep(rng.uniform(2, 5))
            if time.monotonic() >= next_poll:
                next_poll += 30
                pid = rig.main_pid()
                r = rss_kib(pid) if pid else None
                rss.append((time.monotonic(), r))
                s = rig.status()
                latencies.add(s.get("latency_samples"))
                rows = [row for row in rv.top_rows() if row[-1] in CIAYN_NODES]
                errs = [int(row[8]) for row in rows if row[8].isdigit()]
                xrun_rows.append(max(errs) if errs else 0)
                print(f"    t={(minutes * 60 - (t_end - time.monotonic())) / 60:5.1f} min pid {pid} rss {r} KiB "
                      f"latency {s.get('latency_samples')} changes {changes} (failed {failed}) "
                      f"pw-top errors {errs}", flush=True)
        # Final recording of the sink monitor.
        rec = os.path.join(work, "final.wav")
        ctl("set", *[f"{s}=on" for s in SWITCHES])
        if player.poll() is not None:
            player = rv.player(procs, "ciayn-soak-play", wav)
        time.sleep(1.0)
        rv.recorder(procs, "ciayn-soak-rec", rec, [f"{SINK}:monitor_FL", f"{SINK}:monitor_FR"])
        time.sleep(10)
        procs.cleanup()
        data = pv.read_wav_f32(rec)
        finite = bool(np.all(np.isfinite(data))) and len(data) > RATE * 5
        peak = float(np.max(np.abs(data))) if len(data) else 0.0
        pid1 = rig.main_pid()
        check(failed == 0 and changes > 0, f"{changes} random live changes in {minutes:g} min, all applied")
        check(pid1 == pid0 and rig.n_restarts() == restarts0,
              f"no restart: MainPID {pid0} -> {pid1}, restarts {restarts0} -> {rig.n_restarts()}")
        check(latencies == {latency0}, f"latency constant: {latency0} samples (seen {sorted(map(str, latencies))})")
        after5 = [r for t0, r in rss if r is not None and t0 >= rss[0][0] + 270] if rss else []
        growth = (max(after5) - min(after5)) if after5 else None
        check(growth is not None and growth < 2048,
              f"engine RSS after the first 5 min: {min(after5) if after5 else '?'} .. "
              f"{max(after5) if after5 else '?'} KiB (growth {growth} KiB < 2 MiB)")
        check(xrun_rows and max(xrun_rows) == 0, f"pw-top: 0 errors on CiAYN's nodes ({len(xrun_rows)} polls)")
        check(finite and peak > 1e-3, f"final 10 s recording: finite, peak {peak:.3f} (all effects on)")
    finally:
        procs.cleanup()
        if rig.unit_state() in ("active", "activating"):
            rig.cli("disable")
        problems = rig.close()
        guardian.dismiss()
    check(not problems, f"real session unchanged; no test units left {problems}")
    if FAILURES:
        print(f"\n{len(FAILURES)} check(s) failed.")
        return 1
    print("\nSoak passed.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
