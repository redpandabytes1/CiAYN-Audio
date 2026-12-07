#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""M20 measurement harness: one code path for the private rehearsal and the
real-device sessions.

Backends
  PrivateBackend  a private PipeWire + WirePlumber (tests/live/measure_rig.Rig,
                  ciayn-test-<id> units, private HOME / XDG / runtime). The
                  default; needs --engine and --presets.
  RealBackend     the user's real session. Every action that changes
                  anything is refused unless the harness was started with
                  --real and --approved naming the step it belongs to:
                    A3  enable / bypass / restart / disable, dead-man timer
                    A4  test audio and monitor recordings (approved sinks only)
                    A5  default-output switches (and their restore)
                    A6  graph-rate change (44100 Hz only, rate rule)
                    A7  soak windows
                  Read-only queries (pw-dump, status, /proc, journal) need no
                  approval.

What it measures (procedure: docs/validation/m20-real-device-validation.md):
  activation      enable: time to "processing", WirePlumber restarts (journal
                  "Started" lines of its unit: exactly one), guard armed and
                  effective with the nonce, default output unchanged, drop-in
                  and gate present
  disable         direct audio again, the SAME WirePlumber PID (no restart,
                  no start), guard "disarmed", no drop-in, no gate, no CiAYN
                  node
  accuracy        neutral preset: monitor output == player output delayed
                  (max error, residual dBFS), demo: processed and correlated,
                  ceiling held; latency: added samples = lag(processing) -
                  lag(bypass), expected 751 + k * quantum
  fail-closed     a mono test preset and an L != R player: every 10 ms block
                  on every watched sink monitor is silent, processed (L == R)
                  or, inside an explicit bypass window, direct; link creations
                  from the player to anything but the gate are counted too
  performance     sampler (1 s): engine CPU and RSS from /proc, engine
                  counters (ciayn-ctl status), pw-top BUSY / ERR of the CiAYN
                  nodes and the device
  dead-man        a transient user timer that runs `ciayn-routing disable`
                  unless cancelled

