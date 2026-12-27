#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Live user-preset test (Milestone 17). Manual, not CTest.

Usage: live_gui_presets.py <ciayn-audio> <ciayn-presets> <work dir>
Needs numpy (signal analysis).

M19 follow-up: runs on a PRIVATE PipeWire + WirePlumber
(tests/live/measure_rig.py: ciayn-test-<id> user units, private HOME / XDG)
whose default output is the test sink ciayn-test-gui-preset, with a
TEMPORARY preset directory under <work dir> (the user's ~/.config/CiAYN is
never read or written - checked), and the real tools/ciayn-routing
(--test-units / --test-runtime). The real session is never touched
(checked). Every original M17 check and threshold is kept; changes are
marked "M19 port". Added for M19 (fail-closed): while routing is on, the
player is never linked to anything but CiAYN's gate - also across both
engine kills and the restart - and between the first kill and the restart
any audible output is still P1-processed (mono, <= -9.99 dBFS). Preset
operations on the running engine go through tools/ciayn-ctl, which sends the
same load_config / adopt_preset / detach_preset requests as the GUI (the GUI
side of these flows is covered by ciayn_gui_qml_presets_test against the
simulator).

  1. Startup restore: P1 (ceiling -10 dB, width 0, EQ +6 dB at 1 kHz) is the
     startup preset; `ciayn-routing enable` (default --preset startup). From
     the first non-silent output block: peak <= -10 dBFS, L/R correlation >
     0.999, and later +6 +- 0.3 dB at 1 kHz; status startup.loaded is P1.
  2. Live custom load of P2 (EQ and live values only): applied, same
     process, no zero run >= 64 samples in the signal, new values measured.
  3. P3 (lookahead 2 ms): refused without --allow-reconfigure, then applied;
     the output delay changes by the reported latency change.
  4. A live edit, then save-as: the file holds the value; the engine adopts
     it (custom, not modified).
  5. P1 loaded again; the engine is killed (SIGKILL): systemd (M19:
     Restart=always) brings back a new process running P1 (measured),
     startup.loaded P1; meanwhile the player is muted in the gate.
 5b. P1 (active and startup) is deleted with replacement Neutral during
     playback: no gap, same process, values unchanged, status unsaved /
     detached_from P1. Killed again: restarts with Neutral, no error.
  6. Corrupt startup preset: restart -> neutral, startup.error reported,
     audio keeps flowing.
  7. pw-top: 0 xruns; default output unchanged; nothing left behind.
