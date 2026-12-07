#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""M20 blind listening sessions (P8): level-matched A/B/X with ratings.

Subjective results only: they are written to subjective.json and are never
mixed with the objective measurements. A reported audible artefact is
recorded as a release veto for analysis.

How a session works
  1. Routing must already be on and processing (enabling is a separate,
     approved step: A3). The tool only switches the RUNNING engine's preset
     (`ciayn-ctl preset`, a live load: nothing is saved, no preset file is
     written) and restores the original preset at the end.
  2. Loudness matching: for each condition the tool plays a short
     calibration excerpt at -30 dB through CiAYN, records the output sink's
     monitor and measures its integrated loudness (ITU-R BS.1770 K-weighting,
     ungated). Each condition then gets a playback gain so that all are
     equally loud (attenuation only). Gains are applied to the tool's own
     player, never to the system volume or the presets.
  3. Trials: A and B are two conditions (blind labels, randomised), X is one
     of them at random. Each trial plays A, B and X as excerpts of your
     material; you answer whether X is A or B. Afterwards you rate each blind
     label 1-5: clarity, tonal balance, width / space, bass, artefacts
     (5 = none), fatigue (5 = none), and may report an audible artefact.
  4. The mapping of labels to conditions is revealed only in the file.

Usage
  real:    listen.py --real --approved A4 --sink NAME --material song.wav \\
                     --conditions neutral,demo[,custom:ID] [--trials 10]
  private: listen.py --engine BIN --presets BIN --auto   (mechanics only)

