#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Live validation of CiAYN system-wide routing (Milestone 13).

Usage: routing_validation.py <ciayn-audio binary> <work dir> [--no-default-switch]

M19: nothing runs from this script. Phases A, M, B and C would leave CiAYN's
lingering gate on the real session, and phase D ran the engine with the real
XDG_RUNTIME_DIR. They run, with the same measurements and the M19 fail-closed
assertions, on a private PipeWire + WirePlumber in
tests/live/validation_private.py, which imports the helpers from this file.
The phase functions and descriptions below are kept as the reference the
port is checked against.

Only temporary runtime objects are used:
  * test sinks ciayn-test-A / ciayn-test-B: support.null-audio-sink nodes
    owned by a kept-alive pw-cli child (they vanish with it);
  * pw-play / pw-record test clients with state.restore-* = false, so
    WirePlumber stores nothing about them;
  * ciayn-audio --smart child processes.
Nothing is written to WirePlumber/PipeWire/systemd configuration and no test
audio is sent to a real device: players target test sinks, and in phase B the
test sink A outranks the physical output so every fallback lands on it.

Phase A - targeted filter (filter.smart.target = ciayn-test-A); default output
          untouched: insertion, stereo mapping, exact processing, latency,
          ceiling, demo preset, runtime bypass via filters metadata.
Phase B - targetless filter following the default output (user-approved
          temporary default switch, restored and verified in `finally`):
          follow-default switching, sink disconnection/reconnection, clean
          shutdown and SIGKILL while playing, restart, bypass.
Phase M - mono and 5.1 temporary test sinks (targeted; default untouched):
          what reaches each channel of a non-stereo output.
Phase C - the ciayn-routing CLI with a transient systemd unit restricted to a
          test sink: enable, status, single instance, crash + automatic
          restart, bypass, disable (bypass metadata cleared).
Phase D - a private, throw-away PipeWire daemon (own socket, no devices):
          ciayn-audio exits with status 1 when the server is lost, so
          systemd's Restart=on-failure applies. The real PipeWire is untouched.

Options: --no-default-switch (skip phase B), --phases=AMBCD (subset).

Robustness: SIGTERM/SIGHUP run every cleanup (`finally`). Every child gets
PR_SET_PDEATHSIG (SIGKILL), with the parent-death race checked after arming it,
so no test sink, player, recorder or ciayn-audio survives a hard kill of this
script. A guardian child (PDEATHSIG SIGTERM) additionally restores the default
selection / stops the transient unit if the script is SIGKILLed mid-phase.
"""

import ctypes
import importlib.machinery
import importlib.util
import json
import os
import re
import signal
import subprocess
import sys
import time

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))


def _load(name, path):
    loader = importlib.machinery.SourceFileLoader(name, path)
    spec = importlib.util.spec_from_loader(name, loader)
    module = importlib.util.module_from_spec(spec)
    loader.exec_module(module)
    return module


pv = _load("pipewire_validation", os.path.join(HERE, "pipewire_validation.py"))
cr = _load("ciayn_routing", os.path.join(HERE, "ciayn-routing"))

CEILING = pv.CEILING
DSP = 751
NOSTATE = "state.restore-props = false state.restore-target = false"
RESULTS = []
MEASURED = {}


def check(ok, name):
    RESULTS.append((bool(ok), name))
    print(("[PASS] " if ok else "[FAIL] ") + name, flush=True)
    return ok


def run(cmd):
    return subprocess.run(cmd, capture_output=True, text=True, timeout=15)


# ---------------------------------------------------------------- graph

def dump():
    return json.loads(run(["pw-dump"]).stdout or "[]")


class Graph:
    def __init__(self, d=None):
        self.d = d if d is not None else dump()
        self.nodes = {o["id"]: o.get("info", {}).get("props", {}) for o in self.d
                      if o.get("type", "").endswith(":Node")}
        self.links = {(o["info"]["output-node-id"], o["info"]["input-node-id"]) for o in self.d
                      if o.get("type", "").endswith(":Link") and o.get("info")}
        self.report = cr.analyse_graph(self.d)

    def id(self, name):
        for i, p in self.nodes.items():
            if p.get("node.name") == name:
                return i
        return None

    def targets(self, name):
        """Names of the nodes `name` links its output to."""
        i = self.id(name)
        return {self.nodes[b].get("node.name") for a, b in self.links if a == i and b in self.nodes}

    def default_sink(self):
        return self.report["default_sink"]


def wait_for(pred, timeout=5.0, interval=0.03):
    t0 = time.monotonic()
    while True:
        g = Graph()
        if pred(g):
            return g, time.monotonic() - t0
        if time.monotonic() - t0 > timeout:
            return g, None
        time.sleep(interval)


def sink_targets(g, name):
    return {t for t in g.targets(name) if t and not t.startswith("ciayn-val-rec")}


def default_metadata():
    out = {}
    for o in dump():
        if o.get("type", "").endswith(":Metadata") and o.get("props", {}).get("metadata.name") == "default":
            for item in o.get("metadata") or []:
                if item.get("subject") == 0:
                    out[item["key"]] = item.get("value")
    return out


# ---------------------------------------------------------------- processes

_LIBC = ctypes.CDLL(None, use_errno=True)
PR_SET_PDEATHSIG = 1


def child_setup(sig=signal.SIGKILL, block_term=False):
    """preexec_fn: the child receives `sig` when this script dies.

    PR_SET_PDEATHSIG only fires for a parent that dies *after* it is armed.
    If the script died between fork() and prctl(), the child has already been
    re-parented; this is checked right after arming, and the child then
    terminates itself (or, for the guardian, runs its cleanup on start)."""
    parent = os.getpid()

    def setup():
        if block_term:
            # Guardian: keep SIGTERM pending until its handler is installed.
            signal.pthread_sigmask(signal.SIG_BLOCK, {signal.SIGTERM})
        if _LIBC.prctl(PR_SET_PDEATHSIG, int(sig), 0, 0, 0) != 0:
            os._exit(127)
        if os.getppid() != parent and not block_term:
            os.kill(os.getpid(), signal.SIGKILL)
    return setup


GUARDIAN = r"""
import json, os, signal, subprocess, sys, time
spec = json.loads(sys.argv[1]); parent = int(sys.argv[2])
def cleanup(*_):
    for cmd in spec.get("commands", []):
        try:
            subprocess.run(cmd, timeout=10, capture_output=True)
        except Exception:
            pass
    sf = spec.get("state_file")
    if sf:
        time.sleep(1.5)
        before = spec.get("state_before")
        try:
            after = open(sf).read() if os.path.exists(sf) else None
            keys = [l for l in (after or "").splitlines() if "=" in l]
            if before is None and after is not None and all("ciayn-test-" in l for l in keys):
                os.remove(sf)
            elif before is not None and after != before:
                with open(sf, "w") as f:
                    f.write(before)
        except OSError:
            pass
    os._exit(0)
