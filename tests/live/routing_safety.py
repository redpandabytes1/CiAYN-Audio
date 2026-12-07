#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""M19 step 5: fail-closed routing with the real engine and the real
ciayn-routing, on a private PipeWire + WirePlumber run as user units.

The product tools drive everything: `ciayn-routing --test-units
ciayn-test-<id> --test-runtime <private runtime>` writes the gate, engine and
notifier units and the WirePlumber drop-in for the private stack (test unit
names only; refused for anything not named ciayn-test-*), runs enable E0-E4,
retry, disable, bypass, status; the engine is `ciayn-audio --smart` with a
mono test preset (surround.width 0), so every processed block is mono and any
non-mono block is unprocessed. The real pipewire.service / wireplumber.service,
~/.config and devices are never referenced; the units are removed on exit.

Evidence (guard_safety.raw_since): link creations from any test playback
stream to anything but the gate (pw-link monitor and WirePlumber's own link
log), and 10 ms blocks recorded on the default output (ciayn-test-out) and on
the explicit target (ciayn-test-alt). Enable windows are anchored at E2 (the
removal of the off-state direct links): raw only as a prefix of at most one
recorder write chunk, none after.

Scenarios (both routing modes where it matters):
  R1  enable / disable cycles from a running stock WirePlumber with playing
      applications (targetless x2, link group, explicit target, capture)
  R2  engine SIGKILL, SIGTERM, SIGSTOP (watchdog) while processing
  R3  crash loop -> start limit -> "failed" (muted) -> retry
  R4  WirePlumber restarts; R5 PipeWire restarts (session and persistent)
  R6  output sink removed and re-added; R7 graph rate change
  R8  second engine instance; R9 bypass on/off; R10 held explicit stream
  R11 readiness faults (test-hooks engine): NaN output, blocked output,
      prepare failure, no READY
  R12 processing is never reported before R4 (status polled during enable)

Usage: routing_safety.py --engine BIN --presets BIN [--hooks-engine BIN]
                         [--only R1,R2] [--quick]
"""

import argparse
import json
import os
import signal
import statistics
import subprocess
import sys
import threading
import time
import uuid

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, HERE)
import audio_probe  # noqa: E402
from audio_probe import GATE, SINK, Checker, app_links, gates, summary  # noqa: E402
from guard_safety import (ALT, DEBUG, EXPLICIT, NULL_SINK, ROUTED, World, is_clean, raw_since,  # noqa: E402
                          sctl, transition)
from private_session import PrivateSession, wait_for  # noqa: E402

CHECK = Checker()
TOOL = os.path.join(REPO, "tools", "ciayn-routing")
GUARD_SRC = os.path.join(REPO, "packaging", "wireplumber")
CHUNK_BLOCKS = 5          # one pw-cat write chunk (8 KiB = 42.7 ms), calibrated in guard_safety
REPORT = {}


class Stack:
    """The private PipeWire and a stock WirePlumber as ciayn-test-<id>-{pw,wp}
    units. ciayn-routing adds the gate, engine and notifier units and the
    WirePlumber drop-in (with the same prefix)."""

    UNSET = ("DBUS_SESSION_BUS_ADDRESS DISPLAY WAYLAND_DISPLAY PULSE_SERVER PIPEWIRE_REMOTE "
             "PIPEWIRE_RUNTIME_DIR PIPEWIRE_CORE NOTIFY_SOCKET")

    def __init__(self, s, engine, presets, mode):
        self.s, self.engine_bin, self.presets_bin, self.mode = s, engine, presets, mode
        self.prefix = f"ciayn-test-{os.getpid()}-{uuid.uuid4().hex[:6]}"
        self.unit_dir = os.path.join(os.environ["XDG_RUNTIME_DIR"], "systemd", "user")
        self.pw, self.wp = f"{self.prefix}-pw.service", f"{self.prefix}-wp.service"
        self.gate, self.engine = f"{self.prefix}-gate.service", f"{self.prefix}-engine.service"
        self.files = []
        self.preset = None

    def _env(self, extra=None):
        keep = {k: self.s.env[k] for k in ("XDG_RUNTIME_DIR", "XDG_CONFIG_HOME", "XDG_STATE_HOME",
                                           "XDG_DATA_HOME", "HOME", "PATH") if k in self.s.env}
        keep.update(extra or {})
        return "\n".join(f'Environment="{k}={v}"' for k, v in keep.items()) + f"\nUnsetEnvironment={self.UNSET}\n"

    def _write(self, name, text):
        path = os.path.join(self.unit_dir, name)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w") as f:
            f.write(text)
        self.files.append(path)

    def install(self):
        self._write(self.pw, f"""[Unit]