Material: WAV (16/24/32-bit integer or 32-bit float), mono or stereo, any
rate PipeWire can resample. --gain-db (default -10) scales it before the
match gains; the result never exceeds 0 dBFS.
"""

import argparse
import json
import math
import os
import random
import struct
import subprocess
import sys
import tempfile
import time

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import harness as hz  # noqa: E402
import m20_common as mc  # noqa: E402

RATINGS = ("clarity", "tonal_balance", "width_space", "bass", "artefacts", "fatigue")


# ---------------------------------------------------------------- material

def read_wav(path):
    """(float array (n, ch) in [-1, 1], rate) for PCM 16/24/32 or float 32."""
    with open(path, "rb") as f:
        blob = f.read()
    if blob[:4] != b"RIFF" or blob[8:12] != b"WAVE":
        raise ValueError(f"{path}: not a WAV file")
    pos, fmt, data = 12, None, None
    while pos + 8 <= len(blob):
        cid, size = blob[pos:pos + 4], struct.unpack("<I", blob[pos + 4:pos + 8])[0]
        body = blob[pos + 8:pos + 8 + size]
        if cid == b"fmt ":
            tag, ch, rate, _, _, bits = struct.unpack("<HHIIHH", body[:16])
            if tag == 0xFFFE:
                tag = struct.unpack("<H", body[24:26])[0]
            fmt = (tag, ch, rate, bits)
        elif cid == b"data":
            data = body
            break
        pos += 8 + size + (size & 1)
    if not fmt or data is None:
        raise ValueError(f"{path}: no fmt / data chunk")
    tag, ch, rate, bits = fmt
    if tag == 3 and bits == 32:
        x = np.frombuffer(data[: len(data) // 4 * 4], dtype="<f4").astype(np.float64)
    elif tag == 1 and bits == 16:
        x = np.frombuffer(data[: len(data) // 2 * 2], dtype="<i2") / 32768.0
    elif tag == 1 and bits == 24:
        b = np.frombuffer(data[: len(data) // 3 * 3], dtype=np.uint8).reshape(-1, 3)
        v = (b[:, 0].astype(np.int32) | (b[:, 1].astype(np.int32) << 8) | (b[:, 2].astype(np.int32) << 16))
        x = np.where(v >= 1 << 23, v - (1 << 24), v) / float(1 << 23)
    elif tag == 1 and bits == 32:
        x = np.frombuffer(data[: len(data) // 4 * 4], dtype="<i4") / 2147483648.0
    else:
        raise ValueError(f"{path}: unsupported WAV format (tag {tag}, {bits} bit)")
    x = x[: len(x) // ch * ch].reshape(-1, ch)
    if ch == 1:
        x = np.repeat(x, 2, axis=1)
    return x[:, :2], rate


def demo_material(seconds=12.0, rate=48000, seed=3):
    """For the private rehearsal only: a chord with a beat and noise."""
    rng = np.random.default_rng(seed)
    t = np.arange(int(seconds * rate)) / rate
    chord = sum(np.sin(2 * np.pi * f * t + p) for f, p in ((220, 0), (277.2, 1), (329.6, 2), (55, 0.5)))
    beat = (np.sin(2 * np.pi * 2 * t) > 0.95) * rng.uniform(-1, 1, len(t))
    left = 0.15 * chord + 0.2 * beat + 0.02 * rng.uniform(-1, 1, len(t))
    right = 0.15 * np.roll(chord, 200) + 0.2 * beat + 0.02 * rng.uniform(-1, 1, len(t))
    return np.stack([left, right], axis=1), rate


# ---------------------------------------------------------------- loudness

K_48K = (((1.53512485958697, -2.69169618940638, 1.19839281085285), (1.0, -1.69065929318241, 0.73248077421585)),
         ((1.0, -2.0, 1.0), (1.0, -1.99004745483398, 0.99007225036621)))


def _biquad(x, b, a):
    y = np.empty_like(x)
    x1 = x2 = y1 = y2 = 0.0
    b0, b1, b2 = b
    _, a1, a2 = a
    for i, v in enumerate(x.tolist()):
        out = b0 * v + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2
        x2, x1, y2, y1 = x1, v, y1, out
        y[i] = out
    return y


def loudness(stereo):
    """Ungated BS.1770 loudness (LUFS) of a 48 kHz (n, 2) array."""
    total = 0.0
    for c in range(stereo.shape[1]):
        y = stereo[:, c]
        for b, a in K_48K:
            y = _biquad(y, b, a)
        total += float(np.mean(y * y)) if len(y) else 0.0
    return -0.691 + 10 * math.log10(total) if total > 0 else -200.0


# ---------------------------------------------------------------- engine control

class Engine:
    """Live preset switches of the running engine (ciayn-ctl; nothing saved)."""

    def __init__(self, b, preset_dir):
        self.b, self.preset_dir = b, preset_dir
        st = b.status()
        self.socket = st.get("control_socket")
        self.original = st.get("running_preset") or st.get("preset")
        if st.get("safety") not in ("processing", "ready-idle") or not self.socket:
            raise RuntimeError(f"routing must be on and processing (safety={st.get('safety')})")

    def load(self, preset):
        self.b.act("A4", f"ciayn-ctl preset {preset} (live; nothing saved)")
        argv = [sys.executable, "-I", hz.CTL, "--socket", self.socket, "--allow-reconfigure", "--wait", "10"]
        if self.preset_dir:
            argv += ["--preset-dir", self.preset_dir]
        r = mc.run(argv + ["preset", preset], env=self.b.env, timeout=30)
        if r.returncode != 0:
            raise RuntimeError(f"preset {preset}: " + (r.stdout + r.stderr).strip())
        time.sleep(0.3)

    def restore(self):
        if self.original:
            self.load(self.original)


# ---------------------------------------------------------------- playback

def play_excerpt(b, x, rate, name, wait=True):
    path = tempfile.mktemp(prefix="ciayn-listen-", suffix=".f32", dir=b.work)
    np.ascontiguousarray(x, dtype="<f4").tofile(path)
    b.act("A4", f"play excerpt {name} ({len(x) / rate:.1f} s, peak {20 * np.log10(max(np.max(np.abs(x)), 1e-9)):.1f} dBFS)")
    eff, _ = b.default_sink()
    b.sink_ok(eff)
    p = b.spawn(["pw-cat", "--playback", "--raw", "--format", "f32", "--rate", str(rate), "--channels", "2",
                 "-P", f"{{ node.name = {name} media.role = Music {hz.NOSTATE} }}", path], name)
    if wait:
        p.wait(timeout=len(x) / rate + 15)
        os.remove(path)
    return p


def measure_condition(b, eng, preset, x, rate, sink):
    """Loudness of `preset` at the sink monitor for calibration excerpt x."""
    eng.load(preset)
    rec = hz.Recorder(b, "m20-cal-rec", [f"{sink}:monitor_FL", f"{sink}:monitor_FR"])
    time.sleep(0.3)
    t0 = time.monotonic()
    play_excerpt(b, x, rate, "m20-cal")
    t1 = time.monotonic()
    rec.close()
    y = rec.read(t0, t1)
    act = np.flatnonzero(np.max(np.abs(y), axis=1) > 1e-5) if len(y) else []
    if len(act) < hz.RATE // 2:
        raise RuntimeError(f"calibration of {preset}: no output recorded on {sink}")
    return loudness(y[act[0]:act[-1]])


# ---------------------------------------------------------------- session

def ask(prompt, valid, auto):
    if auto is not None:
        v = auto()
        print(f"{prompt} {v}  (auto)")
        return v
    while True:
        v = input(prompt + " ").strip().upper()
        if v in valid:
            return v
        print(f"  answer one of: {', '.join(valid)}")


def binomial_p(k, n):
    """P(at least k correct of n by guessing)."""
    return sum(math.comb(n, i) for i in range(k, n + 1)) / 2 ** n if n else 1.0


def run_session(b, args, sink, material, rate, preset_dir):
    rng = random.Random(args.seed)
    eng = Engine(b, preset_dir)
    conds = args.conditions.split(",")
    labels = [chr(ord("P") + i) for i in range(len(conds))]
    rng.shuffle(labels)
    blind = dict(zip(conds, labels))
    excerpt = material[: int(args.excerpt * rate)] * (10 ** (args.gain_db / 20))
    cal = excerpt * (10 ** (-20 / 20))
    loud = {}
    # A silent stream keeps CiAYN's graph running: the engine applies preset
    # changes (tickets) only while its audio thread processes.
    keep = hz.Player(b, "m20-listen-keepalive", np.zeros((hz.RATE, 2)), loop=True)
    keep.wait_present(5)
    try:
        for c in conds:
            loud[c] = measure_condition(b, eng, c, cal, rate, sink)
        target = min(loud.values())
        gains = {c: target - loud[c] for c in conds}
        auto = None
        if args.auto:
            arng = random.Random(args.seed + 1)
            auto = lambda: arng.choice(["A", "B"])  # noqa: E731
        trials = []
        for i in range(args.trials):
            a, bb = rng.sample(conds, 2)
            x = rng.choice(["A", "B"])
            order = {"A": a, "B": bb, "X": a if x == "A" else bb}
            for tag in ("A", "B", "X"):
                c = order[tag]
                eng.load(c)
                y = np.clip(excerpt * 10 ** (gains[c] / 20), -1.0, 1.0)
                print(f"trial {i + 1}/{args.trials}: playing {tag} ...", flush=True)
                play_excerpt(b, y, rate, f"m20-listen-{tag.lower()}")
                time.sleep(0.4)
            ans = ask(f"trial {i + 1}: is X = A or B?", ("A", "B"), auto)
            trials.append({"A": blind[a], "B": blind[bb], "X_is": x, "answer": ans, "correct": ans == x})
        ratings = {}
        for c in conds:
            lab = blind[c]
            r = {}
            for k in RATINGS:
                r[k] = int(ask(f"rate {lab}: {k} (1-5)", ("1", "2", "3", "4", "5"),
                               (lambda: "4") if args.auto else None))
            ratings[lab] = r
        art = ask("did you hear any audible artefact (clicks, pumping, distortion)? Y/N", ("Y", "N"),
                  (lambda: "N") if args.auto else None)
        note = "" if args.auto else input("artefact / comments (free text): ")
    finally:
        try:
            eng.restore()
        finally:
            keep.close()
    k = sum(t["correct"] for t in trials)
    return {"conditions_blind": blind, "loudness_lufs": {blind[c]: round(v, 2) for c, v in loud.items()},
            "match_gain_db": {blind[c]: round(v, 2) for c, v in gains.items()}, "trials": trials,
            "abx_correct": k, "abx_n": len(trials), "abx_p_guessing": round(binomial_p(k, len(trials)), 4),
            "ratings": ratings, "artefact_reported": art == "Y", "release_veto": art == "Y", "comments": note,
            "auto": bool(args.auto), "material": args.material, "excerpt_s": args.excerpt, "gain_db": args.gain_db,
            "sink": sink, "original_preset_restored": eng.original}


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--real", action="store_true")
    ap.add_argument("--approved", action="append", default=[])
    ap.add_argument("--sink", action="append", default=[])
    ap.add_argument("--material")
    ap.add_argument("--conditions", default="neutral,demo")
    ap.add_argument("--preset-dir")
    ap.add_argument("--trials", type=int, default=10)
    ap.add_argument("--excerpt", type=float, default=8.0)
    ap.add_argument("--gain-db", type=float, default=-10.0)
    ap.add_argument("--seed", type=int, default=int(time.time()))
    ap.add_argument("--auto", action="store_true", help="answer automatically (private rehearsal only)")
    ap.add_argument("--engine")
    ap.add_argument("--presets")
    ap.add_argument("--out")
    args = ap.parse_args(argv)
    approved = mc.parse_approved(args.approved)
    if args.real and args.auto:
        print("--auto is for the private rehearsal only", file=sys.stderr)
        return 2
    work = mc.evidence_dir("listening-real" if args.real else "listening-private")
    if args.material:
        material, rate = read_wav(args.material)
    elif args.real:
        print("--real needs --material", file=sys.stderr)
        return 2
    else:
        material, rate = demo_material()
    if args.real:
        b = hz.RealBackend(approved, work, args.sink)
        sink = b.default_sink()[0]
        preset_dir = args.preset_dir
    else:
        b = hz.PrivateBackend(args.engine, args.presets, work)
        sink = b.default_sink()[0]
        preset_dir = b.preset_dir
        rc, out = b.enable("neutral", preset_dir)
        if rc != 0:
            print(out, file=sys.stderr)
    problems = []
    try:
        res = run_session(b, args, sink, material, rate, preset_dir)
        res["actions"] = b.log
        out = args.out or os.path.join(work, f"subjective-{time.strftime('%H%M%S')}.json")
        mc.write_json(out, res)
        print(f"ABX: {res['abx_correct']}/{res['abx_n']} correct (p = {res['abx_p_guessing']} by guessing); "
              f"match gains {res['match_gain_db']} dB; written to {out}")
    finally:
        if not args.real:
            b.disable()
        problems = b.close() or []
    if problems:
        print(f"problems: {problems}", file=sys.stderr)
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
