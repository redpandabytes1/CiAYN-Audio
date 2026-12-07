#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""M20 P0: where does the silent interval at playback start come from?

Private stack only (measure_rig.Rig); the real session is only read (by the
Rig's RealSessionGuard).

A deterministic noise signal (every sample identifiable, independent L / R)
is played with pw-play into the default output. One 6-channel pw-record
timeline taps:

    ch 0-1  the player's output ports          (what the application sent)
    ch 2-3  the gate's monitor ports            (what CiAYN received)
    ch 4-5  the test sink's monitor ports       (what reached the device)

Every tap is mapped back to the signal: for its first nonzero sample, the
signal index it carries, then whether everything after it continues the
signal without a gap. Configurations (N trials each):

    A  no CiAYN: the player plays into the test sink directly (baseline)
    B  CiAYN neutral, the gui_controls order: engine (re)started, player
       started, then the recorder links its taps
    C  CiAYN neutral, engine (re)started, the recorder's monitor taps linked
       BEFORE the player starts: these taps hold the stream from its first
       sample
    D  as C, but the player starts after the engine has been idle with a
       previous playback finished (a warm start)
    E  routing enabled while the player is already playing (directly to the
       sink): the stream moves into the gate; the gate tap is linked as soon
       as the gate exists

Per trial the engine's counter deltas (not_ready, latch_muted, missing_input,
short_input, callbacks) and the node states before playback are recorded.

Attribution (C and D, taps linked before the audio):
  - gate first index > 0               -> PipeWire stream start (A shows it too)
  - output first index > gate first    -> CiAYN produced silence for samples
                                          it received (an interruption)
  - neither                            -> any gap in B is recorder alignment