signal.signal(signal.SIGTERM, cleanup)
signal.signal(signal.SIGHUP, cleanup)
signal.signal(signal.SIGUSR1, lambda *_: os._exit(0))
signal.pthread_sigmask(signal.SIG_UNBLOCK, {signal.SIGTERM})
if os.getppid() != parent:
    cleanup()
while True:
    signal.pause()
"""


class Guardian:
    """Runs cleanup commands if this script is killed hard (SIGKILL) while a
    phase has changed something outside its own children."""

    def __init__(self, commands, state_file=None, state_before=None):
        spec = {"commands": commands, "state_file": state_file, "state_before": state_before}
        self.proc = subprocess.Popen([sys.executable, "-I", "-c", GUARDIAN, json.dumps(spec),
                                      str(os.getpid())],
                                     preexec_fn=child_setup(signal.SIGTERM, block_term=True))

    def dismiss(self):
        """The phase cleaned up itself: end the guardian without its cleanup."""
        if self.proc.poll() is None:
            self.proc.send_signal(signal.SIGUSR1)
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()


def _terminate(signum, _frame):
    # Run every `finally` (default restore, sinks, children); ignore repeats
    # so the cleanup itself is not interrupted.
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
    signal.signal(signal.SIGHUP, signal.SIG_IGN)
    print(f"\n[routing_validation] signal {signum}: cleaning up", flush=True)
    raise SystemExit(128 + signum)


def filters_entries(node_id):
    for o in dump():
        if o.get("type", "").endswith(":Metadata") and o.get("props", {}).get("metadata.name") == "filters":
            return [i for i in o.get("metadata") or [] if i.get("subject") == node_id]
    return []

class TestSink:
    """A null sink owned by a pw-cli child process."""

    def __init__(self, name, priority, position="FL FR"):
        self.name = name
        self.proc = subprocess.Popen(["pw-cli"], stdin=subprocess.PIPE, stdout=subprocess.DEVNULL,
                                     stderr=subprocess.DEVNULL, text=True, preexec_fn=child_setup())
        props = (f"factory.name=support.null-audio-sink node.name={name} node.description={name} "
                 f"media.class=Audio/Sink audio.position=[{position}] priority.session={priority} "
                 f"priority.driver={priority} object.linger=false monitor.channel-volumes=false "
                 f"{NOSTATE.replace(' = ', '=')}")
        self.proc.stdin.write(f"create-node adapter {{ {props} }}\n")
        self.proc.stdin.flush()
        _, t = wait_for(lambda g: g.id(name) is not None, 5)
        if t is None:
            raise RuntimeError(f"test sink {name} did not appear")

    def destroy(self):
        if self.proc.poll() is None:
            try:
                self.proc.stdin.close()
            except OSError:
                pass
            self.proc.terminate()
            self.proc.wait(timeout=5)
        wait_for(lambda g: g.id(self.name) is None, 5)


class Procs:
    def __init__(self):
        self.items = []
        self.links = []

    def start(self, cmd, log=None):
        out = open(log, "w") if log else subprocess.DEVNULL
        p = subprocess.Popen(cmd, stdout=out, stderr=subprocess.STDOUT if log else subprocess.DEVNULL,
                             preexec_fn=child_setup())
        self.items.append(p)
        return p

    def link(self, a, b):
        r = run(["pw-link", a, b])
        if r.returncode == 0:
            self.links.append((a, b))
        return r.returncode == 0

    def cleanup(self):
        for a, b in self.links:
            run(["pw-link", "-d", a, b])
        for p in reversed(self.items):
            if p.poll() is None:
                p.send_signal(signal.SIGINT)
                try:
                    p.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    p.kill()
                    p.wait()
        self.items, self.links = [], []


def ciayn(procs, binary, work, label, preset="neutral", target=None):
    cmd = [binary, "--smart", "--preset", preset]
    if target:
        cmd += ["--smart-target", json.dumps({"node.name": target})]
    log = os.path.join(work, f"ciayn_{label}.log")
    p = procs.start(cmd, log)
    _, t = wait_for(lambda g: g.id("ciayn-audio-sink") is not None and g.id("ciayn-audio-output") is not None, 5)
    if t is None:
        raise RuntimeError("ciayn-audio smart filter nodes did not appear")
    return p, log


def player(procs, name, wav, target=None):
    cmd = ["pw-play", "-P", f"{{ node.name = {name} {NOSTATE} }}"]
    if target:
        cmd += ["--target", target]
    p = procs.start(cmd + [wav])
    wait_for(lambda g: g.id(name) is not None, 5)
    return p


CHANNELS = ["FL", "FR", "RL", "RR"]


def recorder(procs, name, path, sources):
    """Records len(sources) channels (2 or 4) from explicit output ports, on one
    timeline (manual links only)."""
    n = len(sources)
    procs.start(["pw-record", "--channels", str(n), "--channel-map", ",".join(CHANNELS[:n]),
                 "--format", "f32",
                 "-P", f"{{ node.name = {name} node.autoconnect = false {NOSTATE} }}", path])
    pv.wait_for_ports([f"{name}:input_{c}" for c in CHANNELS[:n]])
    return all(procs.link(src, f"{name}:input_{c}") for src, c in zip(sources, CHANNELS))


def recorder_aux(procs, name, path, sources):
    """Records any number of explicit output ports (AUX0..AUXn-1), one timeline."""
    n = len(sources)
    chans = [f"AUX{i}" for i in range(n)]
    procs.start(["pw-record", "--channels", str(n), "--channel-map", ",".join(chans),
                 "--format", "f32",
                 "-P", f"{{ node.name = {name} node.autoconnect = false {NOSTATE} }}", path])
    pv.wait_for_ports([f"{name}:input_{c}" for c in chans])
    return all(procs.link(src, f"{name}:input_{c}") for src, c in zip(sources, chans))


def second_instance(binary):
    """Starts a second smart filter; returns (exit code, CiAYN sink count)."""
    try:
        r = subprocess.run([binary, "--smart"], capture_output=True, text=True, timeout=5,
                           preexec_fn=child_setup())
        rc = r.returncode
    except subprocess.TimeoutExpired:
        rc = None
    g = Graph()
    return rc, sum(1 for p in g.nodes.values() if p.get("node.name") == "ciayn-audio-sink")


def ciayn_log_value(log, key):
    text = open(log).read()
    m = re.search(key, text)
    return m, text


def top_rows():
    rows = []
    for r in pv.parse_top(run(["pw-top", "-b", "-n", "3"]).stdout):
        if r[-1].startswith("ciayn") or "Dummy" in r[-1]:
            rows.append(r)
    return rows


def record_top(label):
    rows = top_rows()
    ours = [r for r in rows if r[-1] in ("ciayn-audio-sink", "ciayn-audio-output", "ciayn-test-A", "ciayn-test-B")]
    for r in rows:
        print("    pw-top: " + " ".join(r))
    errs = [int(r[8]) for r in ours if r[8].isdigit()]
    busy = [r[5] for r in rows if r[-1] in ("ciayn-audio-sink", "ciayn-audio-output") and r[0] == "R"]
    MEASURED.setdefault("busy", []).extend(busy)
    check(len(errs) > 0 and max(errs) == 0, f"{label}: pw-top reports 0 xruns/errors on CiAYN and test sinks")


# ---------------------------------------------------------------- signals

RATE = 48000


def signal_file(work, name, quiet_s, hot_s, seed):
    rng = np.random.default_rng(seed)
    parts = [np.zeros((RATE, 2)), rng.uniform(-0.2, 0.2, size=(int(quiet_s * RATE), 2))]
    if hot_s:
        parts.append(rng.uniform(-1.0, 1.0, size=(int(hot_s * RATE), 2)))
    path = os.path.join(work, name)
    pv.write_wav_f32(path, np.vstack(parts), RATE)
    return path


def exact_delay(ref, out, window, max_lag=4 * 8192):
    """Lag and max error of out vs ref over `window` (start, length) in ref."""
    s, n = window
    lag, rho = pv.find_lag(ref[s:s + n], out[s:s + n + max_lag], max_lag=max_lag)
    err = float(np.max(np.abs(out[s + lag:s + lag + n] - ref[s:s + n])))
    return lag, err, rho


def longest_zero_run(x):
    best = cur = 0
    for v in (x == 0.0):
        cur = cur + 1 if v else 0
        best = max(best, cur)
    return best


# ---------------------------------------------------------------- phase A

def phase_a(binary, work, quantum_hint):
    print("\n== Phase A: targeted smart filter (default output untouched)")
    default_before = Graph().default_sink()
    procs = Procs()
    sink_a = sink_b = None
    try:
        sink_a = TestSink("ciayn-test-A", 1)
        sink_b = TestSink("ciayn-test-B", 1)
        g = Graph()
        check(g.default_sink() == default_before,
              f"A: creating low-priority test sinks leaves the default output unchanged ({default_before})")

        for preset in ("neutral", "demo"):
            label = f"A_{preset}"
            proc, log = ciayn(procs, binary, work, label, preset, "ciayn-test-A")
            wav = signal_file(work, "a_signal.wav", 2.0, 1.0, 7)
            rec1 = os.path.join(work, f"rec_{label}_FL.wav")
            rec2 = os.path.join(work, f"rec_{label}_FR.wav")
            play = player(procs, "ciayn-val-play", wav, "ciayn-test-A")
            ok = recorder(procs, "ciayn-val-rec1", rec1, ["ciayn-val-play:output_FL", "ciayn-test-A:monitor_FL"]) \
                and recorder(procs, "ciayn-val-rec2", rec2, ["ciayn-val-play:output_FR", "ciayn-test-A:monitor_FR"])
            check(ok, f"{label}: recorders linked (dry + test-sink monitor, per channel)")

            g, t = wait_for(lambda g: g.targets("ciayn-val-play") >= {"ciayn-audio-sink"}
                            and sink_targets(g, "ciayn-audio-output") == {"ciayn-test-A"}, 5)
            check(t is not None and "ciayn-test-A" not in g.targets("ciayn-val-play")
                  and g.report["healthy"],
                  f"{label}: WirePlumber inserted CiAYN automatically: player -> ciayn-audio-sink -> "
                  f"ciayn-audio-output -> ciayn-test-A; no direct player -> sink link; graph healthy "
                  f"(issues: {g.report['issues']})")
            out_id = g.id("ciayn-audio-output")
            pl = next((o["info"].get("params", {}).get("ProcessLatency") for o in g.d
                       if o.get("id") == out_id), None)
            if preset == "neutral":
                record_top(label)
            play.wait(timeout=30)
            time.sleep(0.5)
            procs.cleanup()
            m, text = ciayn_log_value(log, r"largest cycle (\d+) frames")
            q = int(m.group(1)) if m else quantum_hint
            m2 = re.search(r"Reported ProcessLatency: (\d+) samples", text)
            check(m2 is not None and int(m2.group(1)) == DSP,
                  f"{label}: ProcessLatency published = {m2.group(1) if m2 else None} samples "
                  f"(param on node: {pl})")

            for ch, path in (("FL", rec1), ("FR", rec2)):
                r = pv.read_wav_f32(path)
                ref, out = r[:, 0], r[:, 1]
                nz = np.flatnonzero(ref)
                if len(nz) == 0:
                    check(False, f"{label} {ch}: dry signal recorded")
                    continue
                s = int(nz[0])
                lag, err, rho = exact_delay(ref, out, (s, int(1.9 * RATE)))
                graph = lag - DSP
                peak = float(np.max(np.abs(out)))
                print(f"    {label} {ch}: delay {lag} = DSP {DSP} + graph {graph} "
                      f"({graph / q:g} x quantum {q}); max error {err:g}; rho {rho:.3f}; "
                      f"output peak {peak:.6f}; input peak {float(np.max(np.abs(ref))):.6f}")
                if preset == "neutral":
                    MEASURED[f"delay_{ch}"] = (lag, graph, q)
                    check(err == 0.0 and graph >= 0 and graph % q == 0,
                          f"{label} {ch}: test sink receives the exact {ch} input delayed by DSP 751 + "
                          f"{graph // q if q else '?'} graph cycle(s) (correct channel, full chain)")
                else:
                    # Demo (EQ, clarity, width, reverb) decorrelates strongly;
                    # unrelated noise would give rho ~ 0.
                    check(err > 1e-3 and rho > 0.2,
                          f"{label} {ch}: demo output is processed (differs) yet correlated (rho {rho:.2f})")
                check(peak <= CEILING * (1 + 1e-6),
                      f"{label} {ch}: output peak {peak:.6f} <= -1 dBFS ceiling with 0 dBFS input")
            if proc.poll() is None:
                proc.send_signal(signal.SIGINT)
                proc.wait(timeout=5)
            g, t = wait_for(lambda g: g.id("ciayn-audio-sink") is None, 5)
            check(t is not None and proc.returncode == 0,
                  f"{label}: clean shutdown, filter nodes removed (exit {proc.returncode})")

        # Runtime bypass via filters metadata.
        label = "A_bypass"
        proc, log = ciayn(procs, binary, work, label, "neutral", "ciayn-test-A")
        wav = signal_file(work, "a_long.wav", 6.0, 0, 11)
        rec = os.path.join(work, "rec_A_bypass.wav")
        play = player(procs, "ciayn-val-play", wav, "ciayn-test-A")
        recorder(procs, "ciayn-val-rec1", rec, ["ciayn-val-play:output_FL", "ciayn-test-A:monitor_FL"])
        wait_for(lambda g: "ciayn-audio-sink" in g.targets("ciayn-val-play"), 5)
        rc2, count = second_instance(binary)
        check(rc2 == 3 and count == 1,
              f"A: a second `ciayn-audio --smart` is refused (exit {rc2}, expected 3); "
              f"still exactly {count} CiAYN sink")
        time.sleep(1.5)
        with_out = open(os.devnull, "w")
        rc_on = cr.set_bypass(True, quiet=True)
        g, t_on = wait_for(lambda g: g.targets("ciayn-val-play") & {"ciayn-test-A"}
                           and "ciayn-audio-sink" not in g.targets("ciayn-val-play"), 5)
        check(rc_on == 0 and t_on is not None and g.report["bypassed"] and g.report["healthy"],
              f"{label}: `bypass on` -> player linked directly to the sink in "
              f"{(t_on or 0) * 1e3:.0f} ms, CiAYN unlinked, no duplicate path")
        time.sleep(2.0)
        rc_off = cr.set_bypass(False, quiet=True)
        g, t_off = wait_for(lambda g: "ciayn-audio-sink" in g.targets("ciayn-val-play")
                            and "ciayn-test-A" not in g.targets("ciayn-val-play"), 5)
        check(rc_off == 0 and t_off is not None and not g.report["bypassed"] and g.report["healthy"],
              f"{label}: `bypass off` -> player routed through CiAYN again in {(t_off or 0) * 1e3:.0f} ms")
        with_out.close()
        play.wait(timeout=30)
        old_main = Graph().id("ciayn-audio-sink")
        cr.set_bypass(True, quiet=True)
        had_entry = bool(filters_entries(old_main))
        time.sleep(0.3)
        procs.cleanup()
        _, t = wait_for(lambda g: not filters_entries(old_main), 3)
        check(had_entry and t is not None,
              f"A: bypass set, then CiAYN stopped -> PipeWire dropped the bypass metadata of "
              f"node {old_main} (no stale entry)")

        r = pv.read_wav_f32(rec)
        ref, out = r[:, 0], r[:, 1]
        s = int(np.flatnonzero(ref)[0])
        w = int(0.5 * RATE)
        lags = []
        for k in range(int((len(ref) - s) / w) - 2):
            seg = (s + k * w, w)
            if seg[0] + w + 4 * 8192 > len(out):
                break
            lag, err, _ = exact_delay(ref, out, seg)
            lags.append((lag, err))
        # Exact windows only: a processed window has lag 751 + k*1024,
        # a bypassed (direct) window lag k*1024 (graph buffering only).
        kinds = []
        for lag, err in lags:
            if err != 0.0:
                kinds.append("x")            # window containing a switch
            elif lag >= DSP and (lag - DSP) % 1024 == 0:
                kinds.append("P")
            elif lag % 1024 == 0:
                kinds.append("D")
            else:
                kinds.append("?")
        seq = "".join(kinds)
        collapsed = "".join(c for i, c in enumerate(seq) if c != "x" and (i == 0 or c != seq[i - 1]))
        print(f"    {label}: per-0.5 s window lags {[l for l, e in lags]} -> {seq} "
              f"(P processed, D direct, x switch window)")
        check("?" not in seq and collapsed.replace("x", "") in ("PDP",),
              f"{label}: recording is exact processed (751 + graph) -> exact direct (graph only) -> "
              f"exact processed again")
        gap = longest_zero_run(out[s + int(0.2 * RATE):s + int(5.8 * RATE)])
        MEASURED["bypass_gap_ms"] = gap / RATE * 1e3
        print(f"    {label}: longest run of exact zeros across both switches: {gap} samples "
              f"({gap / RATE * 1e3:.1f} ms)")
        check(gap < int(0.1 * RATE), f"{label}: no gap >= 100 ms across bypass switches")

        # Stream unlinking is not a lost server: CiAYN must stay alive when its
        # target disappears and relink when it returns.
        label = "A_relink"
        proc, log = ciayn(procs, binary, work, label, "neutral", "ciayn-test-B")
        g, t = wait_for(lambda g: sink_targets(g, "ciayn-audio-output") == {"ciayn-test-B"}, 5)
        ids = (g.id("ciayn-audio-sink"), g.id("ciayn-audio-output"))
        sink_b.destroy()
        g, t1 = wait_for(lambda g: "ciayn-test-B" not in sink_targets(g, "ciayn-audio-output"), 5)
        time.sleep(1.5)
        alive = proc.poll() is None
        sink_b = TestSink("ciayn-test-B", 1)
        g, t2 = wait_for(lambda g: sink_targets(g, "ciayn-audio-output") == {"ciayn-test-B"}, 5)
        same = (g.id("ciayn-audio-sink"), g.id("ciayn-audio-output")) == ids
        text = open(log).read()
        check(t is not None and t1 is not None and alive and t2 is not None and same
              and proc.poll() is None and "Lost the connection" not in text,
              f"{label}: target sink removed -> CiAYN output unlinked, process stays alive; "
              f"sink back -> relinked in {(t2 or 0) * 1e3:.0f} ms, same nodes {ids}")
        procs.cleanup()
        check(proc.returncode == 0, f"{label}: clean exit afterwards (exit {proc.returncode})")
    finally:
        procs.cleanup()
        for s_ in (sink_a, sink_b):
            if s_:
                s_.destroy()
    g = Graph()
    check(g.default_sink() == default_before and g.id("ciayn-test-A") is None,
          f"A: test sinks removed; default output still {g.default_sink()}")


# ---------------------------------------------------------------- phase B

def phase_b(binary, work):
    print("\n== Phase B: targetless smart filter following the default output "
          "(approved temporary default switch)")
    original = default_metadata()
    orig_sink = (original.get("default.audio.sink") or {}).get("name")
    orig_configured = original.get("default.configured.audio.sink")
    state_file = os.path.expanduser("~/.local/state/wireplumber/default-nodes")
    state_before = open(state_file).read() if os.path.exists(state_file) else None
    print(f"    original default.audio.sink = {orig_sink}; "
          f"default.configured.audio.sink = {orig_configured}; "
          f"default-nodes state file {'present' if state_before is not None else 'absent'}")

    restore_cmd = (["pw-metadata", "0", "-d", "default.configured.audio.sink"]
                   if orig_configured is None else
                   ["pw-metadata", "0", "default.configured.audio.sink", json.dumps(orig_configured),
                    "Spa:String:JSON"])
    guardian = Guardian([restore_cmd], state_file, state_before)
    procs = Procs()
    sinks = {}
    timings = {}
    try:
        # A outranks the physical output, so any fallback lands on A, never the speakers.
        sinks["A"] = TestSink("ciayn-test-A", 2000)
        sinks["B"] = TestSink("ciayn-test-B", 1)
        g, t = wait_for(lambda g: g.default_sink() == "ciayn-test-A", 5)
        check(t is not None, "B: high-priority test sink A became the default (temporary, approved)")

        proc, log = ciayn(procs, binary, work, "B1")
        wav = signal_file(work, "b_long.wav", 16.0, 0, 23)
        play = player(procs, "ciayn-val-play", wav)                     # no target: ordinary app
        # One 4-channel recorder: A on FL/FR, B on RL/RR, single timeline.
        rec = os.path.join(work, "rec_B_AB.wav")
        recorder(procs, "ciayn-val-rec", rec, ["ciayn-test-A:monitor_FL", "ciayn-test-A:monitor_FR",
                                               "ciayn-test-B:monitor_FL", "ciayn-test-B:monitor_FR"])
        t0 = time.monotonic()
        events = []

        def mark(name):
            events.append((name, time.monotonic() - t0))

        g, t = wait_for(lambda g: g.targets("ciayn-val-play") == {"ciayn-audio-sink"}
                        and sink_targets(g, "ciayn-audio-output") == {"ciayn-test-A"}, 5)
        check(t is not None and g.report["healthy"] and g.default_sink() == "ciayn-test-A",
              "B: untargeted player -> CiAYN -> default output (A); CiAYN is not the default")
        b_ids = (g.id("ciayn-audio-sink"), g.id("ciayn-audio-output"))
        record_top("B")
        time.sleep(1.5)

        # 1. User selects another output.
        mark("default -> B")
        run(["pw-metadata", "0", "default.configured.audio.sink", '{"name":"ciayn-test-B"}', "Spa:String:JSON"])
        g, t = wait_for(lambda g: g.default_sink() == "ciayn-test-B"
                        and sink_targets(g, "ciayn-audio-output") == {"ciayn-test-B"}
                        and g.targets("ciayn-val-play") == {"ciayn-audio-sink"}, 5)
        timings["follow default"] = t
        check(t is not None and g.report["healthy"],
              f"B: default changed to B -> CiAYN output followed in {(t or 0) * 1e3:.0f} ms; "
              f"player still through CiAYN; no duplicate path")
        time.sleep(1.5)

        # 2. Selected output disconnects.
        mark("B disconnected")
        sinks["B"].destroy()
        g, t = wait_for(lambda g: sink_targets(g, "ciayn-audio-output") == {"ciayn-test-A"}
                        and g.targets("ciayn-val-play") == {"ciayn-audio-sink"}, 5)
        timings["device removed"] = t
        check(t is not None and g.report["healthy"] and g.default_sink() == "ciayn-test-A",
              f"B: output B disconnected -> CiAYN moved to the fallback output A in "
              f"{(t or 0) * 1e3:.0f} ms; player kept its path")
        time.sleep(1.5)

        # 3. It reconnects.
        mark("B reconnected")
        sinks["B"] = TestSink("ciayn-test-B", 1)
        g, t = wait_for(lambda g: sink_targets(g, "ciayn-audio-output") == {"ciayn-test-B"}
                        and g.default_sink() == "ciayn-test-B", 5)
        timings["device returned"] = t
        if not pv.wait_for_ports(["ciayn-test-B:monitor_FL"]):
            pass
        procs.link("ciayn-test-B:monitor_FL", "ciayn-val-rec:input_RL")
        procs.link("ciayn-test-B:monitor_FR", "ciayn-val-rec:input_RR")
        check(t is not None and g.report["healthy"],
              f"B: output B reconnected -> it is the default again and CiAYN followed in "
              f"{(t or 0) * 1e3:.0f} ms")
        time.sleep(1.5)

        g = Graph()
        check(proc.poll() is None and (g.id("ciayn-audio-sink"), g.id("ciayn-audio-output")) == b_ids
              and "Lost the connection" not in open(log).read(),
              f"B: the same CiAYN process and nodes {b_ids} survived the default switch, device "
              f"removal and reconnection (stream relinking is not treated as a lost server)")

        # 4. Clean shutdown of CiAYN while playing.
        mark("CiAYN SIGINT")
        proc.send_signal(signal.SIGINT)
        g, t = wait_for(lambda g: g.id("ciayn-audio-sink") is None
                        and g.targets("ciayn-val-play") == {"ciayn-test-B"}, 5)
        timings["clean stop"] = t
        proc.wait(timeout=5)
        check(t is not None and proc.returncode == 0 and g.report["healthy"],
              f"B: CiAYN stopped while playing -> player linked directly to the output in "
              f"{(t or 0) * 1e3:.0f} ms (no dead virtual sink)")
        time.sleep(1.0)

        # 5. Restart: the already-playing stream is moved into the filter.
        mark("CiAYN restart")
        proc, log2 = ciayn(procs, binary, work, "B2")
        g, t = wait_for(lambda g: g.targets("ciayn-val-play") == {"ciayn-audio-sink"}
                        and sink_targets(g, "ciayn-audio-output") == {"ciayn-test-B"}, 5)
        timings["restart"] = t
        check(t is not None and g.report["healthy"],
              f"B: restart -> playing stream re-routed through CiAYN in {(t or 0) * 1e3:.0f} ms")
        time.sleep(1.5)

        # 6. Crash.
        mark("CiAYN SIGKILL")
        proc.kill()
        g, t = wait_for(lambda g: g.id("ciayn-audio-sink") is None
                        and g.targets("ciayn-val-play") == {"ciayn-test-B"}, 5)
        timings["crash"] = t
        proc.wait(timeout=5)
        check(t is not None and g.report["healthy"],
              f"B: CiAYN killed (SIGKILL) -> player linked directly to the output in "
              f"{(t or 0) * 1e3:.0f} ms")
        time.sleep(1.0)

        # 7. Restart after the crash, then bypass / resume.
        mark("restart after crash")
        proc, log3 = ciayn(procs, binary, work, "B3")
        g, t = wait_for(lambda g: g.targets("ciayn-val-play") == {"ciayn-audio-sink"}, 5)
        timings["restart after crash"] = t
        check(t is not None and g.report["healthy"],
              f"B: restart after crash -> routed through CiAYN again in {(t or 0) * 1e3:.0f} ms")
        time.sleep(1.0)
        mark("bypass on")
        cr.set_bypass(True, quiet=True)
        g, t = wait_for(lambda g: g.targets("ciayn-val-play") == {"ciayn-test-B"}, 5)
        check(t is not None and g.report["healthy"] and g.report["bypassed"],
              f"B: bypass on -> direct to the current output in {(t or 0) * 1e3:.0f} ms")
        time.sleep(1.0)
        mark("bypass off")
        cr.set_bypass(False, quiet=True)
        g, t = wait_for(lambda g: g.targets("ciayn-val-play") == {"ciayn-audio-sink"}, 5)
        check(t is not None and g.report["healthy"],
              f"B: bypass off -> through CiAYN again in {(t or 0) * 1e3:.0f} ms")

        play.wait(timeout=40)
        mark("playback end")
        time.sleep(0.3)
        procs.cleanup()

        # Continuity: the player's audio must reach some output throughout.
        r4 = pv.read_wav_f32(rec)
        a, b = r4[:, 0:2], r4[:, 2:4]
        n = len(r4)
        both = np.abs(a).sum(axis=1) + np.abs(b).sum(axis=1)
        nz = np.flatnonzero(both)
        span = both[nz[0]:nz[-1]] if len(nz) else both
        gap = longest_zero_run(span)
        MEASURED["phase_b_gap_ms"] = gap / RATE * 1e3
        print("    events (s after start): " + ", ".join(f"{e} @{t:.2f}" for e, t in events))
        print(f"    longest silent gap across all switches, stops, crash and restarts: "
              f"{gap} samples ({gap / RATE * 1e3:.1f} ms) over {len(span) / RATE:.1f} s")
        check(len(span) > 10 * RATE and gap < int(0.25 * RATE),
              "B: audio stayed on an output throughout (longest gap < 250 ms)")
        both_active = int(np.sum((np.abs(a).sum(axis=1) > 0) & (np.abs(b).sum(axis=1) > 0)))
        MEASURED["both_outputs_ms"] = both_active / RATE * 1e3
        print(f"    samples present on both test outputs at once: {both_active} "
              f"({both_active / RATE * 1e3:.1f} ms)")
        check(both_active < int(0.05 * RATE),
              "B: never audible on two outputs at once (< 50 ms overlap; no doubled playback)")
        MEASURED["timings"] = timings
    finally:
        procs.cleanup()
        # Restore the original default selection, then remove test sinks.
        if orig_configured is None:
            run(["pw-metadata", "0", "-d", "default.configured.audio.sink"])
        else:
            run(["pw-metadata", "0", "default.configured.audio.sink", json.dumps(orig_configured),
                 "Spa:String:JSON"])
        for s_ in sinks.values():
            s_.destroy()
        g, t = wait_for(lambda g: g.default_sink() == orig_sink, 5)
        after = default_metadata()
        check(t is not None and after.get("default.configured.audio.sink") == orig_configured,
              f"B: RESTORED default output = {g.default_sink()} (original {orig_sink}); "
              f"configured default = {after.get('default.configured.audio.sink')} "
              f"(original {orig_configured})")
        # WirePlumber persists configured defaults, and rewrites the file
        # (possibly empty) shortly after the restore: settle twice.
        for _ in range(2):
            time.sleep(2.0)
            state_after = open(state_file).read() if os.path.exists(state_file) else None
            # If the file did not exist before and now holds nothing but test
            # entries (or nothing), remove it again.
            if state_before is None and state_after is not None:
                keys = [l for l in state_after.splitlines() if "=" in l]
                if all("ciayn-test-" in l for l in keys):
                    os.remove(state_file)
                    state_after = None
            elif state_before is not None and state_after != state_before:
                with open(state_file, "w") as f:
                    f.write(state_before)
                state_after = open(state_file).read()
        check(state_after == state_before,
              "B: WirePlumber default-nodes state file restored to its original state "
              f"({'absent' if state_before is None else 'original content'})")
        MEASURED["state_file"] = (state_before, state_after)
        guardian.dismiss()
        print(f"    WirePlumber default-nodes state file after the test: "
              f"{'unchanged' if state_after == state_before else repr(state_after)}")


# ---------------------------------------------------------------- phase C

def routing_cli(*args):
    r = subprocess.run([sys.executable, "-I", os.path.join(HERE, "ciayn-routing"), *args],
                       capture_output=True, text=True, timeout=30)
    return r.returncode, r.stdout + r.stderr


def phase_c(binary, work):
    """The real ciayn-routing CLI with a transient systemd user unit, restricted
    to a test sink (--target-sink), so no other audio is affected."""
    print("\n== Phase C: ciayn-routing CLI (transient systemd unit, restricted to a test sink)")
    default_before = Graph().default_sink()
    procs = Procs()
    sink = None
    guardian = Guardian([["systemctl", "--user", "stop", "ciayn-audio-routing.service"]])
    try:
        sink = TestSink("ciayn-test-A", 1)
        rc, out = routing_cli("--binary", binary, "enable", "--preset", "neutral", "--target-sink", "ciayn-test-A")
        g, t = wait_for(lambda g: g.id("ciayn-audio-sink") is not None, 8)
        check(rc == 0 and t is not None,
              f"C: `ciayn-routing enable` started the filter as transient unit ({out.strip().splitlines()[-1] if out.strip() else ''})")
        play = player(procs, "ciayn-val-play", signal_file(work, "c.wav", 12.0, 0, 5), "ciayn-test-A")
        g, t = wait_for(lambda g: "ciayn-audio-sink" in g.targets("ciayn-val-play"), 5)
        rc, out = routing_cli("status", "--json")
        st = json.loads(out[out.index("{"):]) if "{" in out else {}
        check(t is not None and rc == 0 and st.get("running") and st.get("healthy")
              and st.get("transient") == "active" and st.get("streams_into_ciayn") == ["ciayn-val-play"]
              and st.get("ciayn_output_to") == ["ciayn-test-A"] and st.get("default_sink") == default_before,
              f"C: `status --json` reports routing active, transient unit active, player -> CiAYN -> "
              f"ciayn-test-A, default unchanged")
        # Single instance.
        rc, out = routing_cli("--binary", binary, "enable", "--preset", "neutral", "--target-sink", "ciayn-test-A")
        rc2, count = second_instance(binary)
        check(rc == 0 and "already running" in out and rc2 == 3 and count == 1,
              f"C: `enable` again reports 'already running'; a direct second instance exits {rc2} "
              f"(expected 3); {count} CiAYN sink")

        # Crash of the service process: systemd Restart=on-failure brings it back.
        def unit_props():
            r = run(["systemctl", "--user", "show", "ciayn-audio-routing.service",
                     "--property=MainPID,NRestarts,ActiveState"]).stdout
            return dict(l.split("=", 1) for l in r.splitlines() if "=" in l)
        before = unit_props()
        os.kill(int(before["MainPID"]), signal.SIGKILL)
        t0 = time.monotonic()
        g, t_gone = wait_for(lambda g: g.targets("ciayn-val-play") == {"ciayn-test-A"}, 5)
        g, t_back = wait_for(lambda g: "ciayn-audio-sink" in g.targets("ciayn-val-play")
                             and sink_targets(g, "ciayn-audio-output") == {"ciayn-test-A"}, 8)
        after = unit_props()
        MEASURED["service_restart_s"] = time.monotonic() - t0
        check(t_gone is not None and t_back is not None and after.get("ActiveState") == "active"
              and after.get("MainPID") not in ("0", before["MainPID"])
              and int(after.get("NRestarts", 0)) == int(before.get("NRestarts", 0)) + 1
              and g.report["healthy"],
              f"C: service process SIGKILLed -> direct routing in {(t_gone or 0) * 1e3:.0f} ms, "
              f"systemd restarted it (Restart=on-failure, NRestarts {after.get('NRestarts')}, "
              f"PID {before['MainPID']} -> {after.get('MainPID')}); routed through CiAYN again "
              f"{MEASURED['service_restart_s']:.1f} s after the crash")

        rc, _ = routing_cli("bypass", "on")
        g, t = wait_for(lambda g: g.targets("ciayn-val-play") == {"ciayn-test-A"}, 5)
        rc2, out = routing_cli("status")
        check(rc == 0 and t is not None and "bypassed" in out,
              "C: `bypass on` routes the player directly; status shows 'bypassed'")
        rc, _ = routing_cli("bypass", "off")
        g, t = wait_for(lambda g: "ciayn-audio-sink" in g.targets("ciayn-val-play"), 5)
        check(rc == 0 and t is not None, "C: `bypass off` routes through CiAYN again")
        routing_cli("bypass", "on")
        old_main = Graph().id("ciayn-audio-sink")
        rc, out = routing_cli("disable")
        g, t = wait_for(lambda g: g.id("ciayn-audio-sink") is None
                        and g.targets("ciayn-val-play") == {"ciayn-test-A"}, 8)
        check(rc == 0 and not filters_entries(old_main),
              f"C: `disable` while bypassed leaves no bypass metadata for node {old_main}")
        unit = run(["systemctl", "--user", "show", "ciayn-audio-routing.service",
                    "--property=ActiveState,LoadState"]).stdout
        check(rc == 0 and t is not None and "ActiveState=active" not in unit,
              f"C: `disable` stopped the unit; player routed directly in {(t or 0) * 1e3:.0f} ms "
              f"({' '.join(unit.split())})")
        play.wait(timeout=20)
    finally:
        routing_cli("disable")
        procs.cleanup()
        if sink:
            sink.destroy()
        guardian.dismiss()
    check(Graph().default_sink() == default_before, f"C: default output unchanged ({default_before})")


# ---------------------------------------------------------------- phase M

def fit_lr(dry_l, dry_r, mon, lag, s, n):
    """Least-squares out[lag + k] ~ a*L[k] + b*R[k] over (s, n)."""
    X = np.stack([dry_l[s:s + n], dry_r[s:s + n]], axis=1)
    y = mon[s + lag:s + lag + n]
    coef, *_ = np.linalg.lstsq(X, y, rcond=None)
    resid = float(np.max(np.abs(y - X @ coef))) if n else 0.0
    return float(coef[0]), float(coef[1]), resid


def phase_m(binary, work):
    """Non-stereo outputs (targeted filter; default untouched)."""
    print("\\n== Phase M: mono and 5.1 test outputs (targeted; default output untouched)")
    default_before = Graph().default_sink()
    layouts = {"ciayn-test-mono": ["MONO"], "ciayn-test-51": ["FL", "FR", "FC", "LFE", "RL", "RR"]}
    rng = np.random.default_rng(31)
    sig = np.zeros((int(3.5 * RATE), 2))
    sig[RATE // 2:, 0] = rng.uniform(-0.2, 0.2, len(sig) - RATE // 2)
    sig[RATE // 2:, 1] = rng.uniform(-0.2, 0.2, len(sig) - RATE // 2)
    wav = os.path.join(work, "m_lr.wav")
    pv.write_wav_f32(wav, sig, RATE)
    results = {}
    for name, chans in layouts.items():
        procs = Procs()
        sink = None
        try:
            sink = TestSink(name, 1, " ".join(chans))
            ciayn(procs, binary, work, f"M_{name}", "neutral", name)
            play = player(procs, "ciayn-val-play", wav, name)
            rec = os.path.join(work, f"rec_M_{name}.wav")
            ok = recorder_aux(procs, "ciayn-val-rec", rec,
                              ["ciayn-val-play:output_FL", "ciayn-val-play:output_FR"]
                              + [f"{name}:monitor_{c}" for c in chans])
            g, t = wait_for(lambda g: "ciayn-audio-sink" in g.targets("ciayn-val-play")
                            and sink_targets(g, "ciayn-audio-output") == {name}, 5)
            links = sorted(
                (o["info"].get("output-port-id"), o["info"].get("input-port-id")) for o in g.d
                if o.get("type", "").endswith(":Link") and o.get("info")
                and o["info"].get("output-node-id") == g.id("ciayn-audio-output"))
            ports = {o["id"]: o["info"]["props"].get("port.name") for o in g.d
                     if o.get("type", "").endswith(":Port") and o.get("info")}
            port_links = [f"{ports.get(a)}->{ports.get(b)}" for a, b in links]
            print(f"    {name}: CiAYN output port links: {port_links}")
            check(ok and t is not None and g.report["healthy"],
                  f"M {name}: player -> CiAYN -> {name} ({' '.join(chans)}); graph healthy")
            play.wait(timeout=30)
            time.sleep(0.3)
            procs.cleanup()
            r = pv.read_wav_f32(rec)
            dl, dr = r[:, 0], r[:, 1]
            s0 = int(np.flatnonzero(dl)[0])
            n = int(2.0 * RATE)
            per = {}
            for k, c in enumerate(chans):
                mon = r[:, 2 + k]
                if not np.any(mon):
                    per[c] = (0.0, 0.0, 0.0)
                    continue
                lag, _ = pv.find_lag(dl[s0:s0 + n] + dr[s0:s0 + n], mon[s0:s0 + n + 4 * 8192],
                                     max_lag=4 * 8192)
                per[c] = fit_lr(dl, dr, mon, lag, s0, n)
            results[name] = per
            print(f"    {name}: per channel a*L + b*R (max residual): " + ", ".join(
                f"{c}={a:+.3f}L{b:+.3f}R (res {e:.1e})" for c, (a, b, e) in per.items()))
        finally:
            procs.cleanup()
            if sink:
                sink.destroy()
    MEASURED["nonstereo"] = {k: {c: [round(x, 4) for x in v] for c, v in d.items()}
                             for k, d in results.items()}
    mono = results.get("ciayn-test-mono", {}).get("MONO", (0, 0, 1))
    check(mono[0] > 0.2 and mono[1] > 0.2 and mono[2] < 1e-3,
          f"M: mono output carries a mix of BOTH channels ({mono[0]:.3f} L + {mono[1]:.3f} R)")
    s51 = results.get("ciayn-test-51", {})
    fl, fr = s51.get("FL", (0, 0, 1)), s51.get("FR", (0, 0, 1))
    check(abs(fl[0] - 1) < 1e-3 and abs(fl[1]) < 1e-3 and abs(fr[1] - 1) < 1e-3 and abs(fr[0]) < 1e-3,
          f"M: 5.1 output: front L/R carry the processed L/R unchanged "
          f"(FL={fl[0]:.3f}L{fl[1]:+.3f}R, FR={fr[0]:.3f}L{fr[1]:+.3f}R)")
    check(Graph().default_sink() == default_before, f"M: default output unchanged ({default_before})")


# ---------------------------------------------------------------- phase D

PRIVATE_CONF = """
context.properties = {{
    core.daemon = true
    core.name = {name}
    support.dbus = false
    mem.allow-mlock = false
    log.level = 2
    default.clock.rate = 48000
}}
context.spa-libs = {{
    audio.convert.* = audioconvert/libspa-audioconvert
    support.*       = support/libspa-support
}}
context.modules = [
    {{ name = libpipewire-module-protocol-native }}
    {{ name = libpipewire-module-client-node }}
    {{ name = libpipewire-module-adapter }}
    {{ name = libpipewire-module-metadata }}
    {{ name = libpipewire-module-spa-node-factory }}
]
context.objects = [
    {{ factory = spa-node-factory
       args = {{ factory.name = support.node.driver node.name = {name}-driver
                 priority.driver = 20000 }} }}
]
"""


def phase_d(binary, work):
    """Lost PipeWire server -> exit 1 (systemd Restart=on-failure applies)."""
    print("\\n== Phase D: private PipeWire daemon killed under ciayn-audio (real PipeWire untouched)")
    name = f"ciayn-private-{os.getpid()}"
    conf = os.path.join(work, "private-pipewire.conf")
    with open(conf, "w") as f:
        f.write(PRIVATE_CONF.format(name=name))
    env = dict(os.environ, PIPEWIRE_CORE=name)
    socket = os.path.join(os.environ.get("XDG_RUNTIME_DIR", "/run/user/%d" % os.getuid()), name)
    daemon = ciayn_p = None
    real_before = Graph().id("ciayn-audio-sink")
    try:
        daemon = subprocess.Popen(["pipewire", "-c", conf], env=env, stdout=subprocess.DEVNULL,
                                  stderr=open(os.path.join(work, "private-pipewire.log"), "w"),
                                  preexec_fn=child_setup())
        t0 = time.monotonic()
        while not os.path.exists(socket) and time.monotonic() - t0 < 5:
            time.sleep(0.05)
        check(os.path.exists(socket) and daemon.poll() is None,
              f"D: private PipeWire daemon running on its own socket {name}")
        log = os.path.join(work, "ciayn_D.log")
        ciayn_p = subprocess.Popen([binary, "--smart"], env=dict(os.environ, PIPEWIRE_REMOTE=name),
                                   stdout=open(log, "w"), stderr=subprocess.STDOUT,
                                   preexec_fn=child_setup())
        t0 = time.monotonic()
        connected = False
        while time.monotonic() - t0 < 5 and not connected and ciayn_p.poll() is None:
            text = open(log).read()
            # No session manager here, so the streams stay "connecting" (no
            # format negotiation); the core connection itself is established.
            connected = ("Capture (sink) stream: connecting" in text
                         and "Playback (output) stream: connecting" in text
                         and "Cannot connect" not in text)
            time.sleep(0.1)
        time.sleep(1.0)
        check(connected and ciayn_p.poll() is None and Graph().id("ciayn-audio-sink") == real_before,
              "D: ciayn-audio --smart connected to the private daemon (core connected, streams "
              "created; no CiAYN node in the real graph) and stays running")
        daemon.kill()
        daemon.wait(timeout=5)
        t0 = time.monotonic()
        try:
            rc = ciayn_p.wait(timeout=5)
        except subprocess.TimeoutExpired:
            rc = None
        dt = time.monotonic() - t0
        text = open(log).read()
        MEASURED["server_loss_exit_s"] = dt
        check(rc == 1 and "Lost the connection to the PipeWire server" in text,
              f"D: PipeWire server killed -> ciayn-audio exits with status {rc} after {dt * 1e3:.0f} ms "
              f"(status 1 = failure, so systemd Restart=on-failure restarts it)")
    finally:
        for p_ in (ciayn_p, daemon):
            if p_ is not None and p_.poll() is None:
                p_.kill()
                p_.wait()
        if daemon is None or daemon.poll() is not None:
            for suffix in ("", ".lock", "-manager", "-manager.lock"):
                try:
                    os.remove(socket + suffix)
                except OSError:
                    pass


def startup_guard():
    """Refuses to run on top of leftovers of an earlier hard-killed run."""
    g = Graph()
    left = sorted(str(p.get("node.name")) for p in g.nodes.values()
                  if str(p.get("node.name", "")).startswith(("ciayn-test", "ciayn-val", "ciayn-audio")))
    configured = default_metadata().get("default.configured.audio.sink")
    cname = configured.get("name") if isinstance(configured, dict) else str(configured or "")
    unit = run(["systemctl", "--user", "show", "ciayn-audio-routing.service",
                "--property=ActiveState"]).stdout.strip()
    problems = []
    if left:
        problems.append(f"leftover nodes {left}: pkill -x pw-cli; pkill -f 'ciayn-audio --smart'")
    if cname.startswith("ciayn-"):
        problems.append(f"default selection points at test node {cname}: "
                        "pw-metadata 0 -d default.configured.audio.sink  (or wpctl set-default <id>)")
    if unit == "ActiveState=active":
        problems.append("transient unit active: systemctl --user stop ciayn-audio-routing.service")
    for p_ in problems:
        print("Leftover from an earlier run - recover with: " + p_)
    return not problems


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    binary, work = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    os.makedirs(work, exist_ok=True)
    phases = next((a.split("=", 1)[1] for a in sys.argv if a.startswith("--phases=")), "AMBCD")
    if "--no-default-switch" in sys.argv:
        phases = phases.replace("B", "")
    # M19: every phase moved to a private PipeWire + WirePlumber. Phases A, M
    # and B start `ciayn-audio --smart`, which creates CiAYN's lingering gate;
    # phase C used the removed transient routing unit (--target-sink); phase
    # D ran the engine with the real XDG_RUNTIME_DIR (its locks and socket
    # stayed there) on a minimal daemon that cannot provide the gate. They
    # run, with the same measurements and the M19 fail-closed assertions, in
    # tests/live/validation_private.py, which imports the helpers from this
    # file. Nothing runs here, and the real session is not queried.
    print(f"phases {phases} run on a private PipeWire + WirePlumber since M19: "
          f"tests/live/validation_private.py <ciayn-audio> <ciayn-presets> <work dir> --phases={phases}")
    return 2


if __name__ == "__main__":
    sys.exit(main())
