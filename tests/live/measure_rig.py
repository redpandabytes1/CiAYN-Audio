#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Measurement rig for the live tests ported from the real session to a
private PipeWire + WirePlumber (Milestone 19 follow-up).

The M14-M18 live tests (tests/gui/live_gui_*.py) and the routing / control
validation phases measured CiAYN on the REAL session through helpers in
tools/routing_validation.py (rv) and tools/pipewire_validation.py (pv). This
rig keeps those helpers - and so the original measurements and thresholds -
but points every PipeWire client of the test process at a private stack:

  - a PrivateSession (tests/live/private_session.py) run as ciayn-test-<id>
    user units by routing_safety.Stack: its own PipeWire, WirePlumber, HOME
    and XDG directories, with PipeWire-owned test sinks;
  - PIPEWIRE_RUNTIME_DIR in this process's environment = the private runtime
    directory. PipeWire clients (pw-cli, pw-dump, pw-play, pw-record,
    pw-link, pw-top, pw-metadata, wpctl) resolve their socket from it before
    XDG_RUNTIME_DIR, with no fallback, so rv / pv / ciayn-routing's graph
    reader all talk to the private server. systemctl --user still reaches
    the user manager through XDG_RUNTIME_DIR, which only ever gets the
    ciayn-test-* units;
  - assert_private(): the server this process reaches is the private
    PipeWire unit's process, never the real one (checked at start, before
    any change, and at the end);
  - RealSessionGuard: the real wireplumber/pipewire services, the real
    default output, ~/.local/state/wireplumber, ~/.config/wireplumber and
    ~/.config/CiAYN are recorded before and must be unchanged after.
    ~/.local/state/wireplumber is compared semantically (wp_state.py): the
    user's volumes and connecting devices are accounted and printed, any
    other change fails (M20 P0).