"""


import importlib.machinery
import importlib.util
import json
import os
import signal
import stat
import subprocess
import sys
import time

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
SINK = "ciayn-test-gui-preset"
HELPER = os.path.join(ROOT, "tools", "ciayn-routing")
CTL = os.path.join(ROOT, "tools", "ciayn-ctl")
USER_CONFIG = os.path.expanduser("~/.config/CiAYN")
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
# M19 port: CiAYN's nodes in pw-top (until M18 "ciayn-audio-sink" was the
# engine's capture node; since M19 it is the gate): all three are checked.
CIAYN_NODES = ("ciayn-audio-sink", "ciayn-audio-capture", "ciayn-audio-output")
PLAYER, RECORDER = "ciayn-gui-preset-play", "ciayn-gui-preset-rec"


def tree_state(path):
    """(exists, sorted (relpath, mtime_ns, size)) of a directory tree."""
    if not os.path.exists(path):
        return (False, [])
    out = []
    for d, _, files in os.walk(path):
        for f in files:
            p = os.path.join(d, f)
            try:
                s = os.lstat(p)
                out.append((os.path.relpath(p, path), s.st_mtime_ns, s.st_size))
            except OSError:
                pass
    return (True, sorted(out))


def unit_state():
    # M19 port: the private stack's engine unit (was ciayn-audio-routing.service).
    return RIG.unit_state()


def main_pid():
    return RIG.main_pid()


def routing_status():
    st = RIG.status()
    return {} if "_raw" in st else st


def db(v):
    return 20 * np.log10(max(float(v), 1e-12))


def band_gain_db(inp, out, hz, width=1 / 24):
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


class Presets:
    def __init__(self, tool, pdir):
        self.tool, self.pdir = tool, pdir

    def run(self, *args, stdin=None):
        r = subprocess.run([self.tool, "--preset-dir", self.pdir, "--json", *args], input=stdin,
                           capture_output=True, text=True, timeout=10)
        try:
            return r.returncode, json.loads(r.stdout or "{}")
        except ValueError:
            return r.returncode, {"raw": r.stdout + r.stderr}

    def make(self, name, base, changes):
        _, made = self.run("duplicate", base, "--name", name)
        _, shown = self.run("show", made["id"])
        values = dict(shown["parameters"])
        values.update(changes)
        rc, upd = self.run("update", made["id"], "--revision", "1", "--values", "-", stdin=json.dumps(values))
        if rc != 0:
            raise RuntimeError(f"preset {name}: {upd}")
        return made["id"]


class Ctl:
    def __init__(self, tool, pdir):
        self.tool, self.pdir, self.sock = tool, pdir, None

    def run(self, *args):
        r = subprocess.run([sys.executable, "-I", CTL, "--socket", self.sock, "--preset-dir", self.pdir,
                            "--presets-tool", self.tool, *args], capture_output=True, text=True, timeout=30)
        return r.returncode, r.stdout + r.stderr

    def status(self):
        rc, out = self.run("--json", "status")
        try:
            return json.loads(out[out.index("{"):]).get("result", {}) if rc == 0 else {}
        except ValueError:
            return {}

    def get(self, param):
        rc, out = self.run("--json", "get", param)
        try:
            return json.loads(out[out.index("{"):]).get("value")   # the parameter object
        except ValueError:
            return None


def main():
    global RIG
    if len(sys.argv) != 4:
        print(__doc__)
        return 2
    binary, tool, work = (os.path.abspath(a) for a in sys.argv[1:])
    os.makedirs(work, exist_ok=True)
    os.chmod(work, stat.S_IRWXU)
    signal.signal(signal.SIGTERM, rv._terminate)
    signal.signal(signal.SIGHUP, rv._terminate)
    user_before = tree_state(USER_CONFIG)
    # M19 port: a private stack whose default output is the test sink (was
    # rv.startup_guard() + rv.TestSink(SINK, 1) on the real session).
    RIG = measure_rig.Rig(binary, tool, sinks=(SINK,))
    default_before = rv.Graph().default_sink()
    configured_before = rv.default_metadata().get("default.configured.audio.sink")
    print(f"default output before: {default_before}; configured: {configured_before}")

    cfg = os.path.join(work, "config")
    os.makedirs(cfg, mode=0o700, exist_ok=True)
    pdir = os.path.join(cfg, "CiAYN", "presets")
    presets = Presets(tool, pdir)
    ctl = Ctl(tool, pdir)
    eq6 = [{"frequency_hz": 1000, "gain_db": 6, "bandwidth_octaves": 1}]
    p1 = presets.make("P1 startup", "neutral", {"limiter.ceiling_db": -10, "surround.width": 0,
                                                "equalizer.bands": eq6})
    p2 = presets.make("P2 live", "neutral", {"limiter.ceiling_db": -6, "surround.width": 1,
                                             "equalizer.bands": []})
    p3 = presets.make("P3 lookahead", "neutral", {"limiter.ceiling_db": -6, "surround.width": 1,
                                                  "limiter.lookahead_ms": 2})
    rc, _ = presets.run("startup", "set", "custom:" + p1)
    check(rc == 0, f"temporary preset directory {pdir}: P1 {p1} set as startup")

    guardian = rv.Guardian(RIG.guardian_cmds())
    procs = rv.Procs()
    marks = {}
    mon = measure_rig.link_monitor(RIG)
    t_on = t_off = None
    problems = ["not closed"]
    try:
        print("\n== 1. Startup restore")
        t_on = time.monotonic()
        rc, out = RIG.enable("startup", pdir)   # M19 port: was enable --target-sink SINK (default startup)
        g, t = rv.wait_for(lambda g: g.id("ciayn-audio-sink") is not None, 8)
        pid0 = main_pid()
        check(rc == 0 and t is not None and pid0 is not None, f"routing enabled (MainPID {pid0})\n{out.strip()}")
        sig_path = os.path.join(work, "signal.wav")
        x = np.zeros((int(200 * RATE), 2))
        tt = np.arange(len(x)) / RATE
        ph = np.mod(tt, PERIOD)
        rng = np.random.default_rng(17)
        loud, quiet = ph < 0.3, (ph >= 0.6) & (ph < 0.9)
        x[loud] = rng.uniform(-0.7, 0.7, size=(int(loud.sum()), 2))
        x[quiet] = rng.uniform(-0.1, 0.1, size=(int(quiet.sum()), 2))
        pv.write_wav_f32(sig_path, x.astype(np.float32), RATE)
        rec_path = os.path.join(work, "rec.wav")
        # The recorder's ports are linked one pw-link at a time. Its output
        # channels (the sink's monitor) are linked BEFORE the player starts:
        # if audio already flowed, a quantum could reach monitor_FL before
        # monitor_FR was linked, and the first-block check would measure a
        # one-channel recording instead of the engine's output (seen once:
        # outL from sample 1024, outR from 2048, the engine's own output
        # mono throughout). The player's channels are linked once it exists.
        rec_in = [f"{RECORDER}:input_{c}" for c in rv.CHANNELS[:4]]
        procs.start(["pw-record", "--channels", "4", "--channel-map", ",".join(rv.CHANNELS[:4]),
                     "--format", "f32", "-P",
                     f"{{ node.name = {RECORDER} node.autoconnect = false {rv.NOSTATE} }}", rec_path])
        pv.wait_for_ports(rec_in)
        ok = procs.link(f"{SINK}:monitor_FL", rec_in[2]) and procs.link(f"{SINK}:monitor_FR", rec_in[3])
        t_rec = time.monotonic()   # the timeline's origin: as before, just after the recorder is linked
        rv.player(procs, PLAYER, sig_path)   # M19 port: the default output = SINK
        ok = procs.link(f"{PLAYER}:output_FL", rec_in[0]) and procs.link(f"{PLAYER}:output_FR", rec_in[1]) and ok

        def mark(name, extra=None):
            marks[name] = (time.monotonic() - t_rec, extra or {})

        st = {}
        for _ in range(60):
            st = routing_status()
            if st.get("control_socket") and st.get("latency_samples") is not None:
                break
            time.sleep(0.25)
        ctl.sock = st.get("control_socket")
        es = ctl.status()
        check(ok and ctl.sock and st.get("streams_into_ciayn"), f"signal through CiAYN; control socket {ctl.sock}")
        check(es.get("preset_source") == "custom" and es.get("preset_id") == p1
              and es.get("startup", {}).get("loaded") == "custom:" + p1 and not es.get("startup", {}).get("error"),
              f"engine started with P1: preset {es.get('preset')!r} source {es.get('preset_source')} "
              f"startup {es.get('startup')}")
        mark("p1", {"latency": es.get("latency_samples")})
        time.sleep(5)

        print("\n== 2. Live custom load (P2)")
        rc, out = ctl.run("--wait", "preset", "custom:" + p2)
        mark("p2", {"latency": ctl.status().get("latency_samples")})
        es = ctl.status()
        check(rc == 0 and es.get("preset_id") == p2 and es.get("reconfigure", {}).get("count", 0) == 0
              and main_pid() == pid0, f"P2 applied live without reconfiguration, same process: {out.strip()}")
        time.sleep(5)

        print("\n== 3. Preset that needs a reconfiguration (P3)")
        rc_no, out_no = ctl.run("preset", "custom:" + p3)
        check(rc_no != 0 and "reconfigur" in out_no, f"refused without --allow-reconfigure: {out_no.strip()}")
        rc, out = ctl.run("--wait", "--allow-reconfigure", "preset", "custom:" + p3)
        time.sleep(0.5)
        es = ctl.status()
        mark("p3", {"latency": es.get("latency_samples")})
        check(rc == 0 and es.get("preset_id") == p3 and main_pid() == pid0,
              f"P3 applied with one reconfiguration, same process: {out.strip()}")
        time.sleep(5)

        print("\n== 4. Edit and save-as")
        rc1, _ = ctl.run("--wait", "set", "limiter.ceiling_db=-7")
        rc2, out = ctl.run("save-as", "P4 saved")
        es = ctl.status()
        _, listing = presets.run("show", "P4 saved")
        check(rc1 == 0 and rc2 == 0 and es.get("preset") == "P4 saved" and es.get("preset_source") == "custom"
              and not es.get("preset_modified")
              and listing.get("parameters", {}).get("limiter.ceiling_db") == -7
              and listing.get("parameters", {}).get("limiter.lookahead_ms") == 2,
              f"saved and adopted: {out.strip()}; file ceiling {listing.get('parameters', {}).get('limiter.ceiling_db')}")

        print("\n== 5. Crash restart runs the startup preset")
        rc, out = ctl.run("--wait", "--allow-reconfigure", "preset", "custom:" + p1)
        check(rc == 0 and ctl.status().get("preset_id") == p1, f"P1 loaded again: {out.strip()}")
        time.sleep(1)
        mark("kill1")
        RIG.kill_engine("KILL")   # M19 port: the private engine unit
        pid1 = None
        for _ in range(80):
            pid1 = main_pid()
            if pid1 and pid1 != pid0 and ctl.status().get("state") == "processing":
                break
            time.sleep(0.25)
        es = ctl.status()
        mark("crash", {"latency": es.get("latency_samples")})
        check(pid1 not in (None, pid0) and es.get("preset_id") == p1
              and es.get("startup", {}).get("loaded") == "custom:" + p1,
              f"restarted by systemd: MainPID {pid0} -> {pid1}, preset {es.get('preset')!r}, "
              f"startup {es.get('startup')}")
        time.sleep(5)

        print("\n== 5b. Delete the active startup preset during playback")
        ceiling_before = ctl.get("limiter.ceiling_db")
        issued = es.get("tickets", {}).get("issued")
        rc, out = ctl.run("delete", p1, "--startup-replacement", "neutral")
        mark("delete")
        es = ctl.status()
        _, su = presets.run("startup", "get")
        check(rc == 0 and es.get("preset_source") == "unsaved"
              and (es.get("detached_from") or {}).get("id") == p1 and es.get("preset_modified")
              and ctl.get("limiter.ceiling_db") == ceiling_before and es.get("tickets", {}).get("issued") == issued
              and main_pid() == pid1 and not os.path.exists(os.path.join(pdir, p1 + ".json"))
              and su.get("startup", su.get("preset")) in ("neutral", None) and "neutral" in json.dumps(su),
              f"deleted, engine unsaved (was {(es.get('detached_from') or {}).get('name')!r}), values and "
              f"process unchanged, startup {su}: {out.strip()}")
        time.sleep(5)
        mark("kill2")
        RIG.kill_engine("KILL")   # M19 port: the private engine unit
        pid2 = None
        for _ in range(80):
            pid2 = main_pid()
            if pid2 and pid2 != pid1 and ctl.status().get("state") == "processing":
                break
            time.sleep(0.25)
        es = ctl.status()
        mark("neutral")
        check(pid2 not in (None, pid1) and es.get("preset") == "neutral" and es.get("startup", {}).get("loaded") == "neutral"
              and not es.get("startup", {}).get("error"),
              f"restarted with Neutral: MainPID {pid1} -> {pid2}, startup {es.get('startup')}")
        time.sleep(5)

        print("\n== 6. Corrupt startup preset")
        p5 = presets.make("P5 broken", "demo", {})
        presets.run("startup", "set", "custom:" + p5)
        with open(os.path.join(pdir, p5 + ".json"), "w") as f:
            f.write("{ corrupt")
        mark("restart")
        rc, out = RIG.restart(None, pdir)   # M19 port: was restart --target-sink SINK (default startup)
        for _ in range(80):
            es = ctl.status()
            if es.get("state") == "processing":
                break
            time.sleep(0.25)
        mark("corrupt")
        stp = es.get("startup", {})
        check(rc == 0 and es.get("preset") == "neutral" and stp.get("loaded") == "neutral" and stp.get("error"),
              f"fell back to neutral: startup {stp}")
        time.sleep(5)
        top_after = rv.top_rows()
        procs.cleanup()

        print("\n== Measurements")
        rec = pv.read_wav_f32(rec_path)
        inp, outp = rec[:, :2].astype(np.float64), rec[:, 2:4].astype(np.float64)

        def window(name, start=1.2, length=3.0):
            s = int((marks[name][0] + start) * RATE)
            return slice(s, min(len(outp), s + int(length * RATE)))

        def lag_at(name):
            w = window(name)
            lag, _ = pv.find_lag(inp[w, 0], outp[w.start:w.stop + 8192, 0], max_lag=8192)
            return lag

        # 1. From the first non-silent output block (10 ms).
        blk = 480
        first = int(np.argmax(np.max(np.abs(outp), axis=1) > 1e-4))
        head = outp[first:first + int(0.3 * RATE)]
        rho = float(np.corrcoef(head[:, 0], head[:, 1])[0, 1])
        check(db(np.max(np.abs(head))) <= -10.0 + 0.01 and rho > 0.999,
              f"first non-silent output (t={first / RATE:.3f} s): peak {db(np.max(np.abs(head))):.2f} dBFS, "
              f"L/R correlation {rho:.5f} -- P1 from the first block")
        nb = len(inp) // blk
        env = np.max(np.abs(inp[:nb * blk]).reshape(nb, blk, 2), axis=(1, 2))
        quiet_b = (env > 0.02) & (env < 0.15)
        quiet_b &= np.roll(quiet_b, 1) & np.roll(quiet_b, -1)
        active_b = env > 0.01
        active_b &= np.roll(active_b, 1) & np.roll(active_b, -1)

        def mask(blocks, w, lag=0):
            idx = np.clip((np.arange(w.start, w.stop) - lag) // blk, 0, nb - 1)
            return blocks[idx]

        def eq1k(name, mono=False):
            # At width 0 the output is the mid signal: compare it with the
            # input mid, not one channel (the other channel's independent
            # noise would make the band ratio meaningless).
            ref = inp.mean(axis=1) if mono else inp[:, 0]
            w = window(name)
            lag, _ = pv.find_lag(ref[w], outp[w.start:w.stop + 8192, 0], max_lag=8192)
            q = mask(quiet_b, w)
            i, o = ref[w], outp[w.start + lag:w.stop + lag, 0]
            return band_gain_db(np.where(q, i, 0), np.where(q, o, 0), 1000) - \
                band_gain_db(np.where(q, i, 0), np.where(q, o, 0), 125)

        def peak(name):
            return db(np.max(np.abs(outp[window(name)])))

        def corr(name):
            seg = outp[window(name)]
            return float(np.corrcoef(seg[:, 0], seg[:, 1])[0, 1])

        def zero_runs(t0, t1, lag):
            s0, s1 = int(t0 * RATE), min(len(outp) - 64, int(t1 * RATE))
            w = slice(s0, s1)
            burst = mask(active_b, w, lag)
            zero = np.all(outp[w] == 0.0, axis=1)
            bad, s = [], 0
            while s < len(zero) - 64:
                if burst[s] and zero[s:s + 64].all():
                    bad.append(round((s0 + s) / RATE, 3))
                    s += 64
                else:
                    s += 1
            return bad

        g = eq1k("p1", mono=True)
        check(peak("p1") <= -9.99 and corr("p1") > 0.999 and abs(g - 6) <= 0.3,
              f"P1: peak {peak('p1'):.2f} dBFS, correlation {corr('p1'):.5f}, 1 kHz {g:+.2f} dB")
        g = eq1k("p2")
        check(-6.5 < peak("p2") <= -5.99 and corr("p2") < 0.5 and abs(g) <= 0.3,
              f"P2: peak {peak('p2'):.2f} dBFS, correlation {corr('p2'):.3f}, 1 kHz {g:+.2f} dB")
        bad = zero_runs(marks["p2"][0] - 3, marks["p2"][0] + 3, lag_at("p1"))
        check(not bad, f"P2 live load: no zero run >= 64 samples in the signal ({bad[:5]})")
        d0, d1 = lag_at("p2"), lag_at("p3")
        l0, l1 = marks["p2"][1].get("latency"), marks["p3"][1].get("latency")
        check(l0 is not None and l1 is not None and d1 - d0 == l1 - l0,
              f"P3: output delay {d0} -> {d1} ({d1 - d0:+d}), reported latency {l0} -> {l1}")
        g = eq1k("crash", mono=True)
        check(peak("crash") <= -9.99 and corr("crash") > 0.999 and abs(g - 6) <= 0.3,
              f"after the crash restart, P1 measured: peak {peak('crash'):.2f} dBFS, correlation "
              f"{corr('crash'):.5f}, 1 kHz {g:+.2f} dB")
        bad = zero_runs(marks["delete"][0] - 2, marks["delete"][0] + 4, lag_at("crash"))
        w0 = slice(int((marks["delete"][0] - 3) * RATE), int((marks["delete"][0] - 0.2) * RATE))
        w1 = slice(int((marks["delete"][0] + 0.5) * RATE), int((marks["delete"][0] + 3.5) * RATE))
        pk0, pk1 = db(np.max(np.abs(outp[w0]))), db(np.max(np.abs(outp[w1])))
        r1 = float(np.corrcoef(outp[w1, 0], outp[w1, 1])[0, 1])
        check(not bad and pk0 <= -9.99 and pk1 <= -9.99 and r1 > 0.999,
              f"delete during playback: no gap ({bad[:5]}), peak {pk0:.2f} -> {pk1:.2f} dBFS, correlation {r1:.5f}")
        check(peak("neutral") > -6 and corr("neutral") < 0.5,
              f"restart after the delete runs Neutral: peak {peak('neutral'):.2f} dBFS, correlation "
              f"{corr('neutral'):.3f}")
        w = window("corrupt")
        check(np.max(np.abs(outp[w])) > 0.01, f"corrupt startup preset: audio flows (peak {peak('corrupt'):.2f} dBFS)")
        errs = [int(r[8]) for r in top_after if r[-1] in CIAYN_NODES and r[8].isdigit()]
        for r in top_after:
            print("    pw-top: " + " ".join(r))
        check(errs and max(errs) == 0, f"pw-top: 0 xruns/errors on CiAYN's nodes ({errs})")
        check(routing_status().get("default_sink") == default_before, "default output unchanged while testing")

        # M19 additions (fail-closed): the old routing played the stream
        # DIRECTLY while the engine was down; now it must stay in the gate.
        t_off = time.monotonic()
        direct = measure_rig.direct_links(mon, PLAYER, allowed=(RECORDER,), t_from=t_on, t_to=t_off)
        into_gate = measure_rig.gate_links(mon, PLAYER)
        check(not direct and into_gate, "M19 fail-closed: while routing was on (two engine kills, a restart, "
              f"preset loads) the player was never linked to anything but CiAYN's gate ({direct[:4]}; "
              f"{len(into_gate)} links into the gate seen by the monitor)")
        k0 = int(marks["kill1"][0] * RATE)
        k1 = int((marks["crash"][0] + 1.2) * RATE)
        blocks = [outp[s:s + blk] for s in range(k0, min(k1, len(outp)) - blk, blk)]
        audible = [b for b in blocks if np.max(np.abs(b)) > 1e-4]
        not_p1 = [i for i, b in enumerate(audible)
                  if db(np.max(np.abs(b))) > -9.99 or np.max(np.abs(b[:, 0] - b[:, 1])) > 1e-6]
        check(not not_p1, f"M19 fail-closed: from the first kill until P1 runs again, every audible block is "
              f"P1-processed (mono, <= -9.99 dBFS): {len(audible)} audible of {len(blocks)} blocks, "
              f"{len(not_p1)} not P1")
    finally:
        procs.cleanup()
        if unit_state() in ("active", "activating"):
            RIG.cli("disable")
        print("\n== 7. Cleanup")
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
    check(tree_state(USER_CONFIG) == user_before, "the user's ~/.config/CiAYN was not touched")
    check(not problems, "real session unchanged (wireplumber/pipewire services, default output, "
          f"~/.config/CiAYN, ~/.config/wireplumber, ~/.local/state/wireplumber); no test units left {problems}")
    if FAILURES:
        print(f"\n{len(FAILURES)} check(s) failed.")
        return 1
    print("\nAll live preset checks passed.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