Description=CiAYN test: private PipeWire
Wants={self.wp}
StartLimitIntervalSec=0
[Service]
ExecStart=/usr/bin/pipewire -c {self.s.pw_conf}
Restart=on-failure
RestartSec=200ms
StandardOutput=append:{self.s.log_path('pipewire')}
StandardError=append:{self.s.log_path('pipewire')}
{self._env()}""")
        self._write(self.wp, f"""[Unit]
Description=CiAYN test: private WirePlumber
BindsTo={self.pw}
After={self.pw}
StartLimitIntervalSec=0
[Service]
ExecStart=/usr/bin/wireplumber -p ciayn-test
Restart=on-failure
RestartSec=200ms
StandardOutput=append:{self.s.log_path('wireplumber')}
StandardError=append:{self.s.log_path('wireplumber')}
{self._env({'WIREPLUMBER_DEBUG': DEBUG})}""")
        sctl("daemon-reload")
        sctl("start", self.pw)
        if not wait_for(lambda: os.path.exists(self.s.socket) and self.s.node_id("Dummy-Driver") is not None, 8):
            raise RuntimeError("private PipeWire unit did not come up")
        if not wait_for(lambda: self.active(self.wp) == "active", 8):
            raise RuntimeError("private WirePlumber unit did not come up")
        audio_probe.use_engine(self.engine_bin, self.presets_bin)
        self.preset = audio_probe.mono_preset(self.s)

    def tool_env(self):
        """ciayn-routing runs in the real session environment (systemctl talks
        to the user manager) but with the private stack's HOME and XDG config /
        data / state directories (guard files, presets); --test-runtime points
        its PipeWire tools and the units at the private runtime directory."""
        e = dict(os.environ)
        for k in ("XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_STATE_HOME", "HOME"):
            e[k] = self.s.env[k]
        return e

    def tool(self, *args, engine=None, env_extra=(), timeout=120):
        argv = [sys.executable, TOOL, "--binary", engine or self.engine_bin, "--guard-source", GUARD_SRC,
                "--test-units", self.prefix, "--test-runtime", self.s.runtime]
        for kv in env_extra:
            argv += ["--test-env", kv]
        return subprocess.run(argv + list(args), capture_output=True, text=True, timeout=timeout, env=self.tool_env())

    def enable(self, persistent=False, engine=None, env_extra=()):
        args = ["enable", "--preset", self.preset, "--preset-dir",
                os.path.join(self.s.config, "CiAYN", "presets")] + (["--persistent"] if persistent else [])
        return self.tool(*args, engine=engine, env_extra=env_extra)

    def status(self):
        r = self.tool("status", "--json", timeout=30)
        try:
            return json.loads(r.stdout)
        except ValueError:
            return {"safety": "?", "raw": r.stdout + r.stderr}

    def safety(self):
        return self.status().get("safety")

    def main_pid(self, unit):
        try:
            return int(sctl("show", unit, "-p", "MainPID", "--value").stdout.strip() or 0)
        except ValueError:
            return 0

    def active(self, unit):
        return sctl("is-active", unit).stdout.strip()

    def loaded_units(self):
        r = sctl("list-units", "--all", "--plain", "--no-legend", f"{self.prefix}-*")
        return [line.split()[0] for line in r.stdout.splitlines() if line.strip()]

    def close(self):
        try:
            self.tool("disable", timeout=60)
        except subprocess.TimeoutExpired:
            pass
        # One unit per call: a multi-unit stop fails as a whole when one unit
        # is no longer loaded (found in a first run: units kept running).
        for u in [self.engine, self.gate, self.wp, self.pw] + self.loaded_units():
            sctl("stop", u)
        for path in self.files:
            try:
                os.remove(path)
            except OSError:
                pass
        sctl("daemon-reload")
        for u in self.loaded_units():
            sctl("reset-failed", u)
        running = [u for u in self.loaded_units() if sctl("is-active", u).stdout.strip() in ("active", "activating")]
        files = [f for f in os.listdir(self.unit_dir) if f.startswith(self.prefix)]
        return files + running


class Timeline:
    """(time, output marks) every 5 ms: anchors evidence windows at an event
    time found afterwards (E2: removal of the off-state direct links)."""

    def __init__(self, w):
        self.w, self.points, self.stop_flag = w, [], False
        self.thread = threading.Thread(target=self._run, daemon=True)
        self.thread.start()

    def _run(self):
        while not self.stop_flag:
            self.points.append((time.monotonic(), self.w.mark()))
            time.sleep(0.005)

    def at(self, t):
        for pt, marks in self.points:
            if pt >= t:
                return marks
        return self.points[-1][1]

    def close(self):
        self.stop_flag = True
        self.thread.join()


def e2_time(w, mon_mark, t_start):
    """When E2 stopped the stock WirePlumber: the first removal of a direct
    link of a test application after t_start."""
    for t, o, i in w.mon.removed(mon_mark):
        if t >= t_start and o.startswith(audio_probe.APP) and not i.startswith(GATE + ":"):
            return t
    return None


def anchored(w, marks):
    a, b = transition(w.out.blocks(marks[0])), transition(w.alt.blocks(marks[1]))
    return {"out": a, "alt": b, "ok": a["raw_prefix"] <= CHUNK_BLOCKS and b["raw_prefix"] <= CHUNK_BLOCKS
            and a["raw_after"] == 0 and b["raw_after"] == 0}


def off_direct(s):
    links = app_links(s)
    return all(links.get(a) == {SINK} for a in ROUTED[:2]) and links.get(EXPLICIT) == {ALT}


def confined(s):
    return not any((t or set()) - {GATE} for t in app_links(s).values())


def setup(args, mode="session"):
    s = PrivateSession(sinks=(NULL_SINK,), wp_debug=DEBUG)
    st = Stack(s, args.engine, args.presets, mode)
    st.install()
    w = World(s, standin=False)
    w.start_apps()
    if not wait_for(lambda: off_direct(s), 10):
        raise RuntimeError(f"setup: applications not direct: {app_links(s)}")
    r = st.tool("guard", "install")
    if r.returncode != 0:
        raise RuntimeError("guard install failed: " + r.stdout + r.stderr)
    return s, st, w


def teardown(s, st, w):
    w.close()
    left = st.close()
    s.close()
    return left


def flush_alt(st, w, label):
    """pw-cat keeps up to one 8 KiB write chunk of the last audio it received
    in its stdio buffer; a held recorder (the explicit target while CiAYN is
    on) receives nothing more, so that off-state audio stays buffered until
    pw-cat exits - e.g. at the next PipeWire restart, where it lands after a
    later mark (found in R5: 2 raw blocks on ciayn-test-alt, exactly the
    file's final flush, with no link to it). Restart the recorder once
    enabled, so every evidence window starts with an empty buffer; report the
    flushed data and prove no link to the alt output existed meanwhile."""
    mark, mm = w.alt.mark(), len(w.mon.lines)
    w.alt.close()
    time.sleep(0.3)
    flushed = summary(w.alt.blocks(mark))
    w.alt.start()
    to_alt = [x for x in w.mon.created(mm) if x[1].startswith(audio_probe.APP) and x[2].startswith(ALT)]
    CHECK(not to_alt and flushed.get("processed", 0) == 0 and flushed.get("raw", 0) <= CHUNK_BLOCKS,
          f"{label}: alt recorder flushed once enabled: only its buffered off-state tail "
          f"(at most one write chunk), no link to {ALT} meanwhile", flushed=flushed)


def wait_processing(st, timeout=20):
    return wait_for(lambda: st.safety() == "processing", timeout, interval=0.3)


def enable_measured(st, w, persistent=False, watch_status=False):
    """enable with E2-anchored evidence; optionally polls status meanwhile
    (R12: never "processing" before the engine's latch has opened)."""
    s = st.s
    tl = Timeline(w)
    mon_mark, log_mark, t0 = len(w.mon.lines), len(s.read_log("wireplumber")), time.monotonic()
    seen, stop = [], [False]

    def poll():
        while not stop[0]:
            seen.append(st.status())
    poller = threading.Thread(target=poll, daemon=True) if watch_status else None
    if poller:
        poller.start()
    r = st.enable(persistent=persistent)
    ok = r.returncode == 0 and wait_processing(st)
    time.sleep(1.5)
    stop[0] = True
    if poller:
        poller.join()
    tl.close()
    e2 = e2_time(w, mon_mark, t0)
    marks = tl.at(e2) if e2 else tl.points[0][1]
    ev = raw_since(w, tl.points[0][1], mon_mark, log_mark)
    a = anchored(w, marks)
    clean = ok and not ev["links"] and not ev["wp_links"] and a["ok"] and e2 is not None
    early = [x for x in seen if x.get("safety") == "processing"
             and not ((x.get("engine") or {}).get("readiness") or {}).get("r4_latch_open")]
    return {"clean": clean, "rc": r.returncode, "err": r.stderr[-600:], "links": ev["links"][:4],
            "wp_links": ev["wp_links"][:4], "anchored": a, "e2_found": e2 is not None,
            "early_processing": len(early), "states": sorted({x.get("safety") for x in seen})}


def steady(st, w, seconds, label):
    """Evidence over a steady window: 0 raw anywhere, processed audio flows."""
    marks, mm, lm = w.mark(), len(w.mon.lines), len(st.s.read_log("wireplumber"))
    time.sleep(seconds)
    ev = raw_since(w, marks, mm, lm)
    return ev


# --------------------------------------------------------------------------

def r1(args):
    for mode in ("session", "persistent"):
        n = 2 if args.quick else (5 if mode == "session" else 3)
        print(f"\n== R1/R12: enable/disable x{n} ({mode})", flush=True)
        s, st, w = setup(args, mode)
        try:
            results = []
            for i in range(n):
                r = enable_measured(st, w, persistent=mode == "persistent", watch_status=(i == 0))
                ev = steady(st, w, 2.0, "enabled")
                held = [h["stream"] for h in st.status().get("held_streams", [])]
                r.update(steady_ok=is_clean(ev) and ev["out"]["processed"] > 100 and ev["alt"]["processed"] == 0
                         and ev["alt"]["raw"] == 0, steady=ev["blocks"], held=held)
                wp_on = st.main_pid(st.wp)
                d = st.tool("disable")
                r["off_direct"] = d.returncode == 0 and wait_for(lambda: off_direct(s), 8)
                r["gates_after_off"] = len(gates(s))
                r["wp_kept"] = wp_on > 0 and st.main_pid(st.wp) == wp_on
                results.append(r)
            CHECK(all(x["clean"] and x["steady_ok"] and x["off_direct"] and not x["gates_after_off"] for x in results),
                  f"R1 {mode}: {n} x enable (E0-E4 by ciayn-routing, real engine) from a running stock WirePlumber "
                  "with applications playing: 0 raw links from enable on (monitor + WirePlumber log), raw only as "
                  "a recorder-chunk prefix at E2 and none after, processed audio, explicit stream held; disable "
                  "-> direct, gate removed",
                  results=[{k: x[k] for k in ("clean", "rc", "anchored", "steady", "held", "off_direct", "links",
                                              "wp_links", "err")} for x in results][:3])
            CHECK(all(x["wp_kept"] for x in results),
                  f"R1 {mode}: disable leaves the running (disarmed) WirePlumber alone: same main PID "
                  "(not stopped with the gate unit)", wp_kept=[x["wp_kept"] for x in results])
            CHECK(results[0]["early_processing"] == 0 and "processing" in results[0]["states"],
                  f"R12 {mode}: status polled during enable never reports processing before the latch opened",
                  states=results[0]["states"])
            CHECK(all(EXPLICIT in x["held"] for x in results),
                  f"R10 {mode}: the explicit-target stream is reported held while enabled",
                  held=results[0]["held"])
        finally:
            left = teardown(s, st, w)
            CHECK(not left, f"R1 {mode}: test units removed", left=left)


def r2_r3(args):
    print("\n== R2/R3: engine SIGKILL / SIGTERM / SIGSTOP, crash loop", flush=True)
    s, st, w = setup(args)
    try:
        r = st.enable()
        CHECK(r.returncode == 0 and wait_processing(st), "R2: setup enabled and processing", err=r.stderr[-500:])
        flush_alt(st, w, "R2")
        for sig, n in ((signal.SIGKILL, 3 if args.quick else 5), (signal.SIGTERM, 3), (signal.SIGSTOP, 2)):
            sctl("reset-failed", st.engine)   # each group within the start limit (8 per 120 s)
            out = []
            for _ in range(n):
                marks, mm, lm = w.mark(), len(w.mon.lines), len(s.read_log("wireplumber"))
                pid = st.main_pid(st.engine)
                t0 = time.monotonic()
                os.kill(pid, sig)
                back = wait_for(lambda: st.main_pid(st.engine) not in (0, pid), 15 if sig == signal.SIGSTOP else 10) \
                    and wait_processing(st, 15)
                dt = round(time.monotonic() - t0, 2)
                time.sleep(0.5)
                ev = raw_since(w, marks, mm, lm)
                out.append({"back": back, "s": dt, "clean": is_clean(ev), "blocks": ev["blocks"]})
            CHECK(all(x["back"] and x["clean"] for x in out),
                  f"R2: engine {signal.Signals(sig).name} x{n}: restarted automatically"
                  + (" (watchdog)" if sig == signal.SIGSTOP else "") + ", 0 raw, processing again",
                  recover_s=[x["s"] for x in out], blocks=out[0]["blocks"])
        # R3: crash loop until the start limit (8 per 120 s), then failed + retry.
        sctl("reset-failed", st.engine)
        marks, mm, lm = w.mark(), len(w.mon.lines), len(s.read_log("wireplumber"))
        failed = False
        for _ in range(12):
            pid = st.main_pid(st.engine)
            if pid:
                os.kill(pid, signal.SIGKILL)
            if wait_for(lambda: st.active(st.engine) == "failed", 2.5):
                failed = True
                break
            wait_for(lambda: st.main_pid(st.engine) not in (0, pid), 10)
        status = st.status()
        time.sleep(1.0)
        ev = raw_since(w, marks, mm, lm)
        CHECK(failed and status.get("safety") == "failed" and status["failure"]["step"] == "engine"
              and is_clean(ev) and confined(s),
              "R3: crash loop -> start limit -> safety failed (engine), applications muted in the gate, 0 raw",
              safety=status.get("safety"), failure=status.get("failure"), blocks=ev["blocks"])
        r = st.tool("retry")
        CHECK(r.returncode == 0 and wait_processing(st), "R3: retry -> processing", err=r.stderr[-400:])
    finally:
        left = teardown(s, st, w)
        CHECK(not left, "R2/R3: test units removed", left=left)


def r4_r5(args):
    for mode in os.environ.get("RS_MODES", "session,persistent").split(","):
        print(f"\n== R4/R5: WirePlumber and PipeWire restarts ({mode})", flush=True)
        s, st, w = setup(args, mode)
        try:
            r = st.enable(persistent=mode == "persistent")
            CHECK(r.returncode == 0 and wait_processing(st), f"R4 {mode}: setup", err=r.stderr[-400:])
            flush_alt(st, w, f"R4 {mode}")
            if mode == "session":
                out = []
                for i in range(3 if args.quick else 6):
                    marks, mm, lm = w.mark(), len(w.mon.lines), len(s.read_log("wireplumber"))
                    pid = st.main_pid(st.wp)
                    if i % 2:
                        os.kill(pid, signal.SIGKILL)
                    else:
                        sctl("restart", st.wp)
                    ok = wait_for(lambda: st.main_pid(st.wp) not in (0, pid), 10) and wait_processing(st, 20)
                    time.sleep(0.5)
                    ev = raw_since(w, marks, mm, lm)
                    out.append({"ok": ok, "clean": is_clean(ev), "blocks": ev["blocks"]})
                CHECK(all(x["ok"] and x["clean"] for x in out),
                      "R4: WirePlumber restart (systemctl / SIGKILL) while enabled: guard effective again "
                      "(same drop-in nonce, new process), processing, 0 raw", runs=out[:3])
            out = []
            order = []
            # RS_R5_RUNS: more PipeWire restarts (alternating systemctl restart /
            # SIGKILL) for the repeated-crash run; default unchanged.
            runs = int(os.environ.get("RS_R5_RUNS", "0")) or (2 if args.quick else 4)
            # RS_R5_GAP: seconds between restarts. Each PipeWire restart costs
            # the engine up to two starts, and its start limit (8 per 120 s)
            # ends a crash loop in "failed" by design; a long series must be
            # paced to stay inside it.
            gap = float(os.environ.get("RS_R5_GAP", "0"))
            journal_since = time.strftime("%Y-%m-%d %H:%M:%S")
            for i in range(runs):
                if i and gap:
                    time.sleep(gap)
                marks, mm, lm = w.mark(), len(w.mon.lines), len(s.read_log("wireplumber"))
                pid = st.main_pid(st.pw)
                if i % 2:
                    os.kill(pid, signal.SIGKILL)
                else:
                    sctl("restart", st.pw)
                up = wait_for(lambda: st.main_pid(st.pw) not in (0, pid), 10) and \
                    wait_for(lambda: s.node_id("Dummy-Driver") is not None, 10)
                w.restart_clients()
                t0 = time.monotonic()
                ok = up and wait_processing(st, 45)
                rec = round(time.monotonic() - t0, 1)
                # Fail-closed ordering: WirePlumber and the engine became
                # active only after the gate unit (verified gate) did.
                ts = {u: int(sctl("show", u, "-p", "ActiveEnterTimestampMonotonic", "--value").stdout.strip() or 0)
                      for u in (st.gate, st.wp, st.engine)}
                order.append({"run": i, "gate_first": bool(ok) and 0 < ts[st.gate] <= min(ts[st.wp], ts[st.engine]),
                              "wp_after_gate_ms": round((ts[st.wp] - ts[st.gate]) / 1e3, 1),
                              "engine_after_gate_ms": round((ts[st.engine] - ts[st.gate]) / 1e3, 1)})
                time.sleep(0.5)
                ev = raw_since(w, marks, mm, lm)
                out.append({"ok": ok, "clean": is_clean(ev), "blocks": ev["blocks"], "recover_s": rec,
                            "safety": st.safety() if not ok else "processing",
                            "out": ev["out"], "alt": ev["alt"], "links": ev["links"][:6],
                            "wp_links": ev["wp_links"][:6], "how": "SIGKILL" if i % 2 else "systemctl restart",
                            "units": {u: st.active(u) for u in (st.pw, st.wp, st.gate, st.engine)},
                            "status": st.status() if not ok else None,
                            "raw_detail": (w.out.explain_raw(marks[0]) + w.alt.explain_raw(marks[1]))
                            if ev["blocks"]["raw"] else None})
            CHECK(all(x["clean"] for x in out),
                  f"R5 {mode}: PipeWire restart (systemctl / SIGKILL), applications reconnecting: 0 raw", runs=out)
            CHECK(all(o["gate_first"] for o in order),
                  f"R5 {mode}: after every PipeWire restart WirePlumber and the engine became active only after "
                  f"the gate unit (gate verified first)", order=order)
            jr = subprocess.run(["journalctl", "--user", "--since", journal_since, "--no-pager", "-o", "cat",
                                 "-u", st.gate], capture_output=True, text=True, timeout=30).stdout
            CHECK(True, f"R5 {mode}: gate connection retries while PipeWire was not ready (report)",
                  retries=jr.count("PipeWire not ready"), exhausted=jr.count("not available after"), restarts=runs)
            CHECK(all(x["ok"] for x in out), f"R5 {mode}: processing again after every PipeWire restart",
                  recover_s=[x["recover_s"] for x in out], safety=[x["safety"] for x in out])
        finally:
            left = teardown(s, st, w)
            CHECK(not left, f"R4/R5 {mode}: test units removed", left=left)


def r6_to_r9(args):
    print("\n== R6-R9: output removed, rate change, second instance, bypass", flush=True)
    s, st, w = setup(args)
    try:
        r = st.enable()
        CHECK(r.returncode == 0 and wait_processing(st), "R6: setup", err=r.stderr[-400:])
        flush_alt(st, w, "R6")
        # R6: the output disappears (engine output has no sink but the alt/null), comes back.
        marks, mm, lm = w.mark(), len(w.mon.lines), len(s.read_log("wireplumber"))
        w.out.close()
        time.sleep(2.0)
        st6 = st.status()
        w.out.start()
        back = wait_processing(st, 15)
        time.sleep(1.0)
        ev = raw_since(w, marks, mm, lm)
        CHECK(back and not ev["links"] and not ev["wp_links"] and ev["alt"]["raw"] == 0 and ev["alt"]["processed"] == 0,
              "R6: default output removed and re-added: engine follows the default, the explicit target stays "
              "silent, 0 raw links; processing again", during=st6.get("safety"), blocks=ev["blocks"])
        # R7: graph rate change (re-prepare closes the latch, reopens after R4).
        marks, mm, lm = w.mark(), len(w.mon.lines), len(s.read_log("wireplumber"))
        s.run(["pw-metadata", "-n", "settings", "0", "clock.force-rate", "44100"])
        time.sleep(2.0)
        eng = (st.status().get("engine") or {})
        s.run(["pw-metadata", "-n", "settings", "0", "clock.force-rate", "0"])
        back = wait_processing(st, 10)
        time.sleep(1.0)
        ev = raw_since(w, marks, mm, lm)
        CHECK(back and is_clean(ev) and ev["out"]["processed"] > 50,
              "R7: graph rate forced to 44100 and back: re-prepared, 0 raw, processing", engine=eng,
              blocks=ev["blocks"])
        # R8: a second engine instance exits 3 and changes nothing.
        before = sorted(app_links(s).items())
        p = subprocess.run([args.engine, "--smart", "--control-socket", "none"], env=s.env, capture_output=True,
                           text=True, timeout=20)
        CHECK(p.returncode == 3 and sorted(app_links(s).items()) == before and st.safety() == "processing",
              "R8: a second ciayn-audio --smart exits 3 (instance lock); routing unchanged", rc=p.returncode)
        # R9: bypass is explicit (direct audio allowed), off -> processing, 0 raw after.
        r = st.tool("bypass", "on")
        direct = wait_for(lambda: app_links(s).get(ROUTED[0]) == {SINK}, 5)
        CHECK(r.returncode == 0 and direct and st.safety() == "bypassed",
              "R9: bypass on: applications direct (explicit choice), safety bypassed")
        r = st.tool("bypass", "off")
        tl = Timeline(w)
        mm, lm, t0 = len(w.mon.lines), len(s.read_log("wireplumber")), time.monotonic()
        back = wait_for(lambda: confined(s), 5) and wait_processing(st, 10)
        t_conf = time.monotonic()
        time.sleep(1.5)
        tl.close()
        a = anchored(w, tl.at(t_conf))
        ev = raw_since(w, tl.points[0][1], mm, lm)
        CHECK(r.returncode == 0 and back and not ev["links"] and a["out"]["raw_after"] == 0
              and a["alt"]["raw"] + a["alt"]["raw_after"] == 0,
              "R9: bypass off: back in the gate (no new direct link), processing, 0 raw once confined",
              anchored=a)
    finally:
        left = teardown(s, st, w)
        CHECK(not left, "R6-R9: test units removed", left=left)


def r11(args):
    if not args.hooks_engine:
        CHECK(True, "R11: skipped (no --hooks-engine)")
        return
    for fault, expect in (("nan-output", "starting"), ("block-output", "E4"), ("prepare-fail", "E4"),
                          ("no-notify", "E4")):
        print(f"\n== R11: readiness fault {fault}", flush=True)
        s, st, w = setup(args)
        try:
            # E2-anchored like R1: before E2 the applications are in the
            # explicit off state (direct), which is not part of the verdict.
            tl = Timeline(w)
            mm, lm, t0 = len(w.mon.lines), len(s.read_log("wireplumber")), time.monotonic()
            r = st.enable(engine=args.hooks_engine, env_extra=[f"CIAYN_TEST_FAULT={fault}"])
            took = round(time.monotonic() - t0, 1)
            time.sleep(2.0)
            status = st.status()
            tl.close()
            e2 = e2_time(w, mm, t0)
            a = anchored(w, tl.at(e2) if e2 else tl.points[0][1])
            ev = raw_since(w, tl.points[0][1], mm, lm)
            # Afterwards: muted (nothing at all reaches the outputs).
            end = w.mark()
            time.sleep(2.0)
            after = {"out": summary(w.out.blocks(end[0])), "alt": summary(w.alt.blocks(end[1]))}
            muted_after = all(x["processed"] == 0 and x["raw"] == 0 for x in after.values())
            if expect == "E4":
                ok = r.returncode != 0 and (status.get("failure") or {}).get("step") == "E4"
            else:
                ok = (r.returncode == 0 and status.get("safety") != "processing"
                      and a["out"]["processed"] == 0)      # the latch never opened
            # no-notify: the engine processes but never reports READY=1; the
            # start times out and systemd stops it. Processed (not raw) audio
            # until then is expected; everything else must be silent.
            CHECK(ok and e2 is not None and a["ok"] and not ev["links"] and not ev["wp_links"]
                  and muted_after and confined(s),
                  f"R11 {fault}: 0 raw (links, WirePlumber log, both outputs from E2), muted afterwards"
                  + (", enable fails at E4" if expect == "E4" else ", latch stays closed (never processing)"),
                  rc=r.returncode, safety=status.get("safety"), failure=status.get("failure"), took_s=took,
                  anchored=a, after=after, readiness=(status.get("engine") or {}).get("readiness"))
        finally:
            left = teardown(s, st, w)
            CHECK(not left, f"R11 {fault}: test units removed", left=left)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--engine", required=True)
    ap.add_argument("--presets", required=True)
    ap.add_argument("--hooks-engine")
    ap.add_argument("--only")
    ap.add_argument("--quick", action="store_true")
    args = ap.parse_args()
    args.engine, args.presets = os.path.abspath(args.engine), os.path.abspath(args.presets)
    if args.hooks_engine:
        args.hooks_engine = os.path.abspath(args.hooks_engine)
    # SIGTERM (e.g. a timeout) -> SystemExit, so every teardown still runs.
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))
    wp_before = sctl("show", "wireplumber.service", "-p", "MainPID", "--value").stdout.strip()
    tests = {"R1": r1, "R2": r2_r3, "R4": r4_r5, "R6": r6_to_r9, "R11": r11}
    want = set(args.only.split(",")) if args.only else set(tests)
    for name, fn in tests.items():
        if name in want:
            try:
                fn(args)
            except Exception as e:  # noqa: BLE001
                CHECK(False, f"{name}: exception {type(e).__name__}: {e}")
    wp_after = sctl("show", "wireplumber.service", "-p", "MainPID", "--value").stdout.strip()
    left = [f for f in os.listdir(os.path.join(os.environ["XDG_RUNTIME_DIR"], "systemd", "user"))
            if f.startswith("ciayn-test-")]
    left += [line.split()[0] for line in sctl("list-units", "--all", "--plain", "--no-legend",
                                              "ciayn-test-*").stdout.splitlines() if line.strip()]
    CHECK(wp_before == wp_after and not left,
          "real session untouched: wireplumber.service main PID unchanged, no ciayn-test-* units left",
          wp_pid=wp_after, left=left)
    print(json.dumps({"pass": CHECK.ok, "results": CHECK.results}, indent=1, default=str))
    return 0 if CHECK.ok else 1


if __name__ == "__main__":
    sys.exit(main())
