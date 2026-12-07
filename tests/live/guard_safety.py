#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""M19 step 0b: proof of the WirePlumber gate guard (G0-G13).

Everything runs on a private PipeWire + WirePlumber (private_session.py).
The tests that need systemd ordering (G3, G5b, G11, G12, G13) run the private
stack as `ciayn-test-<id>-*` units in the user manager's runtime unit
directory; those units only ever point at the private stack, unset every
session variable (D-Bus, display, PipeWire remote), and are removed on exit.
The real pipewire.service / wireplumber.service, ~/.config/wireplumber and
all devices are never referenced.

Evidence of unprocessed audio (a test application, ciayn-test-app-N, linked
to anything but the gate; or a non-mono block at the output):
  1. LinkMonitor (`pw-link -m -l`): every link creation;
  2. WirePlumber's own log: every "link A <-> B" decision of link-target;
  3. SelfRecordingSink: the default output records everything linked into it,
     classified per 10 ms block (raw = L != R; the stand-in engine is mono).

Worst case: the outputs exist before WirePlumber (a client-owned recording
sink and a PipeWire-owned null sink); several applications are already
playing (targetless x2, a link-group stream), plus an explicit-target
application and a capture stream (not CiAYN-routed by design; reported).

Usage: guard_safety.py [--only G2,G3] [--quick]   (prints a JSON report)
"""

import argparse
import json
import os
import re
import shutil
import signal
import statistics
import subprocess
import sys
import time
import uuid

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from audio_probe import (APP, GATE, RATE, SINK, STANDIN_IN, STANDIN_OUT, App, CaptureApp,  # noqa: E402
                         Checker, LinkMonitor, SelfRecordingSink, app_links, apps_into_gate,
                         ensure_gate, gates, guard_disarm, guard_effective, guard_status, remove_gate,
                         standin_attached, start_standin, summary)
from private_session import GUARD_SCRIPT, PrivateSession, wait_for  # noqa: E402

CHECK = Checker()
RECORDER_LAG = {}
REPORT = {}
DEBUG = "W,s-linking:I,s-ciayn-guard:I"
NULL_SINK = "ciayn-test-null"            # PipeWire-owned (pipewire.conf), exists before WirePlumber
ALT = "ciayn-test-alt"                   # second output (self-recording), exists before WirePlumber
ROUTED = [f"{APP}-1", f"{APP}-2", f"{APP}-3"]   # targetless (3: in a link group): expected in the gate
EXPLICIT = f"{APP}-4"                    # explicit target ALT: expected held while enabled
ALL_APPS = ROUTED + [EXPLICIT]           # every test playback stream: all covered by the evidence
LINK_RE = re.compile(r"link-target\.lua:\d+:chunk: .* link (\S+) <-> (\S+) passthrough")


def guard_env(nonce):
    return {"CIAYN_GATE_GUARD": "1", "CIAYN_GATE_GUARD_NONCE": nonce}


def patched(**flags):
    text = open(GUARD_SCRIPT).read()
    for name, value in flags.items():
        old = f"local {name} = true"
        assert old in text, name
        text = text.replace(old, f"local {name} = {value}")
    return text


def session(**kw):
    kw.setdefault("wp_debug", DEBUG)
    return PrivateSession(sinks=(NULL_SINK,), **kw)


def wp_raw_links(log_text):
    """WirePlumber's own link decisions: any test playback stream linked to
    anything but the gate."""
    out = []
    for m in LINK_RE.finditer(log_text):
        a, b = m.group(1), m.group(2)
        if a.startswith(APP) and b != GATE:
            out.append((a, b))
    return out


class World:
    """Outputs, applications, link monitor, stand-in engine on a session."""

    def __init__(self, s, standin=True, extras=True):
        self.s = s
        self.out = SelfRecordingSink(s, priority=3000)    # the default output
        self.alt = SelfRecordingSink(s, name=ALT, priority=1000)   # explicit target, not default
        self.mon = LinkMonitor(s)
        self.apps, self.extras = [], []
        self.engine = None
        self.want_standin = standin
        self.want_extras = extras

    def start_apps(self):
        self.apps = [App(self.s, 1), App(self.s, 2),
                     App(self.s, 3, extra="node.link-group = ciayn-test-app-group")]
        if self.want_extras:
            self.apps.append(App(self.s, 4, target=ALT))
            self.extras = [CaptureApp(self.s, 1)]

    def start_engine(self, tag="0"):
        if self.want_standin:
            self.engine = start_standin(self.s, tag)

    def restart_clients(self):
        """After a PipeWire restart: every client reconnects."""
        for a in self.apps + self.extras:
            a.close()
        self.out.start()
        self.alt.start()
        self.mon.restart()
        self.start_apps()

    def routed_ok(self, dump=None):
        """Enabled steady state: targetless streams in the gate, the explicit
        one (if present) held (no link at all)."""
        d = self.s.dump() if dump is None else dump
        if not apps_into_gate(self.s, ROUTED, d):
            return False
        return not self.want_extras or not app_links(self.s, d).get(EXPLICIT)

    def mark(self):
        return (self.out.mark(), self.alt.mark())

    def close(self):
        for a in self.apps + self.extras:
            a.close()
        if self.engine is not None:
            self.s.stop(self.engine, signal.SIGKILL)
        self.mon.close()
        self.out.close()
        self.alt.close()


def raw_since(w, marks, mon_mark, log_mark):
    """Evidence since the marks: link creations from any test playback stream
    to anything but the gate (monitor and WirePlumber's log), and blocks on
    both outputs (raw = non-mono: the stand-in's output is mono)."""
    out_b, alt_b = w.out.blocks(marks[0]), w.alt.blocks(marks[1])
    both = summary(out_b + alt_b)
    return {"links": w.mon.raw_events(mon_mark), "wp_links": wp_raw_links(w.s.read_log("wireplumber")[log_mark:]),
            "blocks": both, "out": summary(out_b), "alt": summary(alt_b)}


def transition(blocks):
    """For windows that start in the explicit off state (applications direct
    until E2 stops the stock WirePlumber, which destroys their links): raw is
    allowed only as an unbroken prefix (that direct audio, still in pw-cat's
    write buffers when the mark was taken); any raw block after the first
    silent or processed block is a leak. The link monitor bounds the prefix
    independently: no link may be created to anything but the gate from the
    mark on."""
    i = 0
    while i < len(blocks) and blocks[i] == "raw":
        i += 1
    return {"raw_prefix": i, "raw_after": blocks[i:].count("raw"), **summary(blocks[i:])}


def transition_both(w, marks):
    a, b = transition(w.out.blocks(marks[0])), transition(w.alt.blocks(marks[1]))
    return {"out": a, "alt": b, "raw_after": a["raw_after"] + b["raw_after"],
            "raw_prefix_max": max(a["raw_prefix"], b["raw_prefix"]), "processed": a["processed"] + b["processed"]}


def is_clean(r):
    return not r["links"] and not r["wp_links"] and r["blocks"]["raw"] == 0


# --------------------------------------------------------------------------
# Direct-process tests (WirePlumber as a child process)
# --------------------------------------------------------------------------

def g0():
    print("\n== G0: loading", flush=True)
    with session() as s:
        s.install_guard()
        s.start_pipewire()
        ensure_gate(s, os.path.join(s.runtime, "lock"))
        s.start_wireplumber(profile="ciayn-test-guarded", extra_env=guard_env("n0"))
        ok = wait_for(lambda: guard_effective(s, "n0", s.wireplumber.pid), 5)
        log = s.read_log("wireplumber")
        CHECK(ok and "armed (hold true, veto true, confine true, confine-in-veto true)" in log,
              "G0: guarded profile + token: hook loaded from the user data dir, armed, echo verified",
              status=guard_status(s))
        s.stop_wireplumber()
        s.start_wireplumber(profile="ciayn-test")
        time.sleep(0.8)
        log2 = s.read_log("wireplumber")[len(log):]
        CHECK(guard_status(s) is None and "s-ciayn-guard" not in log2,
              "G0: stock profile with the guard installed: component not loaded (no status, no log)")
        s.stop_wireplumber()
        s.start_wireplumber(profile="ciayn-test-guarded")
        time.sleep(0.8)
        log3 = s.read_log("wireplumber")[len(log) + len(log2):]
        CHECK(guard_status(s) is None and "without its start token: inactive" in log3,
              "G0: guarded profile without the start token: loaded but inert")


def g1():
    print("\n== G1: hook order", flush=True)
    for variant, text in (("both", None), ("veto-only", patched(ENABLE_HOLD="false")),
                          ("hold-only", patched(ENABLE_VETO="false"))):
        with session() as s:
            s.install_guard(text)
            s.start_pipewire()
            w = World(s)
            ensure_gate(s, os.path.join(s.runtime, "lock"))
            w.start_engine()
            w.start_apps()
            time.sleep(0.5)
            n = 10
            bad, order_ok, lines_seen = [], True, {"hold": 0, "veto": 0}
            for i in range(n):
                om, mm, lm = w.mark(), len(w.mon.lines), len(s.read_log("wireplumber"))
                if s.wireplumber is not None:
                    s.stop_wireplumber(signal.SIGTERM if i % 2 else signal.SIGKILL)
                    time.sleep(0.2)
                s.start_wireplumber(profile="ciayn-test-guarded", extra_env=guard_env(f"g1-{i}"))
                wait_for(lambda: w.routed_ok(), 8)
                time.sleep(0.4)
                r = raw_since(w, om, mm, lm)
                if not is_clean(r):
                    bad.append((i, r))
                log = s.read_log("wireplumber")[lm:]
                lines_seen["hold"] += log.count(" hold: ")
                lines_seen["veto"] += log.count(" veto: ")
                if variant == "both":
                    # For each routed app: its first linking line this start is
                    # the guard's hold, before find-defined-target.
                    for app in ROUTED[:2]:
                        idx = [m.start() for m in re.finditer(re.escape(app), log)]
                        first = log.rfind("\n", 0, idx[0]) + 1 if idx else None
                        line = log[first:log.find("\n", first)] if first is not None else ""
                        if idx and "hold:" not in line:
                            order_ok = False
            label = {"both": "G1: hold + veto", "veto-only": "G1: veto layer alone",
                     "hold-only": "G1: hold layer alone"}[variant]
            CHECK(not bad and (order_ok if variant == "both" else True)
                  and (lines_seen["hold"] > 0 if variant != "veto-only" else lines_seen["veto"] > 0),
                  f"{label}: {n} WirePlumber restarts with playing streams, 0 raw links / blocks"
                  + ("; the hold line is each app's first linking line (before find-defined-target)"
                     if variant == "both" else ""),
                  guard_lines=lines_seen, failures=bad[:3])
            w.close()


def g2(n):
    print(f"\n== G2: WirePlumber restart x{n}", flush=True)
    with session() as s:
        s.install_guard()
        s.start_pipewire()
        w = World(s)
        ensure_gate(s, os.path.join(s.runtime, "lock"))
        s.start_wireplumber(profile="ciayn-test-guarded", extra_env=guard_env("g2"))
        w.start_engine()
        w.start_apps()
        CHECK(wait_for(lambda: w.routed_ok() and standin_attached(s), 8), "G2: setup: routed apps in the gate, stand-in attached")
        time.sleep(1)
        bad, relink, processed = [], [], 0
        om0, mm0, lm0 = w.mark(), len(w.mon.lines), len(s.read_log("wireplumber"))
        for i in range(n):
            om, mm, lm = w.mark(), len(w.mon.lines), len(s.read_log("wireplumber"))
            s.stop_wireplumber(signal.SIGTERM if i % 2 == 0 else signal.SIGKILL)
            time.sleep(0.15)
            t0 = time.monotonic()
            s.start_wireplumber(profile="ciayn-test-guarded", extra_env=guard_env(f"g2-{i}"))
            ok = wait_for(lambda: w.routed_ok() and standin_attached(s), 8)
            relink.append(round((time.monotonic() - t0) * 1e3))
            time.sleep(0.5)
            r = raw_since(w, om, mm, lm)
            processed += r["blocks"]["processed"]
            if not ok or not is_clean(r):
                bad.append((i, ok, r))
        total = raw_since(w, om0, mm0, lm0)
        CHECK(not bad and is_clean(total) and processed > 0,
              f"G2: {n} x WirePlumber restart (TERM/KILL): 0 raw links (monitor + WirePlumber log), 0 raw blocks",
              blocks=total["blocks"], relink_ms_median=statistics.median(relink), relink_ms_max=max(relink),
              failures=bad[:3])
        REPORT["G2_relink_ms"] = {"median": statistics.median(relink), "max": max(relink)}
        w.close()


def g4(n):
    print(f"\n== G4: first WirePlumber start with streams present x{n}", flush=True)
    bad = []
    for i in range(n):
        with session() as s:
            s.install_guard()
            s.start_pipewire()
            w = World(s)
            ensure_gate(s, os.path.join(s.runtime, "lock"))
            w.start_engine()
            w.start_apps()
            time.sleep(0.4)
            om, mm = w.mark(), len(w.mon.lines)
            s.start_wireplumber(profile="ciayn-test-guarded", extra_env=guard_env(f"g4-{i}"))
            ok = wait_for(lambda: w.routed_ok(), 8)
            time.sleep(0.6)
            r = raw_since(w, om, mm, 0)
            if not ok or not is_clean(r):
                bad.append((i, ok, r))
            w.close()
    CHECK(not bad, f"G4: {n} first WirePlumber starts with streams already playing: 0 raw links / blocks",
          failures=bad[:3])


def g5a():
    print("\n== G5a: guarded WirePlumber without a gate", flush=True)
    with session() as s:
        s.install_guard()
        s.start_pipewire()
        w = World(s)
        w.start_apps()
        time.sleep(0.3)
        om, mm = w.mark(), len(w.mon.lines)
        s.start_wireplumber(profile="ciayn-test-guarded", extra_env=guard_env("g5"))
        time.sleep(2.0)
        r = raw_since(w, om, mm, 0)
        links = app_links(s)
        CHECK(is_clean(r) and not any(links.get(a) for a in ALL_APPS) and r["blocks"]["processed"] == 0,
              "G5a: armed guard, no gate: every routed stream stays unlinked (silence), 0 raw",
              blocks=r["blocks"], links={k: sorted(v) for k, v in links.items()})
        gid = ensure_gate(s, os.path.join(s.runtime, "lock"))
        CHECK(wait_for(lambda: w.routed_ok(), 5) and is_clean(raw_since(w, om, mm, 0)),
              "G5a: gate created later: streams linked into it, still 0 raw", gate=gid)
        w.close()


def g6():
    print("\n== G6: hook load failure", flush=True)
    broken = {"syntax": "this is not lua (\n", "self-check": open(GUARD_SCRIPT).read().replace(
        'if type (futils [fn]) ~= "function" then', "if true then")}
    for name, text in broken.items():
        with session() as s:
            s.install_guard(text)
            s.start_pipewire()
            w = World(s, standin=False)
            ensure_gate(s, os.path.join(s.runtime, "lock"))
            w.start_apps()
            time.sleep(0.3)
            om, mm = w.mark(), len(w.mon.lines)
            s.start_wireplumber(profile="ciayn-test-guarded", extra_env=guard_env("g6"), wait_sinks=False)
            exited = wait_for(lambda: s.wireplumber.poll() is not None, 6)
            rc = s.wireplumber.returncode
            time.sleep(0.5)
            r = raw_since(w, om, mm, 0)
            CHECK(exited and rc != 0 and is_clean(r) and not app_links(s),
                  f"G6: guarded WirePlumber with a {name} failure exits with failure; nothing linked; 0 raw",
                  rc=rc, blocks=r["blocks"])
            s.wireplumber = None
            # CiAYN off (stock profile, no token): the same broken file must not matter.
            s.start_wireplumber(profile="ciayn-test")
            ok = wait_for(lambda: apps_into_gate(s, ROUTED) and app_links(s).get(EXPLICIT) == {ALT}, 5)
            CHECK(ok and s.wireplumber.poll() is None,
                  f"G6: stock profile with the broken guard ({name}) installed: WirePlumber runs, normal linking "
                  "(explicit target direct, as without CiAYN's guard)",
                  links={k: sorted(v) for k, v in app_links(s).items()})
            w.close()


def snapshot_scenario(install):
    """CiAYN off: the same scripted scenario; returns the resulting graph."""
    with session() as s:
        if install:
            s.install_guard()
        s.start_pipewire()
        w = World(s, standin=False)
        s.start_wireplumber(profile="ciayn-test")
        w.start_apps()
        wait_for(lambda: all(app_links(s).get(a) for a in ALL_APPS), 5)
        time.sleep(0.5)

        def snap():
            d = s.dump()
            names = {i: s.node_props(n).get("node.name") for i, n in s.nodes(d).items()}
            links = sorted({(names.get(o), names.get(i)) for o, i, _ in s.links(d)})
            return {"links": links, "default": s.default_sink(d)}

        first = snap()
        null_id = s.node_id(NULL_SINK)
        s.run(["wpctl", "set-default", str(null_id)])
        wait_for(lambda: s.default_sink() == NULL_SINK and app_links(s).get(ROUTED[0]) == {NULL_SINK}, 5)
        time.sleep(0.5)
        second = snap()
        guard_lines = s.read_log("wireplumber").count("s-ciayn-guard")
        w.close()
        return {"initial": first, "after_default_change": second, "guard_log_lines": guard_lines}


def g7():
    print("\n== G7: CiAYN off, guard installed vs not", flush=True)
    base = snapshot_scenario(False)
    inst = snapshot_scenario(True)
    same = base["initial"] == inst["initial"] and base["after_default_change"] == inst["after_default_change"]
    CHECK(same and inst["guard_log_lines"] == 0,
          "G7: CiAYN off: identical links and default handling with and without the guard installed",
          baseline=base, installed=inst if not same else "identical")


def g8_g9_g10():
    print("\n== G8 / G9 / G10", flush=True)
    with session() as s:
        s.install_guard()
        s.start_pipewire()
        w = World(s)
        gid = ensure_gate(s, os.path.join(s.runtime, "lock"))
        s.start_wireplumber(profile="ciayn-test-guarded", extra_env=guard_env("g8"))
        w.start_engine()
        w.start_apps()
        CHECK(wait_for(lambda: w.routed_ok() and standin_attached(s), 8), "G8: setup")
        log = s.read_log("wireplumber")
        CHECK(STANDIN_IN not in "".join(l for l in log.splitlines() if "hold:" in l or "veto:" in l)
              and STANDIN_OUT not in "".join(l for l in log.splitlines() if "hold:" in l or "veto:" in l)
              and standin_attached(s, gid),
              "G9: engine streams exempt: capture on the gate monitor, output on the sink, no hold/veto for them")
        # Explicit bypass: allowed (direct, explicit).
        s.run(["pw-metadata", "-n", "filters", str(gid), "filter.smart.disabled", "true", "Spa:String:JSON"])
        direct = wait_for(lambda: all(app_links(s).get(a) == {SINK} for a in ROUTED[:2]), 5)
        s.run(["pw-metadata", "-n", "filters", "-d", str(gid), "filter.smart.disabled"])
        back = wait_for(lambda: w.routed_ok(), 5)
        CHECK(direct and back, "G8: explicit bypass is allowed (apps direct), and removing it routes them back")
        # Disarm, then remove the gate: normal direct linking.
        guard_disarm(s)
        wait_for(lambda: (guard_status(s) or {}).get("state") == "disarmed", 3)
        remove_gate(s)
        t0 = time.monotonic()
        direct = wait_for(lambda: all(app_links(s).get(a) == {SINK} for a in ROUTED[:2]), 5)
        CHECK(direct, "G8: disarm on a running guarded WirePlumber, then gate removed: direct linking",
              ms=round((time.monotonic() - t0) * 1e3))
        w.close()
    # G10: time from a WirePlumber start to routed apps in the gate.
    times = {}
    for label, profile, env in (("stock", "ciayn-test", {}), ("guarded", "ciayn-test-guarded", guard_env("g10"))):
        with session() as s:
            s.install_guard()
            s.start_pipewire()
            w = World(s, standin=False, extras=False)
            ensure_gate(s, os.path.join(s.runtime, "lock"))
            w.start_apps()
            time.sleep(0.3)
            ts = []
            for i in range(8):
                if s.wireplumber is not None:
                    s.stop_wireplumber()
                    time.sleep(0.15)
                t0 = time.monotonic()
                s.start_wireplumber(profile=profile, extra_env=env, wait_sinks=False)
                wait_for(lambda: w.routed_ok(), 8, interval=0.005)
                ts.append((time.monotonic() - t0) * 1e3)
            times[label] = round(statistics.median(ts), 1)
            w.close()
    REPORT["G10_ms_to_routed_median"] = times
    CHECK(True, "G10: time from WirePlumber start to routed streams in the gate (report)", **times)


def g11a():
    r = subprocess.run(["wpctl", "--help"], capture_output=True, text=True)
    cmds = [ln.split()[0] for ln in r.stdout.splitlines() if ln.startswith("  ") and ln.split()]
    loaders = [c for c in cmds if "load" in c or "script" in c or "component" in c]
    CHECK(not loaders, "G11a: no supported runtime script/component loading in wpctl (restart required)",
          wpctl_commands=cmds)


# --------------------------------------------------------------------------
# systemd unit tests (private stack as ciayn-test-* units)
# --------------------------------------------------------------------------

def sctl(*args, check=False):
    return subprocess.run(["systemctl", "--user", *args], capture_output=True, text=True, timeout=30,
                          check=check)


class UnitStack:
    """The private stack as user units. mode 'session': the gate is pulled
    only through the WirePlumber guard drop-in; 'persistent': PipeWire also
    wants the gate and the engine (as WantedBy=pipewire.service would)."""

    UNSET = ("DBUS_SESSION_BUS_ADDRESS DISPLAY WAYLAND_DISPLAY PULSE_SERVER PIPEWIRE_REMOTE "
             "PIPEWIRE_RUNTIME_DIR PIPEWIRE_CORE NOTIFY_SOCKET")

    def __init__(self, s, mode, gate_delay=0.6):
        self.s, self.mode, self.gate_delay = s, mode, gate_delay
        self.id = f"{os.getpid()}-{uuid.uuid4().hex[:6]}"
        self.unit_dir = os.path.join(os.environ["XDG_RUNTIME_DIR"], "systemd", "user")
        self.pw, self.wp = f"ciayn-test-{self.id}-pw.service", f"ciayn-test-{self.id}-wp.service"
        self.gate, self.engine = f"ciayn-test-{self.id}-gate.service", f"ciayn-test-{self.id}-engine.service"
        self.fail_file = os.path.join(s.root, "gate-fail")
        self.files = []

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
        return path

    def log(self, name):
        return os.path.join(self.s.root, name + ".log")

    def install(self):
        wants = [self.wp] + ([self.gate, self.engine] if self.mode == "persistent" else [])
        self._write(self.pw, f"""[Unit]
Description=CiAYN test: private PipeWire
Wants={' '.join(wants)}
StartLimitIntervalSec=0
[Service]
ExecStart=/usr/bin/pipewire -c {self.s.pw_conf}
Restart=on-failure
RestartSec=200ms
StandardOutput=append:{self.log('pipewire')}
StandardError=append:{self.log('pipewire')}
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
StandardOutput=append:{self.log('wireplumber')}
StandardError=append:{self.log('wireplumber')}
{self._env({'WIREPLUMBER_DEBUG': DEBUG})}""")
        self._write(self.gate, f"""[Unit]
Description=CiAYN test: gate support
BindsTo={self.pw}
After={self.pw}
Before={self.wp}
# The test restarts PipeWire every ~1.5 s; the default limit (5 / 10 s) would
# hold WirePlumber (fail closed, seen in a first run). Production: bounded.
StartLimitIntervalSec=0
[Service]
Type=oneshot
RemainAfterExit=yes
ExecStartPre=/usr/bin/sleep {self.gate_delay}
ExecStart={sys.executable} {os.path.join(HERE, 'audio_probe.py')} ensure-gate --fail-file {self.fail_file}
StandardOutput=append:{self.log('gate-unit')}
StandardError=append:{self.log('gate-unit')}
{self._env()}""")
        self._write(self.engine, f"""[Unit]
Description=CiAYN test: stand-in engine
PartOf={self.pw}
After={self.wp} {self.gate}
Wants={self.gate}
StartLimitIntervalSec=0
[Service]
ExecStart=/usr/bin/pw-loopback -n ciayn-test-standin-u -c 1 -m "[ MONO ]" -i "{{ node.name = {STANDIN_IN} target.object = {GATE} stream.capture.sink = true node.dont-fallback = true node.passive = true node.link-group = ciayn-test-standin-capture }}" -o "{{ node.name = {STANDIN_OUT} media.class = Stream/Output/Audio node.link-group = ciayn-audio filter.smart = true filter.smart.name = ciayn-audio node.passive = true }}"
Restart=always
RestartSec=300ms
StandardOutput=append:{self.log('engine')}
StandardError=append:{self.log('engine')}
{self._env()}""")
        sctl("daemon-reload", check=True)

    def dropin_path(self):
        return os.path.join(self.unit_dir, self.wp + ".d", "50-ciayn-gate-guard.conf")

    def write_dropin(self, nonce, extra_service=""):
        text = f"""[Unit]
Requires={self.gate}
After={self.gate}
[Service]
ExecStart=
ExecStart=/usr/bin/wireplumber -p ciayn-test-guarded
Environment="CIAYN_GATE_GUARD=1" "CIAYN_GATE_GUARD_NONCE={nonce}"
{extra_service}"""
        path = self.dropin_path()
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w") as f:
            f.write(text)
        if path not in self.files:
            self.files.append(path)
        sctl("daemon-reload", check=True)

    def remove_dropin(self):
        try:
            os.remove(self.dropin_path())
        except OSError:
            pass
        sctl("daemon-reload")

    def main_pid(self, unit):
        r = sctl("show", unit, "-p", "MainPID", "--value")
        try:
            return int(r.stdout.strip())
        except ValueError:
            return 0

    def active(self, unit):
        return sctl("is-active", unit).stdout.strip()

    def start_pw(self):
        sctl("start", self.pw, check=True)
        if not wait_for(lambda: os.path.exists(self.s.socket) and self.s.node_id("Dummy-Driver") is not None, 8):
            raise RuntimeError("private PipeWire unit did not come up")

    def close(self):
        units = [self.engine, self.wp, self.gate, self.pw]
        for u in units:          # one per call: a multi-unit stop fails as a whole on an unloaded unit
            sctl("stop", u)
        for path in self.files:
            try:
                os.remove(path)
            except OSError:
                pass
        try:
            os.rmdir(os.path.join(self.unit_dir, self.wp + ".d"))
        except OSError:
            pass
        sctl("daemon-reload")
        sctl("reset-failed", *units)
        left = [u for u in units if sctl("show", u, "-p", "LoadState", "--value").stdout.strip() not in
                ("not-found", "")]
        return left


def verify_no_leftovers():
    r = sctl("list-units", "--all", "--plain", "--no-legend", "ciayn-test-*")
    files = [f for f in os.listdir(os.path.join(os.environ["XDG_RUNTIME_DIR"], "systemd", "user"))
             if f.startswith("ciayn-test-")] if os.path.isdir(
        os.path.join(os.environ["XDG_RUNTIME_DIR"], "systemd", "user")) else []
    return r.stdout.strip(), files


def wait_pw_down_up(st, old_pid, timeout=10):
    """After a PipeWire restart: the old daemon is gone and a new one answers."""
    if not wait_for(lambda: st.main_pid(st.pw) not in (0, old_pid), timeout):
        return False
    return wait_for(lambda: st.s.node_id("Dummy-Driver") is not None, timeout)


def g3(n, mode):
    print(f"\n== G3: PipeWire restart x{n}, {mode} mode", flush=True)
    with session() as s:
        s.install_guard()
        st = UnitStack(s, mode)
        try:
            st.install()
            st.write_dropin("g3")
            st.start_pw()
            w = World(s, standin=False)
            w.start_apps()
            if mode == "session":
                sctl("start", st.engine)
            ok = wait_for(lambda: w.routed_ok() and standin_attached(s), 15)
            CHECK(ok, f"G3 {mode}: setup (gate, guarded WirePlumber, stand-in, routed apps)")
            bad, recover, processed = [], [], 0
            for i in range(n):
                om, mm = w.mark(), len(w.mon.lines)
                lm = len(s.read_log("wireplumber"))
                pid = st.main_pid(st.pw)
                if i % 2 == 0:
                    os.kill(pid, signal.SIGKILL)   # unclean exit, no core dump
                else:
                    sctl("restart", st.pw)
                t0 = time.monotonic()
                up = wait_pw_down_up(st, pid)
                w.restart_clients()        # applications reconnect at once
                if mode == "session":
                    sctl("start", st.engine)
                ok = up and wait_for(lambda: w.routed_ok() and standin_attached(s), 15)
                recover.append(round((time.monotonic() - t0) * 1e3))
                time.sleep(0.6)
                r = raw_since(w, om, mm, lm)
                processed += r["blocks"]["processed"]
                if not ok or not is_clean(r):
                    bad.append((i, ok, {u: st.active(u) for u in (st.pw, st.gate, st.wp, st.engine)},
                                sctl("status", "--no-pager", "-n", "8", st.wp, st.gate).stdout[-2500:], r))
            CHECK(not bad and processed > 0,
                  f"G3 {mode}: {n} x PipeWire restart (SIGKILL auto-restart / systemctl restart), "
                  "applications reconnecting before WirePlumber: 0 raw links / blocks",
                  recover_ms_median=statistics.median(recover), failures=bad[:3])
            # G5b: gate creation failure during a PipeWire restart.
            if mode == "session":
                open(st.fail_file, "w").close()
                om, mm, lm = w.mark(), len(w.mon.lines), len(s.read_log("wireplumber"))
                pid = st.main_pid(st.pw)
                sctl("restart", st.pw)
                wait_pw_down_up(st, pid)
                w.restart_clients()
                time.sleep(3.0)
                r = raw_since(w, om, mm, lm)
                CHECK(st.active(st.gate) != "active" and st.active(st.wp) != "active" and is_clean(r)
                      and not any(app_links(s).get(a) for a in ROUTED),
                      "G5b: gate creation fails during a PipeWire restart: WirePlumber not started, nothing linked, 0 raw",
                      gate=st.active(st.gate), wp=st.active(st.wp), blocks=r["blocks"])
                os.remove(st.fail_file)
                sctl("reset-failed", st.gate, st.wp)
                sctl("start", st.wp)
                CHECK(wait_for(lambda: w.routed_ok(), 10) and is_clean(raw_since(w, om, mm, lm)),
                      "G5b: Retry after the fault is removed: gate, guarded WirePlumber, routed apps, still 0 raw")
            w.close()
        finally:
            left = st.close()
            CHECK(not left, f"G3 {mode}: test units removed", left=left)


# -- enable / disable prototype (the rev. 6 E0-E4 sequence of ciayn-routing) --

def off_direct(s, dump=None):
    """CiAYN off: targetless streams on the default output, the explicit one
    on its own target."""
    links = app_links(s, dump)
    return all(links.get(a) == {SINK} for a in ROUTED[:2]) and links.get(EXPLICIT) == {ALT}


def muted(s, dump=None):
    """No test playback stream linked to anything but the gate."""
    return not any((t or set()) - {GATE} for t in app_links(s, dump).values())


def enable(st, w, nonce, fault=None, at_e2=None):
    """Rev. 6 order. Returns (state, step, detail). From E2 on, no stock
    WirePlumber runs with the gate present; the engine starts only after E3."""
    s = st.s
    # E1: units + drop-in (with the nonce), daemon-reload, verified.
    try:
        if fault == "E1":
            raise OSError("drop-in write failed (injected)")
        st.write_dropin(nonce, extra_service="ExecStartPre=/bin/false\n" if fault == "E2" else "")
        shown = sctl("show", st.wp, "-p", "ExecStart", "-p", "Environment").stdout
        if "ciayn-test-guarded" not in shown or nonce not in shown:
            raise OSError("drop-in not effective")
    except OSError as e:
        st.remove_dropin()
        return "failed", "E1", str(e)
    # E2: controlled restart: stop the stock WirePlumber, gate unit (Requires),
    # guarded WirePlumber.
    if fault == "gate":
        open(st.fail_file, "w").close()
    old = st.main_pid(st.wp)
    if at_e2 is not None:
        at_e2()
    sctl("restart", st.wp)
    up = wait_for(lambda: st.active(st.wp) == "active" and st.main_pid(st.wp) not in (0, old), 5)
    if fault == "gate":
        os.remove(st.fail_file)
    if not up:
        if st.active(st.gate) == "failed":
            return "failed", "E2", "gate creation failed (WirePlumber held by Requires=)"
        return "failed", "E2", f"WirePlumber not active after restart ({st.active(st.wp)})"
    # E3: gate identity, activation echo from this WirePlumber, routing state.
    if len(gates(s)) != 1:
        return "failed", "E3", f"{len(gates(s))} gates"
    if not wait_for(lambda: guard_effective(s, nonce, st.main_pid(st.wp)), 5):
        return "failed", "E3", f"no activation echo (status {guard_status(s)}, wp {st.active(st.wp)})"
    if not wait_for(lambda: w.routed_ok(), 5):
        return "failed", "E3", f"routing not confined: {app_links(s)}"
    # E4: engine.
    sctl("start", st.engine)
    if not wait_for(lambda: standin_attached(s), 8):
        return "failed", "E4", "engine did not attach"
    return "processing", "E4", "ok"


def disable(st, w):
    """Explicit Turn off: engine stop, disarm, gate removal, drop-in removal.
    WirePlumber is started only if it is not running (activation failure)."""
    s = st.s
    sctl("stop", st.engine)
    guard_disarm(s)
    sctl("stop", st.gate)
    remove_gate(s)
    st.remove_dropin()
    sctl("reset-failed", st.wp, st.gate)
    if st.active(st.wp) != "active":
        sctl("start", st.wp)


def reset_to_stock(st, w):
    """Test reset between iterations: stock (unguarded) WirePlumber running,
    applications direct (CiAYN off)."""
    disable(st, w)
    sctl("restart", st.wp)
    return wait_for(lambda: off_direct(st.s), 8)


def recorder_lag():
    """Calibration for the prefix rule. pw-cat writes the recording file
    through a stdio buffer, in fixed chunks: at any mark, up to chunk-1 bytes
    of audio from BEFORE the mark are still buffered and land in the file
    after it. Measured here (file growth increments while playing), giving
    the largest prefix (in 10 ms blocks) that can be pre-mark audio."""
    with session() as s:
        s.start_pipewire()
        out = SelfRecordingSink(s, priority=3000)
        s.start_wireplumber(profile="ciayn-test")
        a = App(s, 9)
        wait_for(lambda: app_links(s).get(a.name) == {SINK}, 5)
        time.sleep(1.0)
        incs, last, t0 = [], None, time.monotonic()
        while time.monotonic() - t0 < 2.0:
            z = os.path.getsize(out.files[-1])
            if last is not None and z != last:
                incs.append(z - last)
            last = z
            time.sleep(0.001)
        a.close()
        out.close()
    chunk = max(incs)
    block_bytes = 4 * (RATE // 100)
    RECORDER_LAG.update({"write_chunk_bytes": chunk, "increments_seen": sorted(set(incs)),
                         "chunk_ms": round(chunk / 4 / RATE * 1e3, 1),
                         "max_premark_blocks": -(-chunk // block_bytes)})
    CHECK(bool(incs) and all(i % 4096 == 0 for i in incs),
          "calibration: recorder writes in buffered chunks (multiples of 4 KiB, at most write_chunk_bytes); "
          "pre-mark audio after a mark is bounded by the largest chunk", **RECORDER_LAG)


def g11_g12_g13(n):
    print(f"\n== G11: enable from a running stock WirePlumber x{n}; G12; G13", flush=True)
    with session() as s:
        s.install_guard()
        st = UnitStack(s, "session", gate_delay=0)
        try:
            st.install()
            st.start_pw()
            w = World(s, standin=False)
            w.start_apps()
            CHECK(wait_for(lambda: off_direct(s), 10),
                  "G11: setup: stock WirePlumber, applications playing direct incl. the explicit target (CiAYN off)",
                  links={k: sorted(v) for k, v in app_links(s).items()})
            bad, prefixes, eff_all, timeline, last_direct_ms = [], [], True, None, []
            for i in range(n):
                time.sleep(0.5)
                nonce = uuid.uuid4().hex
                at = {}

                def take():   # window starts at E2 (E1 changes nothing audible: still off)
                    at.update(marks=w.mark(), mm=len(w.mon.lines), lm=len(s.read_log("wireplumber")),
                              t=time.monotonic())
                state, step, detail = enable(st, w, nonce, at_e2=take)
                marks, mm, lm, t_mark = at["marks"], at["mm"], at["lm"], at["t"]
                rm = [t for t, o, i in w.mon.removed(mm) if o.startswith(APP) and not i.startswith(GATE + ":")]
                last_direct_ms.append(round((max(rm) - t_mark) * 1e3) if rm else None)
                eff = guard_effective(s, nonce, st.main_pid(st.wp))
                eff_all &= eff
                time.sleep(0.8)
                r = raw_since(w, marks, mm, lm)
                tr = transition_both(w, marks)
                prefixes.append(tr["raw_prefix_max"])
                # The raw prefix may only be off-state audio from before the E2
                # mark, still in pw-cat's write buffer: at most one write chunk.
                prefix_bounded = tr["raw_prefix_max"] <= RECORDER_LAG["max_premark_blocks"]
                held = (guard_status(s) or {}).get("held", "")
                ok = (prefix_bounded and state == "processing" and not r["links"] and not r["wp_links"] and tr["raw_after"] == 0
                      and tr["out"]["processed"] > 0 and not app_links(s).get(EXPLICIT) and EXPLICIT in held)
                if i == 0:
                    timeline = {"links_created_since_mark": w.mon.created(mm)[:24], "held": held,
                                "out": tr["out"], "alt": tr["alt"]}
                if not ok:
                    bad.append((i, state, step, detail, r, tr, held, last_direct_ms[-1]))
                if not reset_to_stock(st, w):
                    bad.append((i, "reset failed"))
            CHECK(not bad and eff_all,
                  f"G11: {n} x enable from a running stock WirePlumber with 4 playback streams (incl. an explicit "
                  "target on ciayn-test-alt) + a capture stream: from E2 on, 0 links to anything but the gate "
                  "(monitor + WirePlumber log); raw blocks only as pre-E2 off-state audio flushed from the "
                  "recorder's write buffer (prefix <= one write chunk), none after, on either output; "
                  "explicit stream held; engine only after the nonce echo",
                  raw_prefix_blocks=prefixes,
                  last_direct_link_removed_ms_after_e2=last_direct_ms,
                  max_premark_blocks=RECORDER_LAG.get("max_premark_blocks"), first_iteration=timeline,
                  failures=bad[:3])
            REPORT["G11_recorded_direct_tail_blocks_max"] = max(prefixes)

            # G12: injected activation failures.
            for fault in ("E1", "gate", "E2", "E3-load", "E3-echo"):
                time.sleep(0.5)
                marks, mm, lm = w.mark(), len(w.mon.lines), len(s.read_log("wireplumber"))
                if fault == "E3-load":
                    s.install_guard("this is not lua (\n")
                elif fault == "E3-echo":
                    s.install_guard(patched(ENABLE_ECHO="false"))
                nonce = uuid.uuid4().hex
                at = {}

                def take():
                    at.update(marks=w.mark(), mm=len(w.mon.lines), lm=len(s.read_log("wireplumber")))
                state, step, detail = enable(st, w, nonce, fault=fault if fault in ("E1", "gate", "E2") else None,
                                             at_e2=take)
                if at:
                    marks, mm, lm = at["marks"], at["mm"], at["lm"]
                time.sleep(1.0)
                r = raw_since(w, marks, mm, lm)
                tr = transition_both(w, marks)
                engine_started = st.active(st.engine) == "active"
                if fault == "E1":
                    CHECK(state == "failed" and step == "E1" and off_direct(s) and not os.path.exists(st.dropin_path())
                          and not gates(s) and not engine_started,
                          "G12 E1: drop-in write failure: reported, nothing left behind, still off (direct, "
                          "explicit), engine not started", state=state, step=step, detail=detail)
                    continue
                want = {"gate": ("E2",), "E2": ("E2",), "E3-load": ("E2", "E3"), "E3-echo": ("E3",)}[fault]
                CHECK(state == "failed" and step in want and muted(s) and not r["links"] and not r["wp_links"]
                      and tr["raw_after"] == 0 and tr["raw_prefix_max"] <= RECORDER_LAG["max_premark_blocks"] and tr["processed"] == 0 and not engine_started
                      and not guard_effective(s, nonce, st.main_pid(st.wp)),
                      f"G12 {fault}: failed: guard-activation at {'/'.join(want)}; muted (incl. the explicit "
                      "stream); 0 raw links, no raw block after the pre-E2 tail; engine not started; "
                      "guard not reported effective",
                      state=state, step=step, detail=detail, out=tr["out"], alt=tr["alt"])
                # Retry after the fault is removed, then Turn off.
                s.install_guard()
                sctl("reset-failed", st.wp, st.gate)
                nonce2 = uuid.uuid4().hex
                state2, step2, d2 = enable(st, w, nonce2)
                CHECK(state2 == "processing", f"G12 {fault}: Retry after removing the fault succeeds",
                      state=state2, step=step2, detail=d2)
                disable(st, w)
                CHECK(wait_for(lambda: off_direct(s), 8),
                      f"G12 {fault}: Turn off: normal direct linking (explicit target direct again)")
                reset_to_stock(st, w)

            # G13: guard lost behind CiAYN's back.
            nonce = uuid.uuid4().hex
            state, _, _ = enable(st, w, nonce)
            marks, mm, lm = w.mark(), len(w.mon.lines), len(s.read_log("wireplumber"))
            st.remove_dropin()                      # outside CiAYN
            sctl("restart", st.wp)
            t0 = time.monotonic()
            detected = wait_for(lambda: not guard_effective(s, nonce, st.main_pid(st.wp)), 3)
            dt = round((time.monotonic() - t0) * 1e3)
            sctl("stop", st.engine)                 # what ciayn-routing does on guard-lost
            time.sleep(1.0)
            r = raw_since(w, marks, mm, lm)
            CHECK(state == "processing" and detected and st.active(st.engine) != "active",
                  "G13: guard lost (WirePlumber restarted without the drop-in) detected, engine stopped",
                  detect_ms=dt)
            REPORT["G13_raw_after_manual_guard_removal (out of scope, reported)"] = {
                "links": len(r["links"]), "wp_links": len(r["wp_links"]), "out": r["out"], "alt": r["alt"]}
            w.close()
        finally:
            left = st.close()
            CHECK(not left, "G11-G13: test units removed", left=left)


# -- G14: explicit targets while enabled --------------------------------------

def alt_serial(s):
    return s.node_props(s.nodes()[s.node_id(ALT)])["object.serial"]


def move(s, app, target_serial=None):
    """Runtime move as pactl move-sink-input does: target.object in the
    default metadata (None: remove the key, back to the default)."""
    nid = str(s.node_id(app))
    if target_serial is None:
        return s.run(["pw-metadata", "-n", "default", "-d", nid, "target.object"])
    return s.run(["pw-metadata", "-n", "default", nid, "target.object", str(target_serial), "Spa:Id"])


def confine_order_ok(log, app):
    """For each held-confine line of the app's session item: until that item's
    next find-defined-target line (a new select-target event), no
    prepare-link or link-target line for it. Returns (ok, n_held_lines,
    offending lines)."""
    lines = log.splitlines()
    held_lines = [ln for ln in lines if f"confine: {app} " in ln and ": held" in ln]
    ptrs = {re.search(r"<(WpSiAudioAdapter:0x[0-9a-f]+)>", ln).group(1) for ln in held_lines}
    bad = []
    for p in ptrs:
        blocked = None
        for ln in (x for x in lines if p in x):
            if "confine:" in ln and ": held" in ln:
                blocked = ln
            elif "find-defined-target" in ln:
                blocked = None
            elif blocked and ("prepare-link" in ln or "link-target" in ln):
                bad.append((blocked[-120:], ln[-120:]))
    return (bool(held_lines) and not bad), len(held_lines), bad[:4]


def g14_session(variant_text, nonce):
    s = session()
    s.__enter__()
    s.install_guard(variant_text)
    s.start_pipewire()
    w = World(s)                                    # out + alt exist before WirePlumber
    gid = ensure_gate(s, os.path.join(s.runtime, "lock"))
    w.start_apps()                                  # incl. app-4 -> alt, before WirePlumber
    time.sleep(0.4)
    return s, w, gid


def g14_core(variant_text):
    """(a) initial explicit target, (f) bypass on/off. Returns raw evidence."""
    s, w, gid = g14_session(variant_text, "g14c")
    try:
        marks, mm = w.mark(), len(w.mon.lines)
        s.start_wireplumber(profile="ciayn-test-guarded", extra_env=guard_env("g14c"))
        w.start_engine()
        wait_for(lambda: apps_into_gate(s, ROUTED) and standin_attached(s), 8)
        time.sleep(1.0)
        a = raw_since(w, marks, mm, 0)
        s.run(["pw-metadata", "-n", "filters", str(gid), "filter.smart.disabled", "true", "Spa:String:JSON"])
        wait_for(lambda: app_links(s).get(EXPLICIT) == {ALT}, 5)
        time.sleep(0.3)
        lm = len(s.read_log("wireplumber"))
        s.run(["pw-metadata", "-n", "filters", "-d", str(gid), "filter.smart.disabled"])
        wait_for(lambda: apps_into_gate(s, ROUTED), 5)
        time.sleep(0.5)
        marks2, mm2 = w.mark(), len(w.mon.lines)
        time.sleep(1.0)
        f = {"explicit_links_after_bypass_off": sorted(app_links(s).get(EXPLICIT) or []),
             "alt_blocks_after_bypass_off": summary(w.alt.blocks(marks2[1])),
             "links_created": w.mon.raw_events(mm2)}
        return {"a": {"links": a["links"], "wp_links": a["wp_links"], "alt": a["alt"], "out": a["out"]}, "f": f}
    finally:
        w.close()
        s.__exit__(None, None, None)


def g14():
    print("\n== G14: explicit targets while enabled", flush=True)
    s, w, gid = g14_session(None, "g14")
    extra = []
    try:
        marks0, mm0 = w.mark(), len(w.mon.lines)
        s.start_wireplumber(profile="ciayn-test-guarded", extra_env=guard_env("g14"))
        w.start_engine()
        CHECK(wait_for(lambda: w.routed_ok() and standin_attached(s), 8), "G14: setup: guarded, gate, stand-in")
        app4 = w.apps[3]

        def clean_window(label, marks, mm, lm, **more):
            time.sleep(1.0)
            r = raw_since(w, marks, mm, lm)
            ok = is_clean(r)
            return ok, dict(links=r["links"][:4], wp_links=r["wp_links"][:4], out=r["out"], alt=r["alt"], **more)

        # a. initial explicit target (started before WirePlumber; and after).
        time.sleep(1.0)
        ok_a1, ev = clean_window("a", marks0, mm0, 0)
        CHECK(ok_a1 and not app_links(s).get(EXPLICIT) and app4.alive()
              and EXPLICIT in (guard_status(s) or {}).get("held", ""),
              "G14a: explicit target ciayn-test-alt, stream started before WirePlumber: held (no link), alive "
              "(no client error), reported in held; 0 raw on both outputs", held=guard_status(s).get("held"), **ev)
        marks, mm, lm = w.mark(), len(w.mon.lines), len(s.read_log("wireplumber"))
        a5 = App(s, 5, target=ALT)
        extra.append(a5)
        time.sleep(1.0)
        ok, ev = clean_window("a2", marks, mm, lm)
        CHECK(ok and not app_links(s).get(f"{APP}-5") and a5.alive(),
              "G14a: explicit target ciayn-test-alt, stream started while enabled: held, alive; 0 raw", **ev)

        # b. explicit target = the default output: through the gate.
        marks, mm, lm = w.mark(), len(w.mon.lines), len(s.read_log("wireplumber"))
        a6 = App(s, 6, target=SINK)
        extra.append(a6)
        into = wait_for(lambda: apps_into_gate(s, [f"{APP}-6"]), 5)
        ok, ev = clean_window("b", marks, mm, lm)
        CHECK(into and ok and ev["out"]["processed"] > 0 and f"{APP}-6" not in (guard_status(s) or {}).get("held", ""),
              "G14b: explicit target = the gate's destination (the default output ciayn-test-out): resolved to "
              "the gate, processed on the device it asked for; not held; 0 raw",
              **ev)

        # c. runtime move gate -> alt, and back.
        marks, mm, lm = w.mark(), len(w.mon.lines), len(s.read_log("wireplumber"))
        move(s, ROUTED[0], alt_serial(s))
        unlinked = wait_for(lambda: not app_links(s).get(ROUTED[0]), 5)
        ok, ev = clean_window("c", marks, mm, lm)
        held = (guard_status(s) or {}).get("held", "")
        CHECK(unlinked and ok and ROUTED[0] in held,
              "G14c: runtime move (target.object in default metadata) of a playing stream from the gate to "
              "ciayn-test-alt: gate link removed, held; 0 raw", held=held, **ev)
        marks, mm, lm = w.mark(), len(w.mon.lines), len(s.read_log("wireplumber"))
        move(s, ROUTED[0], None)
        back = wait_for(lambda: apps_into_gate(s, [ROUTED[0]]), 5)
        ok, ev = clean_window("c2", marks, mm, lm)
        CHECK(back and ok and ROUTED[0] not in (guard_status(s) or {}).get("held", ""),
              "G14c: move back (target removed): into the gate, no longer held; 0 raw", **ev)

        # d. dont-reconnect + explicit target.
        marks, mm, lm = w.mark(), len(w.mon.lines), len(s.read_log("wireplumber"))
        a7 = App(s, 7, target=ALT, extra="node.dont-reconnect = true")
        extra.append(a7)
        time.sleep(1.0)
        ok, ev = clean_window("d", marks, mm, lm)
        CHECK(ok and not app_links(s).get(f"{APP}-7") and a7.alive(),
              "G14d: node.dont-reconnect stream with an explicit target: held, alive; 0 raw", **ev)

        # e. default output changed to alt while enabled.
        marks, mm, lm = w.mark(), len(w.mon.lines), len(s.read_log("wireplumber"))
        s.run(["wpctl", "set-default", str(s.node_id(ALT))])
        wait_for(lambda: s.default_sink() == ALT, 5)
        time.sleep(0.5)
        ok, ev = clean_window("e", marks, mm, lm)
        CHECK(ok and apps_into_gate(s, ROUTED) and muted(s),
              "G14e: default output changed to ciayn-test-alt while enabled: targetless streams stay in the "
              "gate, nothing linked elsewhere, 0 raw (engine output follows the default: processed on alt)",
              default=s.default_sink(), now={k: sorted(v) for k, v in app_links(s).items()}, **ev)
        s.run(["wpctl", "set-default", str(s.node_id(SINK))])
        wait_for(lambda: s.default_sink() == SINK, 5)
        time.sleep(0.5)

        # f. explicit bypass on (allowed: direct), off (existing link removed, held).
        s.run(["pw-metadata", "-n", "filters", str(gid), "filter.smart.disabled", "true", "Spa:String:JSON"])
        direct = wait_for(lambda: app_links(s).get(EXPLICIT) == {ALT}, 5)
        time.sleep(0.5)
        lm = len(s.read_log("wireplumber"))
        s.run(["pw-metadata", "-n", "filters", "-d", str(gid), "filter.smart.disabled"])
        removed = wait_for(lambda: not app_links(s).get(EXPLICIT) and apps_into_gate(s, ROUTED), 5)
        time.sleep(0.5)                              # drain the bypass audio from the recorders
        marks, mm = w.mark(), len(w.mon.lines)
        ok, ev = clean_window("f", marks, mm, lm)
        alt_after = summary(w.alt.blocks(marks[1]))
        CHECK(direct and removed and ok and alt_after["raw"] == 0,
              "G14f: explicit bypass on: explicit stream direct to ciayn-test-alt (allowed); bypass off: that "
              "existing direct link is removed and the stream held (prepare-link's already-linked path); 0 raw after",
              **ev)

        order, n_held, offending = confine_order_ok(s.read_log("wireplumber"), EXPLICIT)
        CHECK(order,
              "G14h: order: every held-confine line for the explicit stream is followed by no prepare-link / "
              "link-target line for that item (confine runs before prepare-link)",
              held_lines=n_held, offending=offending)

        # g. disarm: explicit stream to its target (off = unprocessed, explicit).
        guard_disarm(s)
        g = wait_for(lambda: app_links(s).get(EXPLICIT) == {ALT}, 5)
        CHECK(g, "G14g: disarm: the explicit stream plays to ciayn-test-alt (CiAYN off, explicit)")
    finally:
        for a in extra:
            a.close()
        w.close()
        s.__exit__(None, None, None)

    # h. negative controls and single layers.
    variants = {
        "no confine, no confine-in-veto (negative control)": patched(ENABLE_CONFINE="false", CONFINE_IN_VETO="false"),
        "veto layer only (no confine hook)": patched(ENABLE_CONFINE="false"),
        "confine hook only (no confine-in-veto)": patched(CONFINE_IN_VETO="false"),
    }
    res = {k: g14_core(v) for k, v in variants.items()}

    def a_raw(r):
        return bool(r["a"]["links"] or r["a"]["wp_links"] or r["a"]["alt"]["raw"])

    def f_raw(r):
        return bool(r["f"]["explicit_links_after_bypass_off"] or r["f"]["alt_blocks_after_bypass_off"]["raw"])

    neg = res["no confine, no confine-in-veto (negative control)"]
    CHECK(a_raw(neg) and f_raw(neg),
          "G14h: negative control: without the confine layers, (a) and (f) DO leak raw audio to ciayn-test-alt "
          "(the detectors see it)", a=neg["a"], f=neg["f"])
    vo = res["veto layer only (no confine hook)"]
    CHECK(not a_raw(vo),
          "G14h: veto layer alone blocks a new explicit link (a); (f) reported (veto cannot remove an existing link)",
          f_leaks=f_raw(vo), f=vo["f"])
    co = res["confine hook only (no confine-in-veto)"]
    CHECK(not a_raw(co) and not f_raw(co), "G14h: confine hook alone: (a) and (f) clean", a=co["a"], f=co["f"])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--only", help="comma-separated test ids (G0,G1,G2,G3,G4,G5,G6,G7,G8,G11)")
    ap.add_argument("--quick", action="store_true", help="fewer iterations")
    a = ap.parse_args()
    only = set(a.only.split(",")) if a.only else None
    q = a.quick

    def want(t):
        return only is None or t in only

    real_wp = subprocess.run(["systemctl", "--user", "show", "wireplumber.service", "-p", "MainPID", "--value"],
                             capture_output=True, text=True).stdout.strip()
    try:
        if want("G0"):
            g0()
        if want("G1"):
            g1()
        if want("G2"):
            g2(10 if q else 50)
        if want("G4"):
            g4(3 if q else 10)
        if want("G5"):
            g5a()
        if want("G6"):
            g6()
        if want("G7"):
            g7()
        if want("G8"):
            g8_g9_g10()
        if want("G11"):
            g11a()
        if want("G3"):
            g3(6 if q else 25, "session")
            g3(6 if q else 25, "persistent")
        if want("G11"):
            recorder_lag()
            g11_g12_g13(5 if q else 20)
        if want("G14"):
            g14()
    finally:
        units, files = verify_no_leftovers()
        CHECK(not units and not files, "cleanup: no ciayn-test-* units or unit files left", units=units, files=files)
        after = subprocess.run(["systemctl", "--user", "show", "wireplumber.service", "-p", "MainPID", "--value"],
                               capture_output=True, text=True).stdout.strip()
        CHECK(after == real_wp, "the real wireplumber.service was not restarted", before=real_wp, after=after)
    print(json.dumps({"pass": CHECK.ok, "report": REPORT, "results": CHECK.results}, indent=1, default=str))
    return 0 if CHECK.ok else 1


if __name__ == "__main__":
    sys.exit(main())