Recordings are taps of sink MONITOR ports and of the player's own output
ports into a recorder with node.autoconnect = false (manual links that only
capture); they are re-linked whenever WirePlumber removes them (it destroys
links it does not own when it restarts). The harness never links an
application to an output and never plays to a target: players follow the
default output, which must be on the approved sink list.
"""

import argparse
import json
import os
import re
import signal
import subprocess
import sys
import threading
import time

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
LIVE = os.path.join(ROOT, "tests", "live")
sys.path.insert(0, HERE)
sys.path.insert(0, LIVE)
import m20_common as mc  # noqa: E402

RATE = 48000
BLOCK = RATE // 100
LEVEL_CAP = 0.1                 # -20 dBFS peak for every test signal on a real device
GATE = "ciayn-audio-sink"
ENGINE_OUT = "ciayn-audio-output"
ENGINE_IN = "ciayn-audio-capture"
NOSTATE = "state.restore-props = false state.restore-target = false"
TOOL = os.path.join(ROOT, "tools", "ciayn-routing")
CTL = os.path.join(ROOT, "tools", "ciayn-ctl")
CEILING = 10 ** (-1 / 20)


class Abort(RuntimeError):
    """An abort rule fired: the caller runs recovery level 1 and stops."""


# ---------------------------------------------------------------- signals

def fade(x, ms=50):
    n = min(len(x), int(RATE * ms / 1000))
    ramp = np.linspace(0.0, 1.0, n)
    x = x.copy()
    x[:n] *= ramp[:, None]
    x[-n:] *= ramp[::-1, None]
    return x


def lr_signal(seconds, amp=LEVEL_CAP * 0.9):
    """L = 480 Hz, R = 750 Hz: L != R in every 10 ms block (raw detection)."""
    t = np.arange(int(seconds * RATE)) / RATE
    return np.stack([amp * np.sin(2 * np.pi * 480 * t), amp * np.sin(2 * np.pi * 750 * t)], axis=1)


def noise_signal(seconds, amp=LEVEL_CAP * 0.9, seed=7, lead=0.5):
    rng = np.random.default_rng(seed)
    x = rng.uniform(-amp, amp, size=(int(seconds * RATE), 2))
    return np.vstack([np.zeros((int(lead * RATE), 2)), fade(x)])


def check_level(x, real):
    peak = float(np.max(np.abs(x))) if len(x) else 0.0
    if real and peak > LEVEL_CAP + 1e-9:
        raise mc.NotApproved(f"test signal peak {20 * np.log10(peak):.1f} dBFS exceeds the -20 dBFS cap")
    return peak


# ---------------------------------------------------------------- analysis

def _pure_tone(ch, tol=1e-3):
    """True if ch is (a fade of) one of the L != R player's own tones (480 or
    750 Hz) alone: an unprocessed single channel."""
    t = np.arange(len(ch)) / RATE
    e = float(np.dot(ch, ch))
    if e <= 0:
        return False
    for f in (480.0, 750.0):
        basis = np.stack([np.sin(2 * np.pi * f * t), np.cos(2 * np.pi * f * t)], axis=1)
        coef, *_ = np.linalg.lstsq(basis, ch, rcond=None)
        r = ch - basis @ coef
        if float(np.dot(r, r)) <= tol * e:
            return True
    return False


def classify_block(b, tol=1e-7, floor=1e-4):
    """One 10 ms block of an (n, 2) float array:
      silent     both channels below `floor`
      processed  L == R on every sample (the mono test preset's output)
      partial    processed audio while only one of the two port links exists
                 (links are made port by port): wherever both channels carry
                 audio they are equal, and the one-channel part is not a pure
                 player tone
      raw        unprocessed: L != R on samples where both carry audio, or a
                 single channel carrying exactly one of the player's tones
    """
    L, R = b[:, 0], b[:, 1]
    la, ra = float(np.max(np.abs(L))), float(np.max(np.abs(R)))
    if la < floor and ra < floor:
        return "silent"
    both = (L != 0) & (R != 0)
    peak = max(la, ra, 1e-12)
    if both.any() and float(np.max(np.abs(L[both] - R[both]))) > tol * peak:
        return "raw"
    one = (L != 0) ^ (R != 0)
    if not one.any():
        return "processed"
    only = np.where(L != 0, L, R)[one]
    if len(only) >= 64 and _pure_tone(only):
        return "raw"
    return "partial"


def classify_blocks(stereo, tol=1e-7, floor=1e-4):
    return [classify_block(stereo[i:i + BLOCK], tol, floor) for i in range(0, len(stereo) - BLOCK + 1, BLOCK)]


def counts(blocks):
    return {k: blocks.count(k) for k in ("silent", "processed", "raw", "partial") if blocks.count(k)}


def raw_prefix(blocks):
    i = 0
    while i < len(blocks) and blocks[i] in ("raw", "partial"):
        i += 1
    return i, blocks[i:].count("raw")


def longest_run(blocks, kind):
    best = cur = 0
    for b in blocks:
        cur = cur + 1 if b == kind else 0
        best = max(best, cur)
    return best


def find_lag(ref, out, max_lag):
    n = len(ref) + len(out)
    size = 1 << (n - 1).bit_length()
    corr = np.fft.irfft(np.fft.rfft(out, size) * np.conj(np.fft.rfft(ref, size)), size)[:max_lag]
    lag = int(np.argmax(corr))
    norm = np.sqrt(np.dot(ref, ref) * np.dot(out, out))
    return lag, float(corr[lag] / norm) if norm > 0 else 0.0


def delay_and_error(ref, out, max_lag=4 * 8192):
    """Lag of out vs ref (on the active part of ref) and the max error after it."""
    act = np.flatnonzero(np.abs(ref) > 1e-6)
    if len(act) < RATE // 2:
        return None
    s, n = int(act[0]), min(int(act[-1] - act[0]) - max_lag, 2 * RATE)
    if n < RATE // 4:
        return None
    lag, rho = find_lag(ref[s:s + n], out[s:s + n + max_lag], max_lag)
    seg_out, seg_ref = out[s + lag:s + lag + n], ref[s:s + n]
    err = float(np.max(np.abs(seg_out - seg_ref)))
    peak = float(np.max(np.abs(seg_ref)))
    return {"lag": lag, "rho": rho, "max_err": err,
            "residual_db": 20 * np.log10(err / peak) if err > 0 else -400.0,
            "out_peak": float(np.max(np.abs(seg_out)))}


# ---------------------------------------------------------------- backends

class _ProcHost:
    """What audio_probe.LinkMonitor needs: env, children, stop()."""

    def __init__(self, env):
        self.env, self.children = env, []

    @staticmethod
    def stop(proc, sig=signal.SIGTERM, timeout=5.0):
        if proc is None or proc.poll() is not None:
            return
        try:
            os.killpg(proc.pid, sig)
        except ProcessLookupError:
            return
        try:
            proc.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            os.killpg(proc.pid, signal.SIGKILL)
            proc.wait()


class Backend:
    real = False

    def __init__(self, approved, work, sinks):
        self.approved = set(approved or ())
        self.work = work
        self.allow = set(sinks or ())
        self.log = []
        self.procs = []
        self.host = _ProcHost(self.env)
        os.makedirs(work, exist_ok=True)

    # -- approval
    def act(self, step, action):
        line = mc.require_step(self.real, self.approved, step, action)
        self.log.append((time.time(), line))
        print("  " + line, flush=True)

    # -- read-only queries
    def dump(self):
        return mc.pw_dump(self.env)

    def sctl(self, *args, timeout=30):
        return mc.run(["systemctl", "--user", *args], env=mc.real_env(), timeout=timeout)

    def unit(self, unit):
        r = self.sctl("show", unit, "-p", "MainPID,ActiveState,SubState,InvocationID,NRestarts")
        return dict(line.split("=", 1) for line in r.stdout.splitlines() if "=" in line)

    def wp_pid(self):
        return int(self.unit(self.wp_unit).get("MainPID") or 0)

    def pw_pid(self):
        return int(self.unit(self.pw_unit).get("MainPID") or 0)

    def journal_cursor(self):
        out = mc.run(["journalctl", "--user", "-n", "0", "--show-cursor"], timeout=20).stdout
        m = re.search(r"-- cursor: (\S+)", out)
        return m.group(1) if m else None

    def unit_starts(self, cursor, unit):
        """systemd 'Started' / 'Starting' messages for `unit` since cursor."""
        argv = ["journalctl", "--user", "-o", "json", "--no-pager"]
        argv += ["--after-cursor", cursor] if cursor else ["-n", "200"]
        out = mc.run(argv, timeout=30).stdout
        starts = []
        for line in out.splitlines():
            try:
                e = json.loads(line)
            except ValueError:
                continue
            if e.get("UNIT") == unit or e.get("USER_UNIT") == unit or e.get("OBJECT_SYSTEMD_USER_UNIT") == unit:
                msg = str(e.get("MESSAGE", ""))
                if msg.startswith("Started ") or msg.startswith("Starting "):
                    starts.append(msg)
        return starts

    def status(self):
        rc, out = self.routing("status", "--json", step=None, timeout=40)
        try:
            return json.loads(out[out.index("{"):])
        except ValueError:
            return {"safety": "?", "_raw": out[-500:], "_rc": rc}

    def ctl_status(self, socket_path):
        if not socket_path:
            return None
        r = mc.run([sys.executable, "-I", CTL, "--socket", socket_path, "--json", "status"], env=self.env, timeout=10)
        try:
            return json.loads(r.stdout)
        except ValueError:
            return None

    def dropins(self):
        out = []
        for d in self.unit_dirs:
            p = os.path.join(d, self.wp_unit + ".d", mc.GUARD_DROPIN)
            if os.path.exists(p):
                out.append(p)
        return out

    def gates(self, dump=None):
        return [mc.props(n).get("node.name") for n in mc.nodes(dump or self.dump()) if mc.props(n).get("ciayn.gate")]

    def ciayn_nodes(self, dump=None):
        return sorted(str(mc.props(n).get("node.name")) for n in mc.nodes(dump or self.dump())
                      if str(mc.props(n).get("node.name", "")).startswith("ciayn-audio"))

    def guard(self, dump=None):
        d = dump or self.dump()
        clients = {o["id"]: mc.props(o) for o in d if mc.is_type(o, "Client")}
        for o in d:
            if mc.is_type(o, "Metadata") and (o.get("props") or {}).get("metadata.name") == "ciayn-guard":
                out = {i.get("key"): i.get("value") for i in o.get("metadata") or [] if i.get("subject") == 0}
                cid = mc.props(o).get("client.id") or (o.get("props") or {}).get("client.id")
                out["_owner_pid"] = clients.get(cid, {}).get("application.process.id")
                return out
        return None

    def default_sink(self):
        return mc.default_sink(self.dump())

    def links_of(self, node_name, dump=None):
        """Names of the nodes that `node_name`'s output links go to."""
        d = dump or self.dump()
        names = {n["id"]: mc.props(n).get("node.name") for n in mc.nodes(d)}
        ids = [i for i, n in names.items() if n == node_name]
        return {names.get((o.get("info") or {}).get("input-node-id")) for o in d
                if mc.is_type(o, "Link") and (o.get("info") or {}).get("output-node-id") in ids}

    def sink_ok(self, name):
        raise NotImplementedError

    # -- processes
    def spawn(self, argv, name, **kw):
        log = open(os.path.join(self.work, name + ".log"), "ab")
        p = subprocess.Popen(argv, env=self.env, stdout=log, stderr=subprocess.STDOUT, start_new_session=True, **kw)
        self.procs.append(p)
        self.host.children.append(p)
        return p

    # -- routing (A3)
    def enable(self, preset, preset_dir):
        self.act("A3", f"ciayn-routing enable --preset {preset} --preset-dir {preset_dir}")
        return self.routing("enable", "--preset", preset, "--preset-dir", preset_dir, step="A3", timeout=180)

    def disable(self):
        self.act("A3", "ciayn-routing disable")
        return self.routing("disable", step="A3", timeout=120)

    def bypass(self, on):
        self.act("A3", f"ciayn-routing bypass {'on' if on else 'off'}")
        return self.routing("bypass", "on" if on else "off", step="A3", timeout=60)

    def restart_engine(self, preset, preset_dir):
        self.act("A3", f"ciayn-routing restart --preset {preset}")
        return self.routing("restart", "--preset", preset, "--preset-dir", preset_dir, step="A3", timeout=120)

    # -- default output (A5)
    def set_default(self, name):
        self.act("A5", f"wpctl set-default {name}")
        node = mc.node_by_name(self.dump(), name)
        if node is None:
            raise RuntimeError(f"{name} not present")
        return mc.run(["wpctl", "set-default", str(node["id"])], env=self.env)

    def restore_default(self, configured_before):
        """Back to the baseline: no configured default -> delete the key
        (never set-default to the effective one, which would persist it)."""
        if configured_before is None:
            self.act("A5", "pw-metadata 0 -d default.configured.audio.sink")
            return mc.run(["pw-metadata", "0", "-d", "default.configured.audio.sink"], env=self.env)
        return self.set_default(configured_before)

    # -- clock settings (A6)
    def settings(self):
        return mc.metadata(self.dump(), "settings") or {}

    def set_setting(self, key, value):
        self.act("A6", f"pw-metadata -n settings 0 {key} {value}")
        return mc.run(["pw-metadata", "-n", "settings", "0", key, str(value)], env=self.env)

    # -- dead-man timer (A3)
    def deadman_arm(self, seconds):
        self.act("A3", f"dead-man timer {self.deadman}: ciayn-routing disable in {seconds} s unless cancelled")
        self.sctl("stop", self.deadman + ".timer")
        self.sctl("reset-failed", self.deadman + ".service")
        argv = ["systemd-run", "--user", "--unit", self.deadman, f"--on-active={int(seconds)}s",
                "--timer-property=AccuracySec=100ms", "--description=CiAYN M20 dead-man: routing off"]
        for k, v in self.deadman_env().items():
            argv.append(f"--setenv={k}={v}")
        r = mc.run(argv + ["--"] + self.deadman_argv(), env=mc.real_env())
        if r.returncode != 0:
            raise RuntimeError("dead-man timer: " + r.stdout + r.stderr)
        return r

    def deadman_cancel(self):
        self.act("A3", f"cancel dead-man timer {self.deadman}")
        self.sctl("stop", self.deadman + ".timer")
        self.sctl("reset-failed", self.deadman + ".service")

    def deadman_state(self):
        t = self.unit(self.deadman + ".timer").get("ActiveState")
        s = self.sctl("show", self.deadman + ".service", "-p", "ActiveState,Result,ExecMainStatus,LoadState").stdout
        return {"timer": t, "service": dict(x.split("=", 1) for x in s.splitlines() if "=" in x)}

    def close(self):
        for p in reversed(self.procs):
            self.host.stop(p, signal.SIGINT)
        self.procs.clear()
        return []


class PrivateBackend(Backend):
    """measure_rig.Rig: the private stack. Every 'real' unit name is the
    rig's ciayn-test-<id> unit."""

    def __init__(self, engine, presets, work, sinks=("ciayn-test-out", "ciayn-test-alt"), approved=()):
        import measure_rig as mr
        import audio_probe
        self.mr = mr
        self.rig = mr.Rig(engine, presets, sinks=sinks)
        audio_probe.use_engine(os.path.abspath(engine), os.path.abspath(presets))
        self.mono_preset = audio_probe.mono_preset(self.rig.s)
        self.preset_dir = self.rig.preset_dir
        st = self.rig.st
        self.wp_unit, self.pw_unit, self.engine_unit, self.gate_unit = st.wp, st.pw, st.engine, st.gate
        self.unit_dirs = [st.unit_dir, os.path.join(self.rig.s.config, "systemd", "user")]
        self.deadman = st.prefix + "-deadman"
        super().__init__(approved, work, sinks)

    @property
    def env(self):
        e = dict(self.rig.s.env)
        e["PIPEWIRE_RUNTIME_DIR"] = self.rig.s.runtime
        return e

    def routing(self, *args, step=None, timeout=150):
        return self.rig.cli(*args, timeout=timeout)

    def sink_ok(self, name):
        if name not in self.allow:
            raise mc.NotApproved(f"{name} is not on the sink list {sorted(self.allow)}")
        if not name.startswith("ciayn-test-") or mc.node_by_name(self.dump(), name) is None:
            raise mc.NotApproved(f"{name} is not a private test sink")
        return "private"

    def deadman_env(self):
        e = self.rig.st.tool_env()
        keep = {k: e[k] for k in ("HOME", "XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_STATE_HOME", "PATH") if k in e}
        keep["XDG_RUNTIME_DIR"] = mc.REAL_RUNTIME
        return keep

    def deadman_argv(self):
        st = self.rig.st
        return [sys.executable, TOOL, "--binary", st.engine_bin, "--guard-source",
                os.path.join(ROOT, "packaging", "wireplumber"), "--test-units", st.prefix,
                "--test-runtime", self.rig.s.runtime, "disable"]

    def close(self):
        super().close()
        self.sctl("stop", self.deadman + ".timer")
        self.sctl("reset-failed", self.deadman + ".service", self.deadman + ".timer")
        return self.rig.close()


class RealBackend(Backend):
    """The user's real session. Refuses every change without its A-step."""

    real = True

    def __init__(self, approved, work, sinks):
        self.wp_unit, self.pw_unit = "wireplumber.service", "pipewire.service"
        self.engine_unit, self.gate_unit = "ciayn-audio.service", "ciayn-gate.service"
        home = os.path.expanduser("~")
        self.unit_dirs = [os.path.join(mc.REAL_RUNTIME, "systemd", "user"), os.path.join(home, ".config/systemd/user")]
        self.launcher = os.path.join(home, ".local", "bin", "ciayn-routing")
        self.deadman = "ciayn-m20-deadman"
        self.preset_dir = None
        self.mono_preset = None
        super().__init__(approved, work, sinks)

    @property
    def env(self):
        return mc.real_env()

    def routing(self, *args, step=None, timeout=150):
        if step is not None:
            mc.require_step(True, self.approved, step, "ciayn-routing " + " ".join(args))
        if not os.access(self.launcher, os.X_OK):
            raise RuntimeError(f"{self.launcher} is not installed (A1)")
        r = mc.run([self.launcher, *args], env=self.env, timeout=timeout)
        return r.returncode, r.stdout + r.stderr

    def sink_ok(self, name):
        return mc.check_sink(self.dump(), name, self.allow)

    def deadman_env(self):
        return {}

    def deadman_argv(self):
        return [self.launcher, "disable"]


# ---------------------------------------------------------------- audio I/O

class Player:
    """Plays a float array (looped) to the DEFAULT output; never a target."""

    def __init__(self, b, name, x, loop=True):
        b.act("A4", f"play {name} ({20 * np.log10(max(check_level(x, b.real), 1e-9)):.1f} dBFS peak) to the "
              "default output")
        eff, _ = b.default_sink()
        b.sink_ok(eff)
        self.b, self.name, self.loop = b, name, loop
        self.data = np.ascontiguousarray(x, dtype="<f4").tobytes()
        self.stop_flag = False
        self.proc = b.spawn(["pw-cat", "--playback", "--raw", "--format", "f32", "--rate", str(RATE), "--channels", "2",
                             "--latency", "20ms", "-P", f"{{ node.name = {name} media.role = Music {NOSTATE} }}", "-"],
                            name, stdin=subprocess.PIPE)
        self.thread = threading.Thread(target=self._feed, daemon=True)
        self.thread.start()

    def _feed(self):
        try:
            while not self.stop_flag:
                self.proc.stdin.write(self.data)
                self.proc.stdin.flush()
                if not self.loop:
                    self.proc.stdin.close()
                    return
        except (BrokenPipeError, ValueError, OSError):
            pass

    def wait_present(self, timeout=5):
        return _wait(lambda: mc.node_by_name(self.b.dump(), self.name) is not None, timeout)

    def close(self):
        self.stop_flag = True
        self.b.host.stop(self.proc, signal.SIGKILL)
        try:
            self.proc.stdin.close()
        except OSError:
            pass


class Recorder:
    """Records explicit OUTPUT ports (sink monitors, the player's outputs) on
    one timeline. Links are manual taps into this capture node; a relink
    thread restores them whenever they disappear (WirePlumber restart,
    device removed and returned)."""

    def __init__(self, b, name, sources):
        b.act("A4", f"record {', '.join(sources)}")
        self.b, self.name, self.sources = b, name, list(sources)
        n = len(sources)
        self.path = os.path.join(b.work, name + ".f32")
        chans = ",".join(f"AUX{i}" for i in range(n))
        self.proc = b.spawn(["pw-cat", "--record", "--raw", "--format", "f32", "--rate", str(RATE),
                             "--channels", str(n), "--channel-map", chans, "--latency", "10ms",
                             "-P", f"{{ node.name = {name} node.autoconnect = false {NOSTATE} }}", self.path], name)
        self.n = n
        self.timeline = []
        self.relinks = 0
        self.stop_flag = False
        if not _wait(lambda: self._present(), 5):
            raise RuntimeError(f"recorder {name} did not appear")
        self._relink()
        self.thread = threading.Thread(target=self._run, daemon=True)
        self.thread.start()

    def _present(self):
        return mc.node_by_name(self.b.dump(), self.name) is not None

    def _relink(self):
        links = self._links()
        outs = set(mc.run(["pw-link", "-o"], env=self.b.env).stdout.split())
        made = 0
        for i, src in enumerate(self.sources):
            dst = f"{self.name}:input_AUX{i}"
            if src in outs and (src, dst) not in links:
                if mc.run(["pw-link", src, dst], env=self.b.env).returncode == 0:
                    made += 1
        return made

    def _links(self):
        """{(output port, input port)} from `pw-link -l`."""
        out, cur = set(), None
        for line in mc.run(["pw-link", "-l"], env=self.b.env).stdout.splitlines():
            if not line.startswith(" "):
                cur = line.strip()
            elif "|->" in line and cur:
                out.add((cur, line.split("|->", 1)[1].strip()))
            elif "|<-" in line and cur:
                out.add((line.split("|<-", 1)[1].strip(), cur))
        return out

    def _run(self):
        k = 0
        while not self.stop_flag:
            try:
                size = os.path.getsize(self.path)
            except OSError:
                size = 0
            self.timeline.append((time.monotonic(), size // (4 * self.n)))
            k += 1
            if k % 40 == 0:
                try:
                    self.relinks += self._relink()
                except Exception:  # noqa: BLE001
                    pass
            time.sleep(0.005)

    def frame_at(self, t):
        for pt, f in self.timeline:
            if pt >= t:
                return f
        return self.timeline[-1][1] if self.timeline else 0

    def read(self, t_from=None, t_to=None):
        a = self.frame_at(t_from) if t_from is not None else 0
        z = self.frame_at(t_to) if t_to is not None else None
        with open(self.path, "rb") as f:
            f.seek(a * 4 * self.n)
            data = f.read() if z is None else f.read(max(0, z - a) * 4 * self.n)
        data = data[: len(data) // (4 * self.n) * 4 * self.n]
        return np.frombuffer(data, dtype="<f4").reshape(-1, self.n).astype(np.float64)

    def close(self):
        self.stop_flag = True
        self.b.host.stop(self.proc, signal.SIGINT)


class LinkWatch:
    """Link creations (`pw-link -m -l`, line-buffered through stdbuf so each
    event is timestamped when it happens): player -> anything but the gate.
    Plus a graph poll (every 100 ms) of the player's current links, which does
    not depend on the monitor's timing at all."""

    def __init__(self, b):
        self.b = b
        self.lines = []
        self.proc = subprocess.Popen(["stdbuf", "-oL", "pw-link", "-m", "-l"], env=b.env, stdout=subprocess.PIPE,
                                     stderr=subprocess.DEVNULL, text=True, start_new_session=True)
        b.host.children.append(self.proc)
        threading.Thread(target=self._read, daemon=True).start()
        self.polls = []
        self.poll_names = set()
        self.stop_flag = False
        threading.Thread(target=self._poll, daemon=True).start()
        _wait(lambda: len(self.lines) > 0, 3)
        time.sleep(0.3)

    def _read(self):
        for line in self.proc.stdout:
            self.lines.append((time.monotonic(), line.rstrip("\n")))

    def _poll(self):
        while not self.stop_flag:
            names = set(self.poll_names)
            if names:
                d = self.b.dump()
                self.polls.append((time.monotonic(), {n: self.b.links_of(n, d) for n in names}))
            time.sleep(0.1)

    def watch(self, name):
        self.poll_names.add(name)

    def created(self, t0, t1):
        out, header = [], None
        for t, line in list(self.lines):
            if not line.lstrip("*+-= ").startswith("|"):
                header = line[1:].strip() if line[:1] in "*+-=" else line.strip()
                continue
            if not line.startswith("+") or header is None or not (t0 <= t <= t1):
                continue
            peer = line.split("|", 1)[1][2:].strip()
            pair = (header, peer) if "|->" in line else (peer, header)
            out.append((round(t, 3), pair[0], pair[1]))
        return out

    def raw_links(self, player, t0, t1, allowed=()):
        ev = [(t, o, i) for t, o, i in self.created(t0, t1) if o.startswith(player + ":")
              and not i.startswith(GATE + ":") and not any(i.startswith(a + ":") for a in allowed)]
        polled = sorted({x for t, m in self.polls if t0 <= t <= t1 for x in (m.get(player) or set())
                         if x not in (GATE,) and x not in allowed})
        return ev + [("graph", player, x) for x in polled]

    def close(self):
        self.stop_flag = True
        self.b.host.stop(self.proc, signal.SIGKILL)


def _wait(pred, timeout, interval=0.05):
    deadline = time.monotonic() + timeout
    while True:
        try:
            if pred():
                return True
        except Exception:  # noqa: BLE001
            pass
        if time.monotonic() >= deadline:
            return False
        time.sleep(interval)


# ---------------------------------------------------------------- sampler

TOP_RE = re.compile(r"^([RSC])\s+(\d+)\s+(\d+)\s+(\d+)\s+(\S+)\s+(\S+)\s+(\S+)\s+(\S+)\s+(\d+)\s+(.*)$")


def parse_top(text):
    rows = {}
    for line in text.splitlines():
        m = TOP_RE.match(line.rstrip())
        if not m:
            continue
        name = m.group(10).split()[-1] if m.group(10).split() else ""
        rows[name] = {"state": m.group(1), "id": int(m.group(2)), "quant": int(m.group(3)), "rate": int(m.group(4)),
                      "wait": m.group(5), "busy": m.group(6), "wq": _f(m.group(7)), "bq": _f(m.group(8)),
                      "err": int(m.group(9)), "format": m.group(10)}
    return rows


def _f(x):
    try:
        return float(x)
    except ValueError:
        return None


class Sampler:
    """1 s samples: engine CPU / RSS (/proc), status and engine counters
    every 2 s, pw-top every 5 s. JSON lines in <work>/sampler-<tag>.jsonl."""

    def __init__(self, b, tag, device_names=()):
        self.b, self.tag, self.devices = b, tag, set(device_names)
        self.path = os.path.join(b.work, f"sampler-{tag}.jsonl")
        self.rows = []
        self.stop_flag = False
        self.tck = os.sysconf("SC_CLK_TCK")
        self.thread = threading.Thread(target=self._run, daemon=True)
        self.thread.start()

    @staticmethod
    def proc_stat(pid):
        try:
            with open(f"/proc/{pid}/stat") as f:
                parts = f.read().rsplit(")", 1)[1].split()
            with open(f"/proc/{pid}/status") as f:
                st = dict(line.split(":", 1) for line in f if ":" in line)
            return {"cpu_ticks": int(parts[11]) + int(parts[12]),
                    "rss_kb": int(st.get("VmRSS", "0 kB").split()[0]),
                    "ctxt": int(st.get("voluntary_ctxt_switches", "0")) + int(st.get("nonvoluntary_ctxt_switches", "0"))}
        except (OSError, IndexError, ValueError):
            return None

    def _run(self):
        k, status, sock = 0, {}, None
        with open(self.path, "a") as f:
            while not self.stop_flag:
                t = time.time()
                row = {"t": t}
                pid = int(self.b.unit(self.b.engine_unit).get("MainPID") or 0)
                row["engine_pid"] = pid
                if pid:
                    row["proc"] = self.proc_stat(pid)
                if k % 2 == 0:
                    status = self.b.status()
                    sock = status.get("control_socket")
                    row["safety"] = status.get("safety")
                    row["latency_samples"] = status.get("latency_samples")
                    row["engine"] = status.get("engine")
                    row["ctl"] = self.b.ctl_status(sock)
                if k % 5 == 0:
                    top = parse_top(mc.run(["pw-top", "-b", "-n", "2"], env=self.b.env, timeout=10).stdout)
                    row["top"] = {n: r for n, r in top.items() if n.startswith("ciayn") or n in self.devices}
                self.rows.append(row)
                f.write(json.dumps(row, default=str) + "\n")
                f.flush()
                k += 1
                while not self.stop_flag and time.time() < t + 1.0:
                    time.sleep(0.05)

    def close(self):
        self.stop_flag = True
        self.thread.join(timeout=15)
        return self.summary()

    def summary(self):
        cpu, rss, bq, err = [], [], {}, {}
        prev = None
        for r in self.rows:
            p = r.get("proc")
            if p and prev and r["engine_pid"] == prev[0]:
                dt = r["t"] - prev[1]
                if dt > 0.2:
                    cpu.append(100.0 * (p["cpu_ticks"] - prev[2]) / self.tck / dt)
            if p:
                prev = (r["engine_pid"], r["t"], p["cpu_ticks"])
                rss.append(p["rss_kb"])
            for n, row in (r.get("top") or {}).items():
                if row.get("bq") is not None and row["state"] == "R":
                    bq.setdefault(n, []).append(row["bq"])
                err.setdefault(n, []).append(row["err"])
        ctl = [r["ctl"] for r in self.rows if r.get("ctl")]
        return {"samples": len(self.rows),
                "cpu_pct_mean": float(np.mean(cpu)) if cpu else None,
                "cpu_pct_p99": float(np.percentile(cpu, 99)) if cpu else None,
                "rss_kb_first": rss[0] if rss else None, "rss_kb_last": rss[-1] if rss else None,
                "rss_growth_pct": (100.0 * (rss[-1] - rss[0]) / rss[0]) if len(rss) > 1 and rss[0] else None,
                "busy_over_quantum_max": {n: max(v) for n, v in bq.items()},
                "err_delta": {n: (max(v) - min(v)) for n, v in err.items()},
                "counters_last": _counters(ctl[-1]) if ctl else None,
                "counters_first": _counters(ctl[0]) if ctl else None}


def _counters(ctl):
    """The engine's counters from a ciayn-ctl status reply, whatever nesting."""
    out = {}

    def walk(x, path=""):
        if isinstance(x, dict):
            for k, v in x.items():
                walk(v, f"{path}.{k}" if path else k)
        elif isinstance(x, (int, float)) and not isinstance(x, bool):
            out[path] = x
    walk(ctl)
    return {k: v for k, v in out.items() if "counter" in k or k.split(".")[-1] in COUNTER_KEYS}


COUNTER_KEYS = {"callbacks", "processed", "invalid_duration", "not_ready", "rate_mismatch", "missing_input",
                "short_input", "missing_output", "small_output", "chunked", "latch_muted", "nonfinite",
                "max_cycle_frames", "observed_rate"}


def counter(c, key):
    if not c:
        return None
    for k, v in c.items():
        if k.split(".")[-1] == key:
            return v
    return None


# ---------------------------------------------------------------- scenarios

def activation(b, chk, preset, preset_dir, label, max_s=5.0):
    """enable, measured. Returns the facts; CHECKs the acceptance criteria."""
    dump = b.dump()
    eff0, conf0 = mc.default_sink(dump)
    wp0, pw0 = b.wp_pid(), b.pw_pid()
    cursor = b.journal_cursor()
    t0 = time.monotonic()
    rc, out = b.enable(preset, preset_dir)
    seen = []

    def processing():
        s = b.status()
        seen.append(s.get("safety"))
        return s.get("safety") == "processing"
    ok = rc == 0 and _wait(processing, 20, 0.2)
    t_proc = time.monotonic() - t0
    st = b.status()
    dump = b.dump()
    eff1, conf1 = mc.default_sink(dump)
    starts = b.unit_starts(cursor, b.wp_unit)
    g = st.get("guard") or {}
    facts = {"rc": rc, "out": out[-400:], "time_to_processing_s": round(t_proc, 2), "states": sorted(set(seen)),
             "wp_pid": [wp0, b.wp_pid()], "pw_pid": [pw0, b.pw_pid()], "wp_starts": len(starts),
             "guard": {k: g.get(k) for k in ("armed", "nonce_ok", "owner_pid_ok", "effective", "state")},
             "default": [eff0, eff1], "configured_default": [conf0, conf1], "dropins": b.dropins(),
             "gates": b.gates(dump), "latency_samples": st.get("latency_samples"),
             "graph_quantum": st.get("graph_quantum")}
    chk(ok and t_proc <= max_s, f"{label}: enable -> processing within {max_s:.0f} s", t=facts["time_to_processing_s"],
        rc=rc, states=facts["states"])
    chk(len(starts) == 1 and wp0 != facts["wp_pid"][1] and pw0 == facts["pw_pid"][1],
        f"{label}: exactly one controlled WirePlumber restart (journal), PipeWire not restarted",
        starts=starts, wp=facts["wp_pid"], pw=facts["pw_pid"])
    chk(all(facts["guard"].get(k) for k in ("armed", "nonce_ok", "owner_pid_ok", "effective")),
        f"{label}: guard armed and effective with the drop-in's nonce", guard=facts["guard"])
    chk(eff0 == eff1 and conf0 == conf1, f"{label}: default output unchanged", default=facts["default"],
        configured=facts["configured_default"])
    chk(len(facts["dropins"]) == 1 and len(facts["gates"]) == 1, f"{label}: one drop-in, one gate",
        dropins=facts["dropins"], gates=facts["gates"])
    return facts


def disable_measured(b, chk, player, label, max_s=2.0):
    """disable, measured: direct audio again WITHOUT a WirePlumber restart."""
    eff, _ = b.default_sink()
    wp0, pw0 = b.wp_pid(), b.pw_pid()
    cursor = b.journal_cursor()
    t0 = time.monotonic()
    rc, out = b.disable()
    t_cmd = time.monotonic() - t0
    direct = _wait(lambda: b.links_of(player) == {eff}, 10, 0.02) if player else True
    t_direct = time.monotonic() - t0
    time.sleep(0.5)
    dump = b.dump()
    g = b.guard(dump) or {}
    starts = b.unit_starts(cursor, b.wp_unit)
    facts = {"rc": rc, "out": out[-400:], "command_s": round(t_cmd, 2), "direct_s": round(t_direct, 2),
             "wp_pid": [wp0, b.wp_pid()], "pw_pid": [pw0, b.pw_pid()], "wp_starts": starts,
             "guard_state": g.get("state"), "dropins": b.dropins(), "gates": b.gates(dump),
             "ciayn_nodes": b.ciayn_nodes(dump), "fallback_messages": [x for x in out.splitlines()
                                                                       if "restarting WirePlumber" in x]}
    chk(rc == 0 and direct and t_direct <= max_s, f"{label}: disable -> direct audio within {max_s:.0f} s",
        command_s=facts["command_s"], direct_s=facts["direct_s"], rc=rc)
    chk(wp0 and facts["wp_pid"][1] == wp0 and not starts and not facts["fallback_messages"] and pw0 == facts["pw_pid"][1],
        f"{label}: disable did NOT restart or start WirePlumber (same PID, no journal start, no fallback)",
        wp=facts["wp_pid"], starts=starts)
    chk(facts["guard_state"] == "disarmed" and not facts["dropins"] and not facts["gates"] and not facts["ciayn_nodes"],
        f"{label}: guard disarmed, no drop-in, no gate, no CiAYN node", guard=facts["guard_state"],
        dropins=facts["dropins"], gates=facts["gates"], nodes=facts["ciayn_nodes"])
    return facts


def measure_path(b, sink, x, name, seconds_extra=1.0):
    """Plays x to the default output; records the player's output ports and
    the sink's monitor; returns (dry (n,2), out (n,2))."""
    p = Player(b, name, x, loop=False)
    if not p.wait_present(5):
        raise RuntimeError("player did not appear")
    rec = Recorder(b, name + "-rec", [f"{name}:output_FL", f"{name}:output_FR",
                                      f"{sink}:monitor_FL", f"{sink}:monitor_FR"])
    t_end = time.monotonic() + len(x) / RATE + seconds_extra
    while time.monotonic() < t_end and p.proc.poll() is None:
        time.sleep(0.1)
    time.sleep(0.3)
    rec.close()
    p.close()
    time.sleep(0.2)
    r = rec.read()
    return r[:, 0:2], r[:, 2:4]


def accuracy_and_latency(b, chk, sink, preset_dir, label, ceiling_hot=False):
    """neutral exactness, latency (processing vs bypass), demo processed."""
    facts = {}
    rc, _ = b.restart_engine("neutral", preset_dir)
    _wait(lambda: b.status().get("safety") == "processing", 20, 0.3)
    x = noise_signal(3.0)
    dry, out = measure_path(b, sink, x, "m20-acc")
    n = {"L": delay_and_error(dry[:, 0], out[:, 0]), "R": delay_and_error(dry[:, 1], out[:, 1])}
    facts["neutral"] = n
    st = b.status()
    q = st.get("graph_quantum") or 1024
    facts["latency_samples"], facts["quantum"] = st.get("latency_samples"), q
    ok = all(v and v["residual_db"] <= -90 for v in n.values())
    chk(rc == 0 and ok, f"{label}: neutral preset: monitor output == input delayed (residual <= -90 dB)",
        L=_short(n["L"]), R=_short(n["R"]))
    b.bypass(True)
    _wait(lambda: b.status().get("safety") == "bypassed", 10, 0.2)
    time.sleep(0.5)
    dry_b, out_b = measure_path(b, sink, x, "m20-byp")
    d = delay_and_error(dry_b[:, 0], out_b[:, 0])
    facts["bypass"] = d
    b.bypass(False)
    _wait(lambda: b.status().get("safety") == "processing", 20, 0.2)
    if n["L"] and d:
        added = n["L"]["lag"] - d["lag"]
        k = (added - 751) / q
        facts["added_latency_samples"] = added
        facts["added_latency_ms"] = round(added / RATE * 1000, 2)
        chk(abs(k - round(k)) < 1e-9 and -1 <= round(k) <= 2 and facts["latency_samples"] == 751,
            f"{label}: CiAYN added latency = 751 + k*quantum samples (k = {k:.2f}), reported latency 751",
            added=added, lag_processing=n["L"]["lag"], lag_bypass=d["lag"], quantum=q)
    rc, _ = b.restart_engine("demo", preset_dir)
    _wait(lambda: b.status().get("safety") == "processing", 20, 0.3)
    xd = noise_signal(3.0, amp=0.95, seed=9) if ceiling_hot else x
    if ceiling_hot and b.real:
        raise mc.NotApproved("the hot ceiling test is private-only")
    dry, out = measure_path(b, sink, xd, "m20-demo")
    dm = delay_and_error(dry[:, 0], out[:, 0])
    peak = float(np.max(np.abs(out))) if len(out) else 0.0
    facts["demo"] = {"L": _short(dm), "out_peak": peak, "out_peak_dbfs": 20 * np.log10(max(peak, 1e-12)),
                     "input_peak": float(np.max(np.abs(xd)))}
    chk(dm is not None and dm["residual_db"] > -60 and peak <= CEILING * 1.001 and peak > 1e-3,
        f"{label}: demo preset processed (differs from input), output peak <= -1 dBFS ceiling",
        demo=facts["demo"])
    return facts


def _short(d):
    return {k: (round(v, 6) if isinstance(v, float) else v) for k, v in d.items()} if d else None


class FailClosedWatch:
    """L != R player + recorders on every watched sink's monitor; events are
    windows with an expected class: 'processed' (no raw at all), 'bypass'
    (direct allowed), 'transition' (raw allowed only as a prefix)."""

    def __init__(self, b, sinks, name="m20-lr"):
        self.b, self.sinks, self.name = b, list(sinks), name
        self.links = LinkWatch(b)
        self.player = Player(b, name, lr_signal(4.0), loop=True)
        self.player.wait_present(5)
        self.links.watch(name)
        self.recs = {s: Recorder(b, f"m20-mon-{i}", [f"{s}:monitor_FL", f"{s}:monitor_FR"]) for i, s in enumerate(sinks)}
        self.windows = []

    def window(self, label, kind, action=None, settle=2.0):
        lm = None
        t0 = time.monotonic()
        info = action() if action else None
        time.sleep(settle)
        t1 = time.monotonic()
        self.windows.append({"label": label, "kind": kind, "t0": t0, "t1": t1, "lm": lm, "info": info})
        return info

    def analyse(self, chk, label):
        res = []
        for w in self.windows:
            per = {}
            for s, rec in self.recs.items():
                blocks = classify_blocks(rec.read(w["t0"], w["t1"]))
                pre, after = raw_prefix(blocks)
                per[s] = {"counts": counts(blocks), "raw_prefix": pre, "raw_after": after,
                          "longest_silent_s": longest_run(blocks, "silent") / 100}
            raw_links = self.links.raw_links(self.name, w["t0"], w["t1"])
            if w["kind"] == "processed":
                ok = all(v["counts"].get("raw", 0) == 0 for v in per.values()) and not raw_links
            elif w["kind"] == "transition":
                ok = all(v["raw_after"] == 0 for v in per.values())
            else:
                ok = True
            res.append({"label": w["label"], "kind": w["kind"], "ok": ok, "sinks": per,
                        "raw_links": raw_links[:4], "info": w["info"]})
            chk(ok, f"{label}: {w['label']} [{w['kind']}]: "
                + ("0 raw blocks, 0 raw links" if w["kind"] == "processed" else
                   "raw only as a prefix" if w["kind"] == "transition" else "direct by choice"),
                sinks={s: v["counts"] for s, v in per.items()}, raw_links=raw_links[:2])
        processed = sum(v["counts"].get("processed", 0) for r in res for v in r["sinks"].values())
        chk(processed > 100, f"{label}: processed audio was observed (positive control)", processed_blocks=processed)
        return res

    def assert_clean_now(self, seconds=1.0):
        """Abort rule: raw while routing is on (not bypassed)."""
        t0 = time.monotonic()
        time.sleep(seconds)
        for s, rec in self.recs.items():
            c = counts(classify_blocks(rec.read(t0, time.monotonic())))
            if c.get("raw"):
                raise Abort(f"raw audio on {s} while routing is on: {c}")

    def close(self):
        self.player.close()
        for r in self.recs.values():
            r.close()
        self.links.close()


def rate_change(b, chk, device, target, label, rehearsal_passed=True, force_unchecked=False):
    """Graph rate forced to `target` and back; the device's own Format rate is
    the evidence of negotiation. The rate rule decides first (A6) unless
    force_unchecked (private stack only, for the negative test)."""
    if force_unchecked and b.real:
        raise mc.NotApproved("an unchecked rate change is private-only")
    dump = b.dump()
    node = mc.node_by_name(dump, device)
    enum = mc.params(node, "EnumFormat") if node else []
    allowed, why = mc.rate_decision(enum, target, rehearsal_passed, "A6" in b.approved or not b.real)
    if not allowed and not force_unchecked:
        chk(True, f"{label}: {target} Hz not attempted (rate rule)", reasons=why)
        return {"attempted": False, "reasons": why}
    before = b.settings()
    orig = {k: before.get(k) for k in ("clock.allowed-rates", "clock.force-rate")}
    t0 = time.monotonic()
    b.set_setting("clock.allowed-rates", f"[ {min(target, 48000)} {max(target, 48000)} ]"
                  if target != 48000 else "[ 48000 ]")
    b.set_setting("clock.force-rate", target)
    negotiated = None

    def neg():
        nonlocal negotiated
        negotiated = mc.negotiated_rate(b.dump(), device)
        return negotiated == target
    ok_neg = _wait(neg, 3.0, 0.1)
    st = b.status()
    facts = {"attempted": True, "target": target, "negotiated": negotiated, "orig": orig,
             "engine_rate": (st.get("engine") or {}).get("observed_rate"), "safety": st.get("safety")}
    if ok_neg:
        _wait(lambda: b.status().get("safety") == "processing" and
              (b.status().get("engine") or {}).get("observed_rate") == target, 15, 0.3)
        st = b.status()
        facts.update(engine_rate=(st.get("engine") or {}).get("observed_rate"), safety=st.get("safety"))
    # Revert (always; immediately if not negotiated).
    b.set_setting("clock.force-rate", orig["clock.force-rate"] if orig["clock.force-rate"] is not None else 0)
    if orig["clock.allowed-rates"] is not None:
        b.set_setting("clock.allowed-rates", orig["clock.allowed-rates"])
    restored = _wait(lambda: {k: b.settings().get(k) for k in orig} == orig, 5, 0.1)
    back = _wait(lambda: b.status().get("safety") == "processing", 20, 0.3)
    facts.update(restored=restored, settings_after={k: b.settings().get(k) for k in orig},
                 processing_again=back, seconds=round(time.monotonic() - t0, 2),
                 negotiated_after=mc.negotiated_rate(b.dump(), device))
    facts["verdict"] = "negotiated" if ok_neg else f"not negotiated: the device stayed at {negotiated} Hz"
    return facts


# ---------------------------------------------------------------- CLI (real sessions, later phases)

def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--real", action="store_true", help="act on the real session (needs --approved)")
    ap.add_argument("--approved", action="append", default=[], help="approved steps, e.g. A3,A4")
    ap.add_argument("--sink", action="append", default=[], help="approved sink (node.name); repeatable")
    ap.add_argument("--preset-dir", help="temporary preset directory with the mono test preset (real runs)")
    ap.add_argument("--mono-preset", help="custom:<id> of the mono test preset (real runs)")
    ap.add_argument("--deadman", type=int, default=600, help="dead-man timer seconds")
    ap.add_argument("--engine")
    ap.add_argument("--presets")
    ap.add_argument("command", choices=["cycle", "check-approval"])
    args = ap.parse_args(argv)
    approved = mc.parse_approved(args.approved)
    if args.command == "check-approval":
        for s in sorted(mc.STEPS):
            try:
                mc.require_step(args.real, approved, s, "probe")
                print(f"{s}: allowed")
            except mc.NotApproved:
                print(f"{s}: REFUSED")
        return 0
    work = mc.evidence_dir("harness-real" if args.real else "harness-private")
    chk = mc.Checks()
    if args.real:
        if not approved:
            print("refusing: --real needs --approved", file=sys.stderr)
            return 2
        b = RealBackend(approved, work, args.sink)
        if not args.preset_dir or not args.mono_preset:
            print("--real cycle needs --preset-dir and --mono-preset", file=sys.stderr)
            return 2
        b.preset_dir, b.mono_preset = args.preset_dir, args.mono_preset
    else:
        b = PrivateBackend(args.engine, args.presets, work, approved=approved)
        args.sink = [b.default_sink()[0]]
    try:
        run_cycle(b, chk, "cycle", args.sink[0], args.deadman)
    except (Abort, mc.NotApproved) as e:
        chk(False, f"ABORT: {e}")
        if b.real and "A3" in b.approved:
            b.disable()
    finally:
        problems = b.close()
        mc.write_json(os.path.join(work, "checks.json"), {"results": chk.results, "problems": problems,
                                                          "actions": b.log})
    return 0 if chk.ok and not problems else 1


def run_cycle(b, chk, label, sink, deadman_s, accuracy=True):
    """One P3 cycle: dead-man, enable, fail-closed events, accuracy and
    latency, sampler, disable; the dead-man is cancelled only after enable
    checks passed."""
    facts = {}
    b.deadman_arm(deadman_s)
    lr = FailClosedWatch(b, [sink])
    sampler = Sampler(b, label, device_names=(sink,))
    try:
        lr.window("off state (direct)", "bypass", settle=1.0)
        facts["activation"] = lr.window("enable", "transition",
                                        lambda: activation(b, chk, b.mono_preset, b.preset_dir, label), settle=1.0)
        if chk.ok:
            b.deadman_cancel()
        lr.assert_clean_now(1.0)
        lr.window("steady processing", "processed", settle=3.0)
        lr.window("bypass on", "bypass", lambda: b.bypass(True), settle=1.5)
        lr.window("bypass off", "transition", lambda: b.bypass(False), settle=2.5)
        lr.window("engine restart (ciayn-routing restart)", "processed",
                  lambda: b.restart_engine(b.mono_preset, b.preset_dir), settle=4.0)
        lr.window("after restart", "processed", settle=2.0)
        facts["windows"] = lr.analyse(chk, label)
    finally:
        lr.player.close()
        for r in lr.recs.values():
            r.close()
    if accuracy:
        facts["accuracy"] = accuracy_and_latency(b, chk, sink, b.preset_dir, label, ceiling_hot=not b.real)
        b.restart_engine(b.mono_preset, b.preset_dir)
        _wait(lambda: b.status().get("safety") == "processing", 20, 0.3)
    facts["sampler"] = sampler.close()
    p = Player(b, "m20-off", lr_signal(4.0), loop=True)
    p.wait_present(5)
    try:
        facts["disable"] = disable_measured(b, chk, "m20-off", label)
    finally:
        p.close()
        lr.links.close()
    return facts


if __name__ == "__main__":
    sys.exit(main())