Usage: startup_probe.py ENGINE PRESETS WORK [--trials N] [--only A,B,C,D,E]
"""

import argparse
import importlib.machinery
import importlib.util
import json
import os
import subprocess
import sys
import time

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(ROOT, "tests", "live"))
sys.path.insert(0, HERE)
import measure_rig  # noqa: E402


def _load(name, path):
    loader = importlib.machinery.SourceFileLoader(name, path)
    spec = importlib.util.spec_from_loader(name, loader)
    m = importlib.util.module_from_spec(spec)
    loader.exec_module(m)
    return m


rv = _load("routing_validation", os.path.join(ROOT, "tools", "routing_validation.py"))
pv = rv.pv
RATE = 48000
SINK = "ciayn-test-probe"
GATE = "ciayn-audio-sink"
PLAYER = "ciayn-probe-play"
REC = "ciayn-probe-rec"
CH6 = ["FL", "FR", "FC", "LFE", "RL", "RR"]
COUNTERS = ("callbacks", "processed", "not_ready", "latch_muted", "missing_input", "short_input",
            "rate_mismatch", "hold_cycles", "hold_releases", "hold_drained_frames", "hold_discarded_frames",
            "hold_overflow", "nonfinite")
KEY = 512   # samples used to identify a position in the signal


def make_signal(path, seconds=2.0):
    rng = np.random.default_rng(20)
    x = rng.uniform(-0.25, 0.25, size=(int(seconds * RATE), 2)).astype(np.float32)
    x[x == 0.0] = 1e-6   # no exact zeros: the first nonzero sample is the first sample
    pv.write_wav_f32(path, x, RATE)
    return x


class SignalIndex:
    """Signal position of a run of recorded samples (exact match: the neutral
    path is bit-exact, see the P0 accuracy test)."""

    def __init__(self, sig):
        self.sig = sig
        self.lookup = {}
        col = sig[:, 0]
        for i in range(len(col) - 4):
            self.lookup.setdefault(col[i:i + 4].tobytes(), i)

    def index_of(self, chunk):
        """chunk: (n, 2) float32 recorded samples; the signal index of chunk[0]
        or None."""
        if len(chunk) < KEY:
            return None
        i = self.lookup.get(np.ascontiguousarray(chunk[:4, 0]).tobytes())
        if i is None or i + KEY > len(self.sig):
            return None
        return i if np.array_equal(chunk[:KEY], self.sig[i:i + KEY]) else None

    def continuity(self, rec, start, idx):
        """Number of samples from rec[start] (= signal idx) on that continue the
        signal exactly, until the signal ends."""
        n = min(len(rec) - start, len(self.sig) - idx)
        if n <= 0:
            return 0
        eq = np.all(rec[start:start + n] == self.sig[idx:idx + n], axis=1)
        bad = np.flatnonzero(~eq)
        return int(bad[0]) if len(bad) else n


def tap_facts(si, rec):
    """First nonzero recorded sample, its signal index, and how far the
    signal continues from there."""
    nz = np.flatnonzero(np.any(rec != 0.0, axis=1))
    if not len(nz):
        return {"first_rec": None}
    # Links are made port by port: the first samples can carry one channel
    # only. Identify from the first sample with both channels.
    both = np.flatnonzero(np.all(rec != 0.0, axis=1))
    r0 = int(both[0]) if len(both) else int(nz[0])
    idx = si.index_of(rec[r0:r0 + KEY])
    out = {"first_rec": r0, "first_any_rec": int(nz[0]), "first_sig": idx}
    if idx is not None:
        cont = si.continuity(rec, r0, idx)
        out["continues"] = cont
        out["reaches_signal_end"] = idx + cont == len(si.sig)
    return out


def node_states(names):
    out = {}
    for o in json.loads(rv.run(["pw-dump"]).stdout or "[]"):
        if o.get("type", "").endswith(":Node"):
            n = o.get("info", {}).get("props", {}).get("node.name")
            if n in names:
                out[n] = o.get("info", {}).get("state")
    return out


def counters(rig):
    st = rig.status()
    sock = st.get("control_socket")
    if not sock:
        return None
    r = subprocess.run([sys.executable, "-I", os.path.join(ROOT, "tools", "ciayn-ctl"), "--socket", sock,
                        "--json", "status"], capture_output=True, text=True, timeout=10)
    try:
        doc = json.loads(r.stdout)
    except ValueError:
        return None
    flat = {}

    def walk(o):
        if isinstance(o, dict):
            for k, v in o.items():
                if k in COUNTERS and isinstance(v, (int, float)):
                    flat[k] = v
                else:
                    walk(v)
    walk(doc)
    return flat


def wait_processing(rig, timeout=20):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if rig.status().get("safety") in ("processing", "ready-idle"):
            return True
        time.sleep(0.2)
    return False


def start_recorder(procs, path):
    procs.start(["pw-record", "--channels", "6", "--channel-map", ",".join(CH6), "--format", "f32",
                 "-P", f"{{ node.name = {REC} node.autoconnect = false {rv.NOSTATE} }}",
                 path])
    if not pv.wait_for_ports([f"{REC}:input_{c}" for c in CH6]):
        raise RuntimeError("recorder ports missing")


def link_taps(procs, taps):
    t = {}
    for src, ch in taps:
        t0 = time.monotonic()
        if not procs.link(src, f"{REC}:input_{ch}"):
            raise RuntimeError(f"link {src} failed")
        t[src] = round(time.monotonic() - t0, 4)
    return t


def trial(rig, cfg, k, work, sig_path, si, ciayn):
    procs = rv.Procs()
    path = os.path.join(work, f"{cfg}-{k:02d}.wav")
    player_taps = [(f"{PLAYER}:output_FL", "FL"), (f"{PLAYER}:output_FR", "FR")]
    gate_taps = [(f"{GATE}:monitor_FL", "FC"), (f"{GATE}:monitor_FR", "LFE")] if ciayn else []
    sink_taps = [(f"{SINK}:monitor_FL", "RL"), (f"{SINK}:monitor_FR", "RR")]
    facts = {"cfg": cfg, "trial": k}
    try:
        if ciayn and cfg in ("B", "C"):
            rc, out = rig.restart("neutral")
            if rc != 0 or not wait_processing(rig):
                raise RuntimeError("engine restart failed: " + out[-300:])
        if ciayn and cfg == "D":
            time.sleep(3.0)   # idle after the previous playback
        facts["states_before"] = node_states({SINK, GATE, "ciayn-audio-capture", "ciayn-audio-output"})
        c0 = counters(rig) if ciayn else None
        t_rec = time.monotonic()
        start_recorder(procs, path)
        if cfg in ("A", "C", "D"):
            facts["link_s"] = link_taps(procs, gate_taps + sink_taps)   # before the audio
            time.sleep(0.2)
        t_play = time.monotonic()
        rv.player(procs, PLAYER, sig_path)
        facts["player_after_recorder_s"] = round(t_play - t_rec, 3)
        if cfg == "B":
            facts["link_s"] = link_taps(procs, player_taps + gate_taps + sink_taps)   # gui_controls order
        else:
            link_taps(procs, player_taps)
        time.sleep(len(si.sig) / RATE + 1.0)
        c1 = counters(rig) if ciayn else None
    finally:
        procs.cleanup()
    rec = pv.read_wav_f32(path).astype(np.float32)   # f32 on disk, float64 in memory
    if not os.environ.get("PROBE_KEEP"):
        os.unlink(path)   # keep only the derived facts
    facts["player"] = tap_facts(si, rec[:, 0:2])
    facts["gate"] = tap_facts(si, rec[:, 2:4]) if ciayn else None
    facts["sink"] = tap_facts(si, rec[:, 4:6])
    if c0 and c1:
        facts["counters"] = {k2: c1.get(k2, 0) - c0.get(k2, 0) for k2 in COUNTERS}
    return facts


def extra_delay(f):
    """Startup delay beyond the DSP latency (751): from where the gate tap and
    the sink tap place the same signal sample on the recording timeline."""
    g, s = f.get("gate") or {}, f["sink"]
    if g.get("first_sig") is None or s.get("first_sig") is None:
        return None
    return s["first_rec"] - (g["first_rec"] + (s["first_sig"] - g["first_sig"])) - 751


def trial_e(rig, k, work, sig_path, si):
    """Enable while playing. The enable restarts the (private) WirePlumber,
    which removes a recorder that exists before it, so the taps are linked
    right after enable returns. What happens before the taps exist is
    covered by CiAYN's own counters (no not-ready cycle, no discarded hold);
    the taps then show that the output carries every sample the gate passed
    on, in order, from the gate tap's first sample."""
    procs = rv.Procs()
    path = os.path.join(work, f"E-{k:02d}.wav")
    facts = {"cfg": "E", "trial": k}
    try:
        rig.cli("disable", timeout=60)
        rv.player(procs, PLAYER, sig_path)
        time.sleep(0.3)
        rc, out = rig.enable("neutral")
        facts["enable_rc"] = rc
        start_recorder(procs, path)
        facts["link_s"] = link_taps(procs, [(f"{GATE}:monitor_FL", "FC"), (f"{GATE}:monitor_FR", "LFE"),
                                            (f"{SINK}:monitor_FL", "RL"), (f"{SINK}:monitor_FR", "RR")])
        time.sleep(len(si.sig) / RATE + 0.5)
        facts["counters"] = counters(rig)
    finally:
        procs.cleanup()
    rec = pv.read_wav_f32(path).astype(np.float32)
    if not os.environ.get("PROBE_KEEP"):
        os.unlink(path)
    facts["player"] = {"first_rec": None}
    facts["gate"] = tap_facts(si, rec[:, 2:4])
    facts["sink"] = tap_facts(si, rec[:, 4:6])
    return facts