"""

import hashlib
import importlib.machinery
import importlib.util
import json
import os
import signal
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, HERE)

import routing_safety as rs  # noqa: E402
import wp_state  # noqa: E402
from private_session import PrivateSession, wait_for  # noqa: E402

TOOL = os.path.join(ROOT, "tools", "ciayn-routing")
CTL = os.path.join(ROOT, "tools", "ciayn-ctl")
PW_CLIENT_ENV = ("PIPEWIRE_RUNTIME_DIR", "PIPEWIRE_REMOTE", "PIPEWIRE_CORE", "PULSE_SERVER")


def load_module(name, path):
    loader = importlib.machinery.SourceFileLoader(name, path)
    spec = importlib.util.spec_from_loader(name, loader)
    module = importlib.util.module_from_spec(spec)
    loader.exec_module(module)
    return module


def load_rv():
    """tools/routing_validation.py (imports pv and tools/ciayn-routing). Its
    import only defines functions and constants; nothing runs."""
    return load_module("routing_validation", os.path.join(ROOT, "tools", "routing_validation.py"))


# ---------------------------------------------------------------- real session

# The real session's runtime directory, captured before a Rig points
# XDG_RUNTIME_DIR at the private one.
REAL_RUNTIME = os.environ.get("XDG_RUNTIME_DIR", f"/run/user/{os.getuid()}")


def _real_env():
    e = dict(os.environ)
    for k in PW_CLIENT_ENV:
        e.pop(k, None)
    e["XDG_RUNTIME_DIR"] = REAL_RUNTIME
    return e


def _tree(path):
    out = {}
    if not os.path.exists(path):
        return None
    for base, dirs, names in os.walk(path):
        for n in sorted(dirs + names):
            p = os.path.join(base, n)
            rel = os.path.relpath(p, path)
            if os.path.islink(p):
                out[rel] = "link:" + os.readlink(p)
            elif os.path.isfile(p):
                with open(p, "rb") as f:
                    out[rel] = hashlib.sha256(f.read()).hexdigest()
            elif os.path.isdir(p):
                out[rel] = "dir"
    return out


def _sctl(*args):
    return subprocess.run(["systemctl", "--user", *args], capture_output=True, text=True, timeout=30,
                          env=_real_env())


class RealSessionGuard:
    """Snapshot of everything on the real session the tests must not change."""

    PATHS = ("~/.config/wireplumber", "~/.config/CiAYN", "~/.config/systemd/user")   # hash-exact
    WP_STATE = "~/.local/state/wireplumber"   # semantic (wp_state)

    def __init__(self):
        self.accounted = []
        self.before = self.snapshot()

    @staticmethod
    def real_default_sink():
        r = subprocess.run(["wpctl", "inspect", "@DEFAULT_AUDIO_SINK@"], capture_output=True, text=True,
                           timeout=10, env=_real_env())
        for line in r.stdout.splitlines():
            if "node.name" in line:
                return line.split("=", 1)[1].strip().strip('"')
        return None

    def snapshot(self):
        snap = {u: _sctl("show", u, "-p", "MainPID", "--value").stdout.strip()
                for u in ("wireplumber.service", "pipewire.service", "pipewire-pulse.service")}
        snap["default_sink"] = self.real_default_sink()
        snap["configured_default_sink"] = self.real_configured_default()
        for p in self.PATHS:
            snap[p] = _tree(os.path.expanduser(p))
        snap[self.WP_STATE] = wp_state.snapshot(self.WP_STATE)
        snap["real_cards"] = self.real_cards()   # a device present at the start or the end
        # CiAYN's instance / gate locks and default control socket live in
        # $XDG_RUNTIME_DIR: an engine started with the real one would leave
        # them on the real session.
        snap["real_runtime_ciayn"] = sorted(f for f in os.listdir(REAL_RUNTIME) if f.startswith("ciayn"))
        snap["real_graph_ciayn"] = self.real_graph_ciayn()
        return snap

    # A one-shot `pw-metadata` query can return before WirePlumber's metadata
    # has been received: measured 3 misses in 300 reads under full CPU load
    # (0 in 300 idle), which made a set default read as None. A missing key is
    # therefore re-read a bounded number of times; a key that is really gone
    # stays gone on every read and still returns None. A value that is read is
    # returned as is (a wrong value is never retried away).
    CONFIGURED_DEFAULT_READS = 5
    CONFIGURED_DEFAULT_RETRY_S = 0.2

    @staticmethod
    def _read_configured_default_once():
        r = subprocess.run(["pw-metadata", "0", "default.configured.audio.sink"], capture_output=True,
                           text=True, timeout=10, env=_real_env())
        for line in r.stdout.splitlines():
            if "key:'default.configured.audio.sink'" in line and "value:'" in line:
                return line.split("value:'", 1)[1].split("'", 1)[0]
        return None

    @classmethod
    def real_configured_default(cls):
        """default.configured.audio.sink of the real session (read-only)."""
        for attempt in range(cls.CONFIGURED_DEFAULT_READS):
            value = cls._read_configured_default_once()
            if value is not None:
                return value
            if attempt + 1 < cls.CONFIGURED_DEFAULT_READS:
                time.sleep(cls.CONFIGURED_DEFAULT_RETRY_S)
        return None

    @staticmethod
    def _real_dump():
        r = subprocess.run(["pw-dump"], capture_output=True, text=True, timeout=15, env=_real_env())
        try:
            return json.loads(r.stdout or "[]")
        except ValueError:
            return None

    @classmethod
    def real_cards(cls):
        """device.name of the cards in the REAL graph (read-only pw-dump)."""
        return sorted(str(o.get("info", {}).get("props", {}).get("device.name"))
                      for o in cls._real_dump() or [] if o.get("type", "").endswith(":Device"))

    @staticmethod
    def real_graph_ciayn():
        """Names of CiAYN / test nodes in the REAL graph (a read-only pw-dump,
        like the wpctl query above); must stay empty."""
        r = subprocess.run(["pw-dump"], capture_output=True, text=True, timeout=15, env=_real_env())
        try:
            objs = json.loads(r.stdout or "[]")
        except ValueError:
            return ["<pw-dump unreadable>"]
        return sorted(str(o.get("info", {}).get("props", {}).get("node.name")) for o in objs
                      if o.get("type", "").endswith(":Node")
                      and str(o.get("info", {}).get("props", {}).get("node.name", "")).startswith("ciayn"))

    def changes(self):
        """Unexpected real-session changes since the start ({} if none). The
        accounted ones (the user's volumes, a device connecting or leaving)
        go to self.accounted and are printed."""
        after = self.snapshot()
        out = {k: {"before": self.before[k], "after": after[k]} for k in after
               if after[k] != self.before[k]
               and k not in (self.WP_STATE, "default_sink", "configured_default_sink", "real_cards")}
        un_d, acc_d = wp_state.classify_default(self.before["default_sink"], after["default_sink"],
                                                self.before["configured_default_sink"],
                                                after["configured_default_sink"])
        un_s, acc_s = wp_state.classify(self.before[self.WP_STATE], after[self.WP_STATE],
                                       set(self.before["real_cards"]) | set(after["real_cards"]))
        if un_d:
            out["default_sink"] = un_d
        if un_s:
            out[self.WP_STATE] = un_s
        self.accounted = acc_d + acc_s
        for a in self.accounted:
            print(f"[real session] accounted change (not a failure): {a}", flush=True)
        return out


def leftover_test_units():
    r = _sctl("list-units", "--all", "--plain", "--no-legend", "ciayn-test-*")
    units = [line.split()[0] for line in r.stdout.splitlines() if line.strip()]
    unit_dir = os.path.join(_real_env()["XDG_RUNTIME_DIR"], "systemd", "user")
    files = [f for f in os.listdir(unit_dir) if f.startswith("ciayn-test-")] if os.path.isdir(unit_dir) else []
    return units + files


# ---------------------------------------------------------------- the rig

class Rig:
    """A private PipeWire + WirePlumber (ciayn-test-<id> units) whose test
    sinks are PipeWire-owned null sinks; the first one is the default output.
    ciayn-routing drives it with --test-units / --test-runtime."""

    def __init__(self, engine, presets, sinks=("ciayn-test-out",), mode="session", install_guard=True):
        self.engine, self.presets = os.path.abspath(engine), os.path.abspath(presets)
        self.real = RealSessionGuard()
        self.saved_env = {k: os.environ.get(k) for k in (*PW_CLIENT_ENV, "XDG_RUNTIME_DIR")}
        self.s = PrivateSession(sinks=tuple(sinks), wp_debug=rs.DEBUG)
        self.st = rs.Stack(self.s, self.engine, self.presets, mode)
        self.sinks = tuple(sinks)
        self.closed = False
        try:
            self.st.install()
            for k in PW_CLIENT_ENV:
                os.environ.pop(k, None)
            os.environ["PIPEWIRE_RUNTIME_DIR"] = self.s.runtime
            # Everything this process starts (engines, players, recorders,
            # `ciayn-audio --gate remove`) takes its locks and control socket
            # in the private runtime directory. systemctl keeps reaching the
            # real user manager: the Stack's sctl and ciayn-routing get the
            # real XDG_RUNTIME_DIR explicitly.
            os.environ["XDG_RUNTIME_DIR"] = self.s.runtime
            rs.sctl = _sctl
            st_tool_env = self.st.tool_env
            self.st.tool_env = lambda: dict(st_tool_env(), XDG_RUNTIME_DIR=REAL_RUNTIME)
            self.assert_private()
            self.preset_dir = os.path.join(self.s.config, "CiAYN", "presets")
            os.makedirs(self.preset_dir, mode=0o700, exist_ok=True)
            if install_guard:
                r = self.st.tool("guard", "install")
                if r.returncode != 0:
                    raise RuntimeError("guard install failed: " + r.stdout + r.stderr)
        except BaseException:
            self.close()
            raise

    # -- safety
    def private_pw_pid(self):
        return self.st.main_pid(self.st.pw)

    def reached_server_pid(self):
        """The process id of the PipeWire server this process's clients reach."""
        r = subprocess.run(["pw-dump", "0"], capture_output=True, text=True, timeout=10)
        try:
            for obj in json.loads(r.stdout or "[]"):
                if obj.get("type") == "PipeWire:Interface:Core":
                    props = (obj.get("info") or {}).get("props") or {}
                    return int(props.get("application.process.id") or 0)
        except ValueError:
            pass
        return 0

    def assert_private(self):
        reached, private = self.reached_server_pid(), self.private_pw_pid()
        real = _sctl("show", "pipewire.service", "-p", "MainPID", "--value").stdout.strip()
        if not reached or reached != private or str(reached) == real:
            raise RuntimeError(f"refusing to run: PipeWire clients reach pid {reached}, private server is "
                               f"{private}, real server is {real}")
        return True

    # -- routing (the private stack's ciayn-routing)
    def cli(self, *args, timeout=150):
        """rv.routing_cli replacement: (rc, stdout + stderr)."""
        r = self.st.tool(*args, timeout=timeout)
        return r.returncode, r.stdout + r.stderr

    def enable(self, preset="neutral", preset_dir=None):
        return self.cli("enable", "--preset", preset, "--preset-dir", preset_dir or self.preset_dir)

    def restart(self, preset=None, preset_dir=None):
        args = ["restart"] + (["--preset", preset] if preset else [])
        return self.cli(*args, "--preset-dir", preset_dir or self.preset_dir)

    def status(self):
        rc, out = self.cli("status", "--json", timeout=30)
        try:
            return json.loads(out[out.index("{"):])
        except ValueError:
            return {"_raw": out, "_rc": rc}

    @property
    def engine_unit(self):
        return self.st.engine

    def unit_state(self, unit=None):
        return _sctl("show", unit or self.st.engine, "--property=ActiveState").stdout.strip().split("=")[-1]

    def main_pid(self, unit=None):
        pid = self.st.main_pid(unit or self.st.engine)
        return pid if pid > 0 else None

    def n_restarts(self, unit=None):
        out = _sctl("show", unit or self.st.engine, "--property=NRestarts").stdout.strip().split("=")[-1]
        return int(out) if out.isdigit() else None

    def kill_engine(self, sig="KILL"):
        """systemctl --user kill on the ciayn-test engine unit only."""
        return _sctl("kill", "-s", sig, self.st.engine).returncode

    def tool_env(self):
        e = self.st.tool_env()
        e["PIPEWIRE_RUNTIME_DIR"] = self.s.runtime
        return e

    def gui_env(self, offscreen=True, extra=None):
        """The GUI: helper calls drive the private stack (main.cpp:554-602),
        settings and presets in the private HOME / XDG directories."""
        e = self.tool_env()
        e["CIAYN_GUI_TEST_UNITS"] = self.st.prefix
        e["CIAYN_GUI_TEST_RUNTIME"] = self.s.runtime
        e.pop("CIAYN_GUI_TEST_TARGET_SINK", None)
        e.pop("CIAYN_CONTROL_SOCKET", None)
        e.pop("CIAYN_PRESET_DIR", None)
        if offscreen:
            e["QT_QPA_PLATFORM"] = "offscreen"
        else:
            e.pop("QT_QPA_PLATFORM", None)
        e.update(extra or {})
        return e

    def guardian_cmds(self):
        """For rv.Guardian: if the script is killed hard, stop and remove this
        rig's ciayn-test-<id> units only (glob on the unique prefix)."""
        unit_dir = self.st.unit_dir
        real = f"XDG_RUNTIME_DIR={REAL_RUNTIME}"
        return [["env", real, "systemctl", "--user", "stop", f"{self.st.prefix}-*"],
                ["sh", "-c", f'rm -rf "{unit_dir}"/{self.st.prefix}-*'],
                ["env", real, "systemctl", "--user", "daemon-reload"]]

    # -- end
    def close(self):
        """Returns problems: leftover units or files, real-session changes."""
        if self.closed:
            return []
        self.closed = True
        problems = []
        try:
            left = self.st.close()
            if left:
                problems.append({"leftover_units": left})
        except Exception as e:  # noqa: BLE001
            problems.append({"stack_close": repr(e)})
        for k, v in self.saved_env.items():
            if v is None:
                os.environ.pop(k, None)
            else:
                os.environ[k] = v
        self.s.close()
        changes = self.real.changes()
        if changes:
            problems.append({"real_session_changed": changes})
        left = [u for u in leftover_test_units() if u.startswith(self.st.prefix)]
        if left:
            problems.append({"leftover": left})
        return problems


GATE_PORT_PREFIX = "ciayn-audio-sink:"


def link_monitor(rig):
    """Every link creation on the private graph (audio_probe.LinkMonitor)."""
    import audio_probe
    return audio_probe.LinkMonitor(rig.s)


def direct_links(mon, player, allowed=(), mark=0, t_from=None, t_to=None):
    """Links created from the player's output ports to anything but the gate
    (and the explicitly allowed manual taps, e.g. the recorder), in [t_from,
    t_to]. While routing is on and not bypassed this must be empty: M19
    fail-closed (an engine crash or restart leaves the player in the gate,
    silent, never linked around CiAYN)."""
    out = []
    for t, o, i in mon.created(mark):
        if not o.startswith(player + ":"):
            continue
        if t_from is not None and t < t_from or t_to is not None and t > t_to:
            continue
        if i.startswith(GATE_PORT_PREFIX) or any(i.startswith(a + ":") for a in allowed):
            continue
        out.append((t, o, i))
    return out


def gate_links(mon, player, mark=0):
    """Positive control for direct_links(): links seen from the player into
    the gate (an empty list means the monitor saw nothing - not evidence)."""
    return [(t, o, i) for t, o, i in mon.created(mark) if o.startswith(player + ":")
            and i.startswith(GATE_PORT_PREFIX)]


def install_signal_handlers(rv):
    """SIGTERM / SIGHUP run every finally (rv._terminate raises SystemExit)."""
    signal.signal(signal.SIGTERM, rv._terminate)
    signal.signal(signal.SIGHUP, rv._terminate)
