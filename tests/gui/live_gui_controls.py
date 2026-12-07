#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Live GUI controls test for ciayn-audio-gui (Milestone 16). Manual, not CTest.

Usage: live_gui_controls.py <ciayn-audio-gui> <ciayn-audio> <ciayn-presets> <work dir>
Needs numpy (signal analysis).

M19 follow-up: runs on a PRIVATE PipeWire + WirePlumber
(tests/live/measure_rig.py: ciayn-test-<id> user units, private HOME / XDG)
whose default output is the test sink ciayn-test-gui-ctl; the real
tools/ciayn-routing enables routing there (--test-units / --test-runtime;
the GUI passes them on every helper call). The real session is never
touched (checked). The engine runs as in production, with its default
runtime control socket, which the GUI discovers through
`ciayn-routing status`. Every measurement and threshold below is the
original M16 one; changes are marked "M19 port".

  1. Routing is enabled with the CLI; a test signal (independent L/R noise
     bursts, alternately loud and quiet, with silent gaps) is played into
     the test sink, so it passes through CiAYN; the player's output and the
     sink's monitor are recorded on one timeline.
  2. `ciayn-audio-gui --self-test-live-controls` changes, through its UI:
     limiter ceiling -10 dB and back, an EQ band (+6 dB at 1 kHz) added and
     removed, surround width 0 and back, reverb wet 0.3 and back to 0,
     (v1.1) limiter output gain +12 dB, the limiter switched off and on,
     gain back to 0, surround reverse on and off,
     limiter lookahead 5 -> 2 ms (reconfiguration, confirmed in the dialog)
     and the demo preset (live load, confirmed). It waits for the engine's
     "Applied" each time and holds while this script measures.
  3. Per step, from the recording: output peak <= ceiling; transfer gain at
     1 kHz within 0.3 dB of +6; L/R correlation > 0.999 at width 0; reverb
     tail in the gaps with wet 0.3 and silent gaps with wet 0; the output
     delay changes by exactly the reported latency change; no dropout in
     the signal except within the reconfiguration windows. The engine
     process and its instance stay the same throughout (no restart), and
     pw-top reports 0 xruns on CiAYN's nodes.
  4. The GUI exits: routing still runs with the same process and socket.
  5. Cleanup: disable, destroy the sink; the default output is unchanged
     and nothing is left behind.