def attribute(f):
    """One verdict per trial."""
    s, g, p = f["sink"], f.get("gate"), f["player"]
    if s.get("first_sig") is None:
        return "no-output"
    if s.get("continues") is not None and not s.get("reaches_signal_end"):
        return "mid-stream-gap-at-output"
    if g is None:
        return "pipewire-start" if s["first_sig"] > 0 else "complete"
    if g.get("first_sig") is None:
        return "no-gate-audio"
    if not g.get("reaches_signal_end"):
        return "mid-stream-gap-at-gate"
    if f["cfg"] == "E":
        c = f.get("counters") or {}
        if c.get("not_ready") or c.get("hold_discarded_frames") or c.get("hold_overflow"):
            return "ciayn-dropped-before-taps"
    # A CiAYN-attributed gap: the output starts later in the signal than the
    # gate tap does (the gate tap may itself be linked after the start).
    if s["first_sig"] > g["first_sig"]:
        return f"ciayn-dropped-{s['first_sig'] - g['first_sig']}"
    if g["first_sig"] > 0 and f["cfg"] in ("C", "D"):
        return "pipewire-start"
    return "complete"


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("engine")
    ap.add_argument("presets")
    ap.add_argument("work")
    ap.add_argument("--trials", type=int, default=20)
    ap.add_argument("--only", default="A,B,C,D,E")
    a = ap.parse_args()
    os.makedirs(a.work, exist_ok=True)
    sig_path = os.path.join(a.work, "probe-signal.wav")
    sig = make_signal(sig_path)
    si = SignalIndex(sig)
    results = []
    rig = measure_rig.Rig(a.engine, a.presets, sinks=(SINK,))
    problems = ["not closed"]
    try:
        cfgs = a.only.split(",")
        if "A" in cfgs:
            for k in range(a.trials):
                results.append(trial(rig, "A", k, a.work, sig_path, si, ciayn=False))
                print(json.dumps(results[-1]), flush=True)
        rc, out = rig.enable("neutral")
        if rc != 0 or not wait_processing(rig):
            raise RuntimeError("enable failed: " + out[-400:])
        for cfg in [c for c in cfgs if c not in ("A", "E")]:
            for k in range(a.trials):
                results.append(trial(rig, cfg, k, a.work, sig_path, si, ciayn=True))
                print(json.dumps(results[-1]), flush=True)
        if "E" in cfgs:
            for k in range(a.trials):
                results.append(trial_e(rig, k, a.work, sig_path, si))
                print(json.dumps(results[-1]), flush=True)
    finally:
        problems = rig.close()
    for f in results:
        f["verdict"] = attribute(f)
        f["extra_delay"] = extra_delay(f)
    summary = {}
    for f in results:
        summary.setdefault(f["cfg"], {}).setdefault(f["verdict"], 0)
        summary[f["cfg"]][f["verdict"]] += 1
    delays = {}
    for f in results:
        if f["extra_delay"] is not None:
            delays.setdefault(f["cfg"], []).append(f["extra_delay"])
    summary["extra_startup_delay_samples"] = {c: sorted(set(v)) for c, v in delays.items()}
    doc = {"trials": results, "summary": summary, "rig_problems": problems,
           "real_session_accounted": rig.real.accounted}
    with open(os.path.join(a.work, "startup-probe.json"), "w") as fh:
        json.dump(doc, fh, indent=1)
    print("\nsummary:", json.dumps(summary, indent=1))
    print("rig problems:", problems)
    return 0 if not problems else 1


if __name__ == "__main__":
    sys.exit(main())
