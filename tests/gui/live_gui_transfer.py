#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Live preset transfer test (Milestone 18): the real GUI on the real engine.
Manual, not CTest.

Usage: live_gui_transfer.py <ciayn-audio-gui> <ciayn-audio> <ciayn-presets> <work dir>
Needs numpy (signal analysis).

M19 follow-up: runs on a PRIVATE PipeWire + WirePlumber
(tests/live/measure_rig.py: ciayn-test-<id> user units, private HOME / XDG)
whose default output is the test sink ciayn-test-gui-transfer, with a
TEMPORARY preset directory under <work dir> (the user's ~/.config/CiAYN is
never read or written - checked), and the real tools/ciayn-routing
(--test-units / --test-runtime; the GUI passes them on every helper call);
the engine runs `--preset startup --preset-dir <tmp>`. The real session is
never touched (checked). Every original M18 check and threshold is kept;
changes are marked "M19 port". Added for M19 (fail-closed): no unprocessed
block at all during the restart (M18 played the stream unprocessed until
the new engine took over), and the player never linked around the gate.

  0. P1 transfer (ceiling -10 dB, width 0, EQ +6 dB at 1 kHz) is created with
     ciayn-presets and set as startup; an empty library is backed up to
     <work>/empty.ciayn-backup; routing is enabled; a test signal plays.
  1. `ciayn-audio-gui --self-test-live-transfer` exports P1, deletes it
     (active and startup, replacement Neutral), imports it through the
     preview, sets it as startup and loads it live. Measured: peak <= -10.00
     dBFS, L/R correlation > 0.999, 1 kHz +6 +- 0.3 dB (mid reference).
  2. It backs up the library, replace-restores the empty backup (P1 removed
     while active: the engine detaches it, the sound is unchanged), then the
     full backup: P1 is back with the same id and startup, exact; it loads
     P1 again (measured as in 1).
  3. While P1 is active this script runs `ciayn-presets update` on P1
     (ceiling -12 dB): the engine reports unsaved / replaced within 2 s by
     itself (ciayn-ctl status), the GUI shows it, the audio is unchanged.
  4. The GUI loads the updated P1: peak <= -12 dBFS, correlation, 1 kHz.
  5. `ciayn-routing restart`: the new engine runs the startup preset (the
     updated P1) from its first output: every block from the restart on has
     peak <= -12 dBFS and correlation > 0.999.
  6. No zero run >= 64 samples in the signal during the GUI phase; the same
     engine process until the explicit restart; pw-top 0 xruns; the default
     output unchanged; nothing left behind; ~/.config/CiAYN untouched.