Clicks during ramps are measured by tools/control_validation.py (M15) on
the same engine code paths with a sine; this test uses noise, where a
second-difference click metric is not meaningful.
"""


import importlib.machinery
import importlib.util
import json
import os
import re
import signal
import subprocess
import sys
import tempfile
import time

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
SINK = "ciayn-test-gui-ctl"
HELPER = os.path.join(ROOT, "tools", "ciayn-routing")
RATE = 48000
PERIOD = 1.2          # loud burst 0.3 s, gap 0.3 s, quiet burst 0.3 s, gap 0.3 s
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
sys.path.insert(0, os.path.join(ROOT, "tests", "live"))
import measure_rig  # noqa: E402
RIG = None
# M19 port: CiAYN's nodes in pw-top. Until M18 "ciayn-audio-sink" was the
# engine's capture node; since M19 it is the gate, and the engine's nodes
# are ciayn-audio-capture and ciayn-audio-output: all three are checked.
CIAYN_NODES = ("ciayn-audio-sink", "ciayn-audio-capture", "ciayn-audio-output")


def status():
    return RIG.status()


def unit_state():
    # M19 port: the private stack's engine unit (was ciayn-audio-routing.service).
    return RIG.unit_state()


def main_pid():
    return RIG.main_pid()


def signal_file(path, seconds):
    rng = np.random.default_rng(16)
    n = int(seconds * RATE)
    x = np.zeros((n, 2))
    t = np.arange(n) / RATE
    phase = np.mod(t, PERIOD)
    loud = phase < 0.3
    quiet = (phase >= 0.6) & (phase < 0.9)
    x[loud] = rng.uniform(-0.7, 0.7, size=(int(loud.sum()), 2))
    x[quiet] = rng.uniform(-0.1, 0.1, size=(int(quiet.sum()), 2))
    pv.write_wav_f32(path, x.astype(np.float32), RATE)
    return x


def db(v):
    return 20 * np.log10(max(float(v), 1e-12))


def band_gain_db(inp, out, hz, width=1 / 24):
    """|out/in| at hz (one-sided spectra averaged over 8192-point frames)."""
    nfft = 8192
    win = np.hanning(nfft)
    num = den = 0.0
    freqs = np.fft.rfftfreq(nfft, 1 / RATE)
    sel = (freqs > hz * 2 ** -width) & (freqs < hz * 2 ** width)
    for s in range(0, len(inp) - nfft, nfft // 2):
        a = np.fft.rfft(inp[s:s + nfft] * win)
        b = np.fft.rfft(out[s:s + nfft] * win)
        num += float(np.sum(np.abs(b[sel]) ** 2))
        den += float(np.sum(np.abs(a[sel]) ** 2))
    return 10 * np.log10(num / den) if den > 0 else float("nan")


def main():
    global RIG
    if len(sys.argv) != 5:
        print(__doc__)
        return 2
    gui, binary, presets, work = (os.path.abspath(a) for a in sys.argv[1:])
    os.makedirs(work, exist_ok=True)
    signal.signal(signal.SIGTERM, rv._terminate)
    signal.signal(signal.SIGHUP, rv._terminate)
    # M19 port: a private stack whose default output is the test sink (was
    # rv.startup_guard() + rv.TestSink(SINK, 1) on the real session).
    RIG = measure_rig.Rig(binary, presets, sinks=(SINK,))
    guardian = rv.Guardian(RIG.guardian_cmds())
    default_before = rv.Graph().default_sink()
    configured_before = rv.default_metadata().get("default.configured.audio.sink")
    print(f"private default output before: {default_before}; configured: {configured_before}")
    procs = rv.Procs()
    problems = ["not closed"]
    try:
        print("\n== 1. Routing (CLI) and test signal")
        rc, out = RIG.enable("neutral")   # M19 port: was enable --target-sink SINK
        g, t = rv.wait_for(lambda g: g.id("ciayn-audio-sink") is not None, 8)
        pid0 = main_pid()
        check(rc == 0 and t is not None and pid0 is not None,
              f"routing enabled with the CLI (engine unit MainPID {pid0})")
        sig_path = os.path.join(work, "signal.wav")
        sig = signal_file(sig_path, 150)
        rec_path = os.path.join(work, "rec.wav")
        rv.player(procs, "ciayn-gui-ctl-play", sig_path)   # M19 port: the default output = SINK
        ok = rv.recorder(procs, "ciayn-gui-ctl-rec", rec_path,
                         ["ciayn-gui-ctl-play:output_FL", "ciayn-gui-ctl-play:output_FR",
                          f"{SINK}:monitor_FL", f"{SINK}:monitor_FR"])
        t_rec = time.monotonic()
        st = {}
        for _ in range(60):
            st = status()
            if st.get("latency_samples") is not None and st.get("control_socket"):
                break
            time.sleep(0.25)
        sock = st.get("control_socket")
        check(ok and sock and st.get("streams_into_ciayn"),
              f"signal plays through CiAYN into {SINK}; recorder linked; control socket {sock}")
        top_before = rv.top_rows()

        print("\n== 2. Live changes through the GUI")
        # M19 port: helper calls drive the private stack (was CIAYN_GUI_TEST_TARGET_SINK).
        env = RIG.gui_env(True, {"CIAYN_LIVE_HOLD_MS": "4000"})
        cmd = [gui, "--self-test-live-controls", "--helper", HELPER, "--binary", binary,
               "--settings", os.path.join(work, "gui.ini")]
        p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=env,
                             preexec_fn=rv.child_setup())
        states = {}
        instances = set()
        for line in p.stdout:
            line = line.rstrip()
            print("    " + line, flush=True)
            m = re.match(r"\[live-controls\] state (\S+)(.*)", line)
            if m:
                states[m.group(1)] = (time.monotonic() - t_rec, m.group(2))
                mi = re.search(r"instance=(\w+)", line)
                if mi:
                    instances.add(mi.group(1))
        rc = p.wait(timeout=60)
        check(rc == 0, f"GUI live-controls self-test passed (exit {rc}); states: {list(states)}")
        time.sleep(1.0)
        top_after = rv.top_rows()
        procs.cleanup()   # stops the player and the recorder

        print("\n== 3. Measurements")
        rec = pv.read_wav_f32(rec_path)
        inp, out = rec[:, :2].astype(np.float64), rec[:, 2:4].astype(np.float64)

        def window(name, start=1.2, length=2.4):
            if name not in states:
                return None
            s = int((states[name][0] + start) * RATE)
            return slice(s, s + int(length * RATE))

        def latency(name):
            m = re.search(r"latency=(-?\d+)", states.get(name, (0, ""))[1])
            return int(m.group(1)) if m else None

        def lag_at(name):
            w = window(name)
            lag, rho = pv.find_lag(inp[w, 0], out[w.start:w.stop + 8192, 0], max_lag=8192)
            return lag, rho

        base_lag, _ = lag_at("ready")
        base_lag_name = "ready"
        print(f"    output delay at start: {base_lag} samples")
        # Segments from the recorded input itself (the recording starts after
        # the player): 10 ms blocks, by input peak.
        blk = 480
        nb = len(inp) // blk
        env = np.max(np.abs(inp[:nb * blk]).reshape(nb, blk, 2), axis=(1, 2))
        silent_b = env == 0.0
        # Gap blocks with silence at least 2 blocks on both sides (no edges).
        gap_b = silent_b & np.roll(silent_b, 2) & np.roll(silent_b, -2)
        quiet_b = (env > 0.02) & (env < 0.15)
        quiet_b &= np.roll(quiet_b, 1) & np.roll(quiet_b, -1)
        active_b = env > 0.01

        def mask(blocks, w, lag=0):
            """Per-sample mask over output window w for input blocks shifted by lag."""
            idx = (np.arange(w.start, w.stop) - lag) // blk
            idx = np.clip(idx, 0, nb - 1)
            return blocks[idx]
        for name, ceiling in (("ceiling", -10.0), ("ceiling-back", -1.0)):
            w = window(name)
            if w is None:
                check(False, f"{name}: no measurement window")
                continue
            peak_in, peak_out = db(np.max(np.abs(inp[w]))), db(np.max(np.abs(out[w])))
            # -10: the input exceeds it, so the limiter must act; -1: above
            # the input peak, the signal passes unchanged.
            limiting = peak_in > ceiling
            check(peak_out <= ceiling + 0.01 and (limiting or abs(peak_out - peak_in) < 0.05),
                  f"ceiling {ceiling:+.0f} dBFS set in the GUI: output peak {peak_out:.2f} dBFS "
                  f"(input peak {peak_in:.2f})")
        # EQ: quiet bursts only (no limiting), out delayed by the measured lag.
        for name, target in (("eq-1k", 6.0), ("eq-flat", 0.0)):
            w = window(name)
            if w is None:
                check(False, f"{name}: no measurement window")
                continue
            lag, _ = lag_at(name)
            i = inp[w, 0]
            o = out[w.start + lag:w.stop + lag, 0]
            quiet = mask(quiet_b, w)
            g1k = band_gain_db(np.where(quiet, i, 0), np.where(quiet, o, 0), 1000)
            g100 = band_gain_db(np.where(quiet, i, 0), np.where(quiet, o, 0), 125)
            check(abs((g1k - g100) - target) <= 0.3,
                  f"{name}: transfer at 1 kHz {g1k - g100:+.2f} dB relative to 125 Hz (target {target:+.1f}, "
                  f"tolerance 0.3)")
        w = window("width0")
        if w is not None:
            seg = out[w]
            rho = float(np.corrcoef(seg[:, 0], seg[:, 1])[0, 1])
            check(rho > 0.999, f"surround width 0: output L/R correlation {rho:.5f} (> 0.999)")
        for name, want_tail in (("wet", True), ("dry-wet0", False)):
            w = window(name)
            if w is None:
                check(False, f"{name}: no measurement window")
                continue
            lag, _ = lag_at(name)
            gap = mask(gap_b, w, lag)
            gap_rms = db(np.sqrt(np.mean(out[w][gap] ** 2)))
            if want_tail:
                check(gap_rms > -70, f"reverb wet 0.3: tail in the gaps ({gap_rms:.1f} dBFS RMS)")
            else:
                check(gap_rms < -100, f"reverb wet 0: the gaps are silent again ({gap_rms:.1f} dBFS RMS)")
        # v1.1: limiter output gain +12 dB (limited at the -1 dBFS ceiling),
        # limiter switched off (no limiting; the gain is inactive: unity),
        # on again (gain active and limited), surround reverse (L/R swap).
        def rms_gain(name):
            w = window(name)
            lag, _ = lag_at(name)
            act = mask(active_b, w)
            i = inp[w][act]
            o = out[w.start + lag:w.stop + lag][act]
            return db(np.sqrt(np.mean(o ** 2))) - db(np.sqrt(np.mean(i ** 2))), w
        for name, active in (("lim-gain12", True), ("lim-off", False), ("lim-on", True)):
            if window(name) is None:
                check(False, f"{name}: no measurement window")
                continue
            g, w = rms_gain(name)
            peak_out = db(np.max(np.abs(out[w])))
            if active:
                # Input peaks at about -3 dBFS: +12 dB drives the limiter, so
                # the peak sits at the -1 dBFS ceiling and the level rises.
                check(-1.1 <= peak_out <= -1.0 + 0.01 and g > 1.0,
                      f"{name}: output gain +12 dB active and limited: peak {peak_out:.2f} dBFS at the -1 "
                      f"ceiling, level {g:+.2f} dB")
            else:
                check(abs(g) < 0.1, f"{name}: limiter off, output gain inactive: level {g:+.3f} dB "
                                    f"(peak {peak_out:.2f} dBFS, no limiting)")
        for name, swapped in (("reverse", True), ("reverse-off", False)):
            w = window(name)
            if w is None:
                check(False, f"{name}: no measurement window")
                continue
            lag = base_lag   # constant latency (checked below); lag_at() correlates L with L
            i = inp[w]
            o = out[w.start + lag:w.stop + lag]
            act = mask(active_b, w)
            src = 1 if swapped else 0
            rho = float(np.corrcoef(o[act, 0], i[act, src])[0, 1])
            check(rho > 0.999, f"surround reverse {'on' if swapped else 'off'}: output L follows input "
                               f"{'R' if swapped else 'L'} (correlation {rho:.5f})")
        lat = {n: latency(n) for n in ("dry-wet0", "lim-gain12", "lim-off", "lim-on", "reverse", "reverse-off")}
        delays = {n: lag_at(n)[0] for n in lat if n in states and n != "reverse"}
        delays[base_lag_name] = base_lag
        check(len(set(v for v in lat.values() if v is not None)) == 1 and len(set(delays.values())) == 1,
              f"effect switches and new controls: reported latency {set(lat.values())}, output delay "
              f"{set(delays.values())} samples, unchanged")

        # Latency: the output delay changes by the reported change.
        for before, after in (("dry-wet0", "lookahead"), ("lookahead", "preset")):
            lb, la = latency(before), latency(after)
            if before == "dry-wet0":
                lb = latency("wet") if lb is None else lb
            if lb is None or la is None or before not in states or after not in states:
                check(False, f"{before} -> {after}: latency not reported")
                continue
            d0, _ = lag_at(before)
            d1, _ = lag_at(after)
            check(d1 - d0 == la - lb,
                  f"{after}: output delay {d0} -> {d1} samples ({d1 - d0:+d}), reported latency "
                  f"{lb} -> {la} ({la - lb:+d})")
        # Dropouts: within the bursts, no run of >= 64 zero output samples
        # except within 1 s after a reconfiguration.
        reconf = [states[n][0] for n in ("lookahead", "preset") if n in states]
        t_end = max(v[0] for v in states.values()) + 4.0 if states else 0
        n_end = min(len(out), int(t_end * RATE))
        bad = []
        lag = base_lag
        burst = mask(active_b & np.roll(active_b, 1) & np.roll(active_b, -1), slice(0, n_end), lag)
        zero = np.all(out[:n_end] == 0.0, axis=1)
        s = 0
        while s < n_end - 64:
            if burst[s] and zero[s] and zero[s:s + 64].all():
                t = s / RATE
                if not any(r - 4.5 <= t <= r + 1.0 for r in reconf):   # the step line follows the gap
                    bad.append(round(t, 3))
                s += 64
            else:
                s += 1
        check(not bad, f"no dropouts in the signal outside the reconfiguration windows ({bad[:5]})")
        errs = [int(r[8]) for r in top_after if r[-1] in CIAYN_NODES and r[8].isdigit()]
        for r in top_after:
            print("    pw-top: " + " ".join(r))
        check(errs and max(errs) == 0, f"pw-top: 0 xruns/errors on CiAYN's nodes ({errs})")
        _ = top_before

        print("\n== 4. After the GUI exited")
        st = status()
        pid1 = main_pid()
        check(pid1 == pid0 and len(instances) == 1,
              f"no restart: same engine process (MainPID {pid0} -> {pid1}), one engine instance {sorted(instances)}")
        check(st.get("running") and unit_state() == "active" and st.get("control_socket") == sock
              and os.path.exists(sock or "/nonexistent"),
              "routing still running with its control socket after the GUI closed")
        check(st.get("default_sink") == default_before, "default output unchanged while testing")
    finally:
        procs.cleanup()
        if unit_state() in ("active", "activating"):
            RIG.cli("disable")
        print("\n== 5. Cleanup")
        g, _ = rv.wait_for(lambda g: g.id("ciayn-audio-sink") is None, 5)
        left = sorted(str(p.get("node.name")) for p in g.nodes.values()
                      if str(p.get("node.name", "")).startswith("ciayn") and p.get("node.name") != SINK)
        check(g.default_sink() == default_before
              and rv.default_metadata().get("default.configured.audio.sink") == configured_before,
              f"default output unchanged ({g.default_sink()}), configured default unchanged")
        check(not left and unit_state() not in ("active", "activating"),
              f"no CiAYN or test nodes left ({left}), engine unit inactive")
        problems = RIG.close()
        guardian.dismiss()
    # Replaces "the user's GUI settings (~/.config/CiAYN) were not touched" and covers more.
    check(not problems, "real session unchanged (wireplumber/pipewire services, default output, "
          f"~/.config/CiAYN, ~/.config/wireplumber, ~/.local/state/wireplumber); no test units left {problems}")
    if FAILURES:
        print(f"\n{len(FAILURES)} check(s) failed.")
        return 1
    print("\nAll live GUI control checks passed.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