"""


import importlib.machinery
import importlib.util
import json
import os
import re
import signal
import stat
import subprocess
import sys
import time

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
SINK = "ciayn-test-gui-transfer"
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
PLAYER, RECORDER = "ciayn-gui-xfer-play", "ciayn-gui-xfer-rec"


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
                           capture_output=True, text=True, timeout=30)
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

    def change(self, pid, changes):
        _, shown = self.run("show", pid)
        values = dict(shown["parameters"])
        values.update(changes)
        return self.run("update", pid, "--revision", str(shown["revision"]), "--values", "-",
                        stdin=json.dumps(values))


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


def main():
    if len(sys.argv) != 5:
        print(__doc__)
        return 2
    gui, binary, tool, work = (os.path.abspath(a) for a in sys.argv[1:])
    os.makedirs(work, exist_ok=True)
    os.chmod(work, stat.S_IRWXU)
    signal.signal(signal.SIGTERM, rv._terminate)
    signal.signal(signal.SIGHUP, rv._terminate)
    global RIG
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
    p1 = presets.make("P1 transfer", "neutral", {"limiter.ceiling_db": -10, "surround.width": 0,
                                                 "equalizer.bands": eq6})
    rc, _ = presets.run("startup", "set", "custom:" + p1)
    check(rc == 0, f"temporary preset directory {pdir}: P1 {p1} set as startup")
    xfer = os.path.join(work, "transfer")
    os.makedirs(xfer, mode=0o700, exist_ok=True)
    empty_dir = os.path.join(work, "empty", "presets")
    os.makedirs(empty_dir, mode=0o700)
    rc, out = Presets(tool, empty_dir).run("backup", "--output", os.path.join(xfer, "empty.ciayn-backup"))
    check(rc == 0, f"empty library backed up ({out.get('entries', out)})")

    guardian = rv.Guardian(RIG.guardian_cmds())
    procs = rv.Procs()
    marks = {}
    mon = measure_rig.link_monitor(RIG)
    t_on = None
    problems = ["not closed"]
    try:
        print("\n== 0. Routing with the startup preset, test signal")
        t_on = time.monotonic()
        rc, out = RIG.enable("startup", pdir)   # M19 port: was enable --target-sink SINK (default startup)
        g, t = rv.wait_for(lambda g: g.id("ciayn-audio-sink") is not None, 8)
        pid0 = main_pid()
        check(rc == 0 and t is not None and pid0 is not None, f"routing enabled (MainPID {pid0})")
        sig_path = os.path.join(work, "signal.wav")
        x = np.zeros((int(240 * RATE), 2))
        tt = np.arange(len(x)) / RATE
        ph = np.mod(tt, PERIOD)
        rng = np.random.default_rng(18)
        loud, quiet = ph < 0.3, (ph >= 0.6) & (ph < 0.9)
        x[loud] = rng.uniform(-0.7, 0.7, size=(int(loud.sum()), 2))
        x[quiet] = rng.uniform(-0.1, 0.1, size=(int(quiet.sum()), 2))
        pv.write_wav_f32(sig_path, x.astype(np.float32), RATE)
        rec_path = os.path.join(work, "rec.wav")
        rv.player(procs, "ciayn-gui-xfer-play", sig_path)   # M19 port: the default output = SINK
        ok = rv.recorder(procs, "ciayn-gui-xfer-rec", rec_path,
                         ["ciayn-gui-xfer-play:output_FL", "ciayn-gui-xfer-play:output_FR",
                          f"{SINK}:monitor_FL", f"{SINK}:monitor_FR"])
        t_rec = time.monotonic()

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
        check(ok and ctl.sock and st.get("streams_into_ciayn") and es.get("preset_id") == p1,
              f"signal through CiAYN; engine runs P1 from startup ({es.get('preset')!r}); socket {ctl.sock}")

        print("\n== 1-4. Export / import / backup / restore through the GUI")
        # M19 port: helper calls drive the private stack (was CIAYN_GUI_TEST_TARGET_SINK).
        env = RIG.gui_env(True, {"CIAYN_LIVE_HOLD_MS": "4000", "CIAYN_LIVE_TRANSFER_DIR": xfer})
        cmd = [gui, "--self-test-live-transfer", "--helper", HELPER, "--binary", binary,
               "--preset-dir", pdir, "--settings", os.path.join(work, "gui.ini")]
        p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=env,
                             preexec_fn=rv.child_setup())
        instances = set()
        detect = None
        for line in p.stdout:
            line = line.rstrip()
            print("    " + line, flush=True)
            m = re.match(r"\[live-transfer\] state (\S+)(.*)", line)
            if not m:
                continue
            mark(m.group(1), {"line": m.group(2)})
            mi = re.search(r"instance=(\w+)", line)
            if mi:
                instances.add(mi.group(1))
            if m.group(1) == "await-update":
                # 3. Update P1 with the CLI while it is active.
                t0 = time.monotonic()
                rc, upd = presets.change(p1, {"limiter.ceiling_db": -12})
                mark("cli-update")
                for _ in range(100):
                    es = ctl.status()
                    if es.get("preset_source") == "unsaved" and \
                            (es.get("detached_from") or {}).get("reason") == "replaced":
                        detect = time.monotonic() - t0
                        break
                    time.sleep(0.05)
                check(rc == 0 and detect is not None and detect <= 2.0 and es.get("preset_modified"),
                      f"ciayn-presets update P1 (revision {upd.get('revision')}): the engine reports unsaved / "
                      f"replaced by itself after {detect if detect is None else round(detect, 2)} s "
                      f"(detached_from {es.get('detached_from')})")
        rc = p.wait(timeout=60)
        check(rc == 0, f"GUI live-transfer self-test passed (exit {rc}); states: {list(marks)}")
        pid_gui_end = main_pid()
        time.sleep(1.0)

        print("\n== 5. Restart: the engine starts with the (updated) startup preset")
        mark("restart")
        rc, out = RIG.restart(None, pdir)   # M19 port: was restart --target-sink SINK (default startup)
        pid2 = None
        for _ in range(80):
            pid2 = main_pid()
            es = ctl.status() if pid2 and pid2 != pid0 else {}
            if es.get("state") == "processing":
                break
            time.sleep(0.25)
        ctl.sock = routing_status().get("control_socket") or ctl.sock
        es = ctl.status()
        mark("restarted")
        check(rc == 0 and pid2 not in (None, pid0) and es.get("preset_id") == p1
              and es.get("startup", {}).get("loaded") == "custom:" + p1 and not es.get("startup", {}).get("error"),
              f"restarted: MainPID {pid0} -> {pid2}, preset {es.get('preset')!r}, startup {es.get('startup')}")
        time.sleep(6)
        top_after = rv.top_rows()
        procs.cleanup()

        print("\n== Measurements")
        rec = pv.read_wav_f32(rec_path)
        inp, outp = rec[:, :2].astype(np.float64), rec[:, 2:4].astype(np.float64)

        def window(name, start=1.2, length=2.4):
            s = int((marks[name][0] + start) * RATE)
            return slice(s, min(len(outp), s + int(length * RATE)))

        blk = 480
        nb = len(inp) // blk
        env_in = np.max(np.abs(inp[:nb * blk]).reshape(nb, blk, 2), axis=(1, 2))
        quiet_b = (env_in > 0.02) & (env_in < 0.15)
        quiet_b &= np.roll(quiet_b, 1) & np.roll(quiet_b, -1)
        active_b = env_in > 0.01
        active_b &= np.roll(active_b, 1) & np.roll(active_b, -1)

        def mask(blocks, w, lag=0):
            idx = np.clip((np.arange(w.start, w.stop) - lag) // blk, 0, nb - 1)
            return blocks[idx]

        def lag_of(name):
            w = window(name)
            lag, _ = pv.find_lag(inp[w].mean(axis=1), outp[w.start:w.stop + 8192, 0], max_lag=8192)
            return lag

        def eq1k(name):
            # Width 0: the output is the mid signal; compare with the input mid.
            ref = inp.mean(axis=1)
            w = window(name)
            lag = lag_of(name)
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

        for name, ceiling in (("ready", -10), ("imported", -10), ("restored", -10), ("updated", -12)):
            if name not in marks:
                check(False, f"state {name} missing")
                continue
            g = eq1k(name)
            check(peak(name) <= ceiling + 0.0 and corr(name) > 0.999 and abs(g - 6) <= 0.3,
                  f"{name}: peak {peak(name):.2f} dBFS (<= {ceiling}), correlation {corr(name):.5f}, "
                  f"1 kHz {g:+.2f} dB")
        for name in ("deleted", "emptied", "replaced"):
            if name in marks:
                check(peak(name) <= -10.0 and corr(name) > 0.999,
                      f"{name}: sound unchanged (peak {peak(name):.2f} dBFS, correlation {corr(name):.5f}); "
                      f"{marks[name][1].get('line', '').strip()}")
        if "ready" in marks and "updated" in marks:
            bad = zero_runs(marks["ready"][0], marks["updated"][0] + 4, lag_of("ready"))
            check(not bad, f"GUI phase (export ... load updated): no zero run >= 64 samples in the signal "
                           f"({bad[:5]})")
        check(pid_gui_end == pid0 and len(instances) == 1,
              f"no restart during the GUI phase: MainPID {pid0} -> {pid_gui_end}, instances {sorted(instances)}")

        # 5. While the engine restarts, the stream plays into the test sink
        # unprocessed (the routing's bypass: stereo, uncorrelated). From the
        # new engine's first output block on, every block must be the
        # updated P1 (mono, <= -12 dBFS). An engine started with Neutral
        # would never produce a mono block.
        s0 = int(marks["restart"][0] * RATE)
        s1 = min(len(outp), int((marks["restarted"][0] + 5) * RATE))
        nblk = (s1 - s0) // blk
        blocks = outp[s0:s0 + nblk * blk].reshape(nblk, blk, 2)
        energetic = np.max(np.abs(blocks), axis=(1, 2)) > 0.01
        mono = np.array([energetic[i] and np.corrcoef(b[:, 0], b[:, 1])[0, 1] > 0.999 for i, b in enumerate(blocks)])
        stereo = energetic & ~mono
        last_bypass = int(np.nonzero(stereo)[0][-1]) if stereo.any() else -1
        after = slice(last_bypass + 1, nblk)
        engine_blocks = energetic[after]
        first_engine = (s0 + (last_bypass + 1 + int(np.argmax(engine_blocks))) * blk) / RATE if engine_blocks.any() else None
        tail = blocks[after][engine_blocks]
        tail_peak = db(np.max(np.abs(tail))) if len(tail) else 0.0
        restarted_at = marks["restarted"][0]
        check(first_engine is not None and first_engine <= restarted_at + 1.0 and tail_peak <= -12.0
              and bool(np.all(mono[after][engine_blocks])),
              f"restart: bypass until t={(s0 + (last_bypass + 1) * blk) / RATE:.3f} s, new engine output from "
              f"t={'none' if first_engine is None else f'{first_engine:.3f}'} s (status processing at "
              f"{restarted_at:.3f} s); from its first block on: "
              f"{int(engine_blocks.sum())} blocks, all mono, peak {tail_peak:.2f} dBFS (<= -12)")
        errs = [int(r[8]) for r in top_after if r[-1] in CIAYN_NODES and r[8].isdigit()]
        for r in top_after:
            print("    pw-top: " + " ".join(r))
        check(errs and max(errs) == 0, f"pw-top: 0 xruns/errors on CiAYN's nodes ({errs})")
        check(routing_status().get("default_sink") == default_before, "default output unchanged while testing")

        # M19 additions (fail-closed). The M18 routing played the stream
        # unprocessed while the engine restarted (the check above still
        # allows that prefix); now no unprocessed (stereo) block may appear
        # anywhere in the restart span, and the player is never linked
        # around the gate while routing is on.
        check(not stereo.any(), f"M19 fail-closed: no unprocessed block during the restart "
              f"({int(stereo.sum())} stereo of {int(energetic.sum())} energetic blocks)")
        direct = measure_rig.direct_links(mon, PLAYER, allowed=(RECORDER,), t_from=t_on, t_to=time.monotonic())
        into_gate = measure_rig.gate_links(mon, PLAYER)
        check(not direct and into_gate, "M19 fail-closed: while routing was on (GUI phase, CLI update, restart) "
              f"the player was never linked to anything but CiAYN's gate ({direct[:4]}; {len(into_gate)} links "
              f"into the gate seen by the monitor)")
    finally:
        procs.cleanup()
        if unit_state() in ("active", "activating"):
            RIG.cli("disable")
        print("\n== 6. Cleanup")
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
    print("\nAll live transfer checks passed.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
