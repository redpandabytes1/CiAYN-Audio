# SPDX-License-Identifier: GPL-3.0-or-later
"""Deterministic M19 routing tests for tools/ciayn-routing: enable (E0-E4),
retry, disable, status/safety, restart, against a simulated systemd user
manager and PipeWire graph (FakeWorld). No real systemctl, PipeWire or
WirePlumber is called: every command goes to the world through the module's
run(). Used by ciayn_routing_test.py.

The world models the behaviour the design relies on (verified live in
tests/live): WirePlumber restarted with the drop-in starts the gate unit
first (Requires=) and fails if the gate cannot be created; a guarded
WirePlumber publishes the activation echo; a stock WirePlumber links the test
application directly to the output unless the gate exists.
"""

import argparse
import contextlib
import io
import json
import os
import re
import shutil
import subprocess
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
GUARD_SRC = os.path.join(os.path.dirname(os.path.dirname(HERE)), "packaging", "wireplumber")


class R:
    def __init__(self, rc=0, out="", err=""):
        self.returncode, self.stdout, self.stderr = rc, out, err


class FakeWorld:
    def __init__(self, cr, home, binary, mode_test=False):
        self.cr, self.home, self.binary = cr, home, binary
        self.paths = cr.Paths(home)
        self.names = cr.Names("ciayn-test-w") if mode_test else cr.Names()
        self.version = "0.5.19"
        self.faults = set()
        self.calls = []
        self.events = []            # ordered observations ("raw", "disarm", ...)
        self.pid = 1000
        self.wp_pid = self._next_pid()
        self.units = {u: {"ActiveState": "inactive", "Result": "success", "MainPID": "0",
                          "UnitFileState": "static"} for u in (self.names.gate, self.names.engine)}
        self.units[self.names.wireplumber] = {"ActiveState": "active", "Result": "success",
                                              "MainPID": str(self.wp_pid), "UnitFileState": "enabled"}
        self.loaded_dropin = None   # drop-in text as of the last daemon-reload
        self.extra_dropins = []     # foreign drop-in paths
        self.wp_guarded = False
        self.guard_state = None     # None | "armed" | "disarmed"
        self.guard_nonce = None
        self.gate = False
        self.engine = False
        self.app_target = "alsa_out"
        self.enabled_units = set()

    def _next_pid(self):
        self.pid += 1
        return self.pid

    # -- graph ---------------------------------------------------------------

    def relink(self):
        """WirePlumber's decision for the targetless test application."""
        wp = self.units[self.names.wireplumber]["ActiveState"] == "active"
        if not wp:
            self.app_target = None
        elif self.gate and (not self.wp_guarded or self.guard_state in ("armed", "disarmed")):
            self.app_target = "unconfined" if "unconfined" in self.faults else "gate"
        elif self.wp_guarded and self.guard_state == "armed":
            self.app_target = None      # hold: gate not registered
        else:
            self.app_target = "alsa_out"
        if self.guard_state == "armed" and self.app_target not in ("gate", None):
            self.events.append("raw")

    def dump(self):
        def node(i, name, cls, group=None, extra=None):
            p = {"node.name": name, "media.class": cls}
            if group:
                p["node.link-group"] = group
            p.update(extra or {})
            return {"id": i, "type": "PipeWire:Interface:Node", "info": {"props": p}}
        g = [node(10, "alsa_out", "Audio/Sink"), node(30, "firefox", "Stream/Output/Audio"),
             {"id": 900, "type": "PipeWire:Interface:Metadata", "props": {"metadata.name": "default"},
              "metadata": [{"subject": 0, "key": "default.audio.sink", "value": {"name": "alsa_out"}}]}]
        if self.gate:
            g.append(node(20, "ciayn-audio-sink", "Audio/Sink", "ciayn-audio",
                          {"ciayn.gate": "1", "ciayn.gate.instance": "ab" * 16, "filter.smart": "true"}))
        if self.engine:
            g.append(node(21, "ciayn-audio-output", "Stream/Output/Audio", "ciayn-audio", {"client.id": 85}))
            g.append({"id": 85, "type": "PipeWire:Interface:Client",
                      "info": {"props": {"application.process.id": 4242}}})
            g.append({"id": 61, "type": "PipeWire:Interface:Link", "info": {"output-node-id": 21, "input-node-id": 10}})
        target = {"gate": 20, "alsa_out": 10, "unconfined": 10}.get(self.app_target)
        if target is not None:
            g.append({"id": 60, "type": "PipeWire:Interface:Link", "info": {"output-node-id": 30, "input-node-id": target}})
        if self.guard_state is not None and self.units[self.names.wireplumber]["ActiveState"] == "active":
            items = [{"subject": 0, "key": "state", "value": self.guard_state}]
            if self.guard_nonce:
                items.append({"subject": 0, "key": "active", "value": f"{self.guard_nonce} 2"})
            g.append({"id": 950, "type": "PipeWire:Interface:Metadata", "props": {"metadata.name": "ciayn-guard"},
                      "info": {"props": {"client.id": 77}}, "metadata": items})
            g.append({"id": 77, "type": "PipeWire:Interface:Client",
                      "info": {"props": {"application.process.id": self.wp_pid}}})
        return g

    # -- systemd -------------------------------------------------------------

    def dropin_paths(self):
        found = []
        for mode in ("session", "persistent"):
            r = self.cr.Routing(self.paths, self.names, mode)
            if os.path.isfile(r.dropin_path()):
                found.append(r.dropin_path())
        return found

    def start_gate(self):
        if "gate" in self.faults:
            self.units[self.names.gate].update(ActiveState="failed", Result="exit-code")
            return False
        self.units[self.names.gate].update(ActiveState="active", Result="success")
        self.gate = True
        return True

    def restart_wp(self):
        wp = self.units[self.names.wireplumber]
        wp.update(ActiveState="inactive", MainPID="0")
        self.guard_state, self.guard_nonce, self.wp_guarded = None, None, False
        self.relink()                       # stopped: links gone
        text = self.loaded_dropin
        if text:
            if not self.start_gate():
                wp.update(ActiveState="inactive", Result="dependency")
                self.relink()
                return R(1, err="Job failed: dependency")
            if "wp" in self.faults:
                wp.update(ActiveState="failed", Result="exit-code")
                self.relink()
                return R(1, err="wireplumber failed")
            self.wp_guarded = True
            self.guard_state = "armed"
            m = re.search(r"CIAYN_GATE_GUARD_NONCE=([0-9a-f]+)", text)
            self.guard_nonce = None if "no-echo" in self.faults else m.group(1)
        self.wp_pid = self._next_pid()
        wp.update(ActiveState="active", MainPID=str(self.wp_pid), Result="success")
        self.relink()
        return R()

    def systemctl(self, args):
        cmd, rest = args[0], args[1:]
        if cmd == "daemon-reload":
            if "reload" in self.faults:
                return R(1, err="reload failed")
            texts = [open(p).read() for p in self.dropin_paths()]
            self.loaded_dropin = texts[0] if texts else None
            return R()
        if cmd == "show":
            unit = rest[0]
            props = [a.split("=", 1)[1] for a in rest if a.startswith("--property=")]
            props += [rest[i + 1] for i, a in enumerate(rest) if a == "-p"]
            props = ",".join(props).split(",")
            u = dict(self.units.get(unit, {"ActiveState": "inactive", "LoadState": "not-found"}))
            u.setdefault("LoadState", "loaded")
            out = []
            for p in props:
                if p == "ExecStart" and unit == self.names.wireplumber:
                    argv = "/usr/bin/wireplumber"
                    if self.loaded_dropin:
                        argv += " -p " + self.names.guarded_profile
                    out.append(f"ExecStart={{ path=/usr/bin/wireplumber ; argv[]={argv} ; ignore_errors=no }}")
                elif p == "Environment" and unit == self.names.wireplumber:
                    m = re.search(r'Environment=(.*)', self.loaded_dropin or "")
                    out.append("Environment=" + (m.group(1).replace('"', "") if m else ""))
                elif p == "DropInPaths" and unit == self.names.wireplumber:
                    out.append("DropInPaths=" + " ".join(self.extra_dropins + self.dropin_paths()))
                elif p in u:
                    out.append(f"{p}={u[p]}")
            return R(0, "\n".join(out) + "\n")
        if cmd == "restart" and rest == [self.names.wireplumber]:
            return self.restart_wp()
        if cmd == "start" and rest == [self.names.wireplumber]:
            if self.units[self.names.wireplumber]["ActiveState"] == "active":
                return R()
            return self.restart_wp()
        if cmd in ("start", "restart") and rest == [self.names.engine]:
            if cmd == "restart":
                self.engine = False
            if self.units[self.names.gate]["ActiveState"] != "active" and not self.start_gate():
                return R(1, err="dependency failed")
            if "engine" in self.faults:
                self.units[self.names.engine].update(ActiveState="failed", Result="timeout")
                return R(1, err="Job for engine failed (timeout)")
            self.engine = True
            self.units[self.names.engine].update(ActiveState="active", Result="success", MainPID="4242")
            self.events.append("engine-start")
            return R()
        if cmd == "stop":
            for unit in rest:
                if unit == self.names.engine and self.engine:
                    self.engine = False
                    self.events.append("engine-stop")
                if unit in self.units and self.units[unit]["ActiveState"] == "active":
                    self.units[unit]["ActiveState"] = "inactive"
                # systemd: stopping a unit also stops the units that Require it.
                # The loaded drop-in makes WirePlumber require the gate unit.
                wp = self.units[self.names.wireplumber]
                if (unit == self.names.gate and self.loaded_dropin and "Requires=" + self.names.gate
                        in self.loaded_dropin and wp["ActiveState"] == "active"):
                    self.events.append("wp-stopped-by-gate")
                    wp.update(ActiveState="inactive", MainPID="0")
                    self.guard_state, self.guard_nonce, self.wp_guarded = None, None, False
                    self.relink()
            return R()
        if cmd == "reset-failed":
            for unit in rest:
                if unit in self.units and self.units[unit]["ActiveState"] == "failed":
                    self.units[unit].update(ActiveState="inactive", Result="success")
            return R()
        if cmd in ("enable", "disable"):
            names = [a for a in rest if not a.startswith("--")]
            (self.enabled_units.update if cmd == "enable" else self.enabled_units.difference_update)(names)
            return R()
        return R()

    # -- dispatcher ----------------------------------------------------------

    def run(self, cmd, check=False, timeout=20, pw=False):
        self.calls.append(list(cmd))
        if cmd[:2] == ["systemctl", "--user"]:
            return self.systemctl(cmd[2:])
        if cmd == ["pw-dump"]:
            return R(0, json.dumps(self.dump()))
        if cmd[:1] == ["wireplumber"]:
            return R(0, f"wireplumber\nCompiled with libwireplumber {self.version}\n"
                        f"Linked with libwireplumber {self.version}\n")
        if cmd[:3] == ["pw-metadata", "-n", "ciayn-guard"] and "disarm" in cmd:
            self.events.append("disarm")
            self.guard_state = "disarmed"
            self.relink()
            return R()
        if cmd[:3] == ["pw-metadata", "-n", "filters"]:
            return R()
        if len(cmd) >= 3 and cmd[1:3] == ["--gate", "remove"]:
            self.events.append("gate-remove")
            self.gate = False
            self.relink()
            return R(0, '{"ok":true,"removed":1}')
        raise AssertionError(f"unexpected command {cmd}")


@contextlib.contextmanager
def world(cr, make_binary, mode_test=False, install_guard=True):
    tmp = tempfile.mkdtemp(prefix="ciayn-routing-world-")
    home = os.path.join(tmp, "home")
    os.makedirs(home)
    w = FakeWorld(cr, home, make_binary(tmp), mode_test)
    if install_guard:
        cr.guard_install(w.paths, GUARD_SRC, log=lambda m: None)
    saved = cr.run
    cr.run = w.run
    try:
        yield w
    finally:
        cr.run = saved
        shutil.rmtree(tmp, ignore_errors=True)


def args_for(w, **kw):
    a = dict(persistent=False, preset="startup", preset_dir=None, binary=w.binary, guard_source=GUARD_SRC,
             no_systemctl=False, json=True, test_runtime=None, test_env=None)
    a.update(kw)
    return argparse.Namespace(**a)


def quietly(fn, *a):
    out, err = io.StringIO(), io.StringIO()
    with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
        rc = fn(*a)
    return rc, out.getvalue(), err.getvalue()


def status(cr, w, **kw):
    rc, out, _ = quietly(cr.cmd_status, args_for(w, **kw), w.paths, w.names)
    return json.loads(out)


def sys_calls(w, verb):
    return [c for c in w.calls if c[:3] == ["systemctl", "--user", verb]]


# --------------------------------------------------------------------------

def test_enable_session(cr, check, make_binary, snapshot):
    with world(cr, make_binary) as w:
        before = snapshot(w.home)
        old_wp = w.wp_pid
        rc, out, err = quietly(cr.cmd_enable, args_for(w), w.paths, w.names)
        r = cr.Routing(w.paths, w.names, "session")
        check(rc == 0 and "enabled" in out, "enable (session): E0-E4 succeed")
        gate = open(r.unit_path(w.names.gate)).read()
        eng = open(r.unit_path(w.names.engine)).read()
        drop = open(r.dropin_path()).read()
        check(f"ExecStart={w.binary} --gate ensure" in gate and "Type=oneshot" in gate and "RemainAfterExit=yes" in gate
              and "BindsTo=pipewire.service" in gate and "Before=wireplumber.service" in gate
              and "StartLimitBurst=10" in gate and "StartLimitIntervalSec=60" in gate
              and "OnFailure=ciayn-audio-failed@%n.service" in gate,
              "gate unit: oneshot ensure, bound to PipeWire, before WirePlumber, bounded, notifier")
        check("Type=notify" in eng and "WatchdogSec=3" in eng and "Requires=ciayn-gate.service" in eng
              and "RestartPreventExitStatus=3" in eng and "Restart=always" in eng and "StartLimitBurst=8" in eng
              and "RestartSec=1" in eng and "RestartSteps" not in eng
              and f"ExecStart={w.binary} --smart --preset startup --preset-dir {w.paths.presets}" in eng
              and "PartOf=pipewire.service" in eng,
              "engine unit: notify + watchdog, requires the gate, bounded restarts, preset passed")
        nonce = r.nonce()
        check("ExecStart=\nExecStart=/usr/bin/wireplumber -p ciayn-guarded" in drop
              and "Requires=ciayn-gate.service" in drop and nonce and len(nonce) == 32
              and f'"CIAYN_GATE_GUARD_NONCE={nonce}"' in drop and '"CIAYN_GATE_GUARD=1"' in drop,
              "WirePlumber drop-in: guarded profile, requires the gate, start token and a fresh nonce")
        order = [c[3] if len(c) > 3 else c[2] for c in w.calls if c[:2] == ["systemctl", "--user"]
                 and c[2] in ("daemon-reload", "restart", "start")]
        check(order.index("daemon-reload") < order.index(w.names.wireplumber) < order.index(w.names.engine),
              "order: daemon-reload (E1) < WirePlumber restart (E2) < engine start (E4)")
        check(len(sys_calls(w, "restart")) == 1 and w.wp_pid != old_wp,
              "exactly one controlled WirePlumber restart")
        en = sys_calls(w, "enable")
        start_e = w.calls.index(sys_calls(w, "start")[-1])
        check(en == [["systemctl", "--user", "enable", "--runtime", w.names.engine]]
              and w.calls.index(en[0]) > start_e,
              "session: the engine is wanted by PipeWire (--runtime) only after E4 (restarted after a PipeWire restart)")
        check("raw" not in w.events and w.app_target == "gate", "from E2 on, the application is only ever in the gate")
        after = snapshot(w.home)
        new = sorted(set(after) - set(before))
        check(all(".cache/ciayn-runtime/" in p for p in new) and not [p for p in before if after.get(p) != before[p]],
              "enable writes only the session units, the drop-in and the runtime state", )
        s = status(cr, w)
        check(s["safety"] == "starting" and s["guard"]["effective"] and s["routing_mode"] == "session"
              and s["gate_ids"] == [20],
              "status: engine without a control socket -> starting (muted), guard effective")
        saved = (cr.engine_status, cr.socket_present, cr.running_argv)
        try:
            cr.socket_present = lambda p: True
            cr.running_argv = lambda pid: ["x", "--smart"]
            cr.engine_status = lambda s: {"state": "processing", "observed_rate": 48000,
                                          "readiness": {"r1_capture_linked": True, "r2_output_linked": True,
                                                        "r3_prepared": True, "r4_latch_open": True}}
            check(status(cr, w)["safety"] == "processing", "status: guard effective + R4 -> processing")
            cr.engine_status = lambda s: {"state": "not_ready", "observed_rate": 0,
                                          "readiness": {"r1_capture_linked": True, "r2_output_linked": True,
                                                        "r3_prepared": False, "r4_latch_open": False}}
            check(status(cr, w)["safety"] == "ready-idle", "status: R1+R2, no audio yet -> ready-idle")
            cr.engine_status = lambda s: {"state": "processing", "observed_rate": 48000,
                                          "readiness": {"r4_latch_open": False}}
            check(status(cr, w)["safety"] == "starting", "status: latch closed -> never processing")
            # Guard lost: WirePlumber restarted outside CiAYN without the drop-in.
            w.loaded_dropin = None
            w.restart_wp()
            check(status(cr, w)["safety"] == "guard-lost", "status: WirePlumber without the guard -> guard-lost")
        finally:
            cr.engine_status, cr.socket_present, cr.running_argv = saved
        rc, out, err = quietly(cr.cmd_enable, args_for(w), w.paths, w.names)
        check(rc == 0 and "already enabled" in out, "enable again: no-op")
        rc, out, err = quietly(cr.cmd_enable, args_for(w, persistent=True), w.paths, w.names)
        check(rc == 1, "enable --persistent while session routing is on: refused")


def test_disable(cr, check, make_binary, snapshot):
    with world(cr, make_binary) as w:
        before = snapshot(w.home)
        quietly(cr.cmd_enable, args_for(w), w.paths, w.names)
        wp_pid = w.wp_pid
        w.events.clear()
        call_mark = len(w.calls)
        # The state a poller sees while the engine is being stopped.
        seen = []
        real_run = w.run

        def spying_run(cmd, *a, **kw):
            if cmd[:4] == ["systemctl", "--user", "stop", w.names.engine] and not seen:
                seen.append(cr.safety_state(cr.analyse_graph(w.dump()),
                                            cr.current_routing(w.paths, w.names), w.names, systemctl=False)[0])
            return real_run(cmd, *a, **kw)
        cr.run = spying_run
        try:
            rc, out, err = quietly(cr.cmd_disable, args_for(w), w.paths, w.names)
        finally:
            cr.run = real_run
        check(seen == ["stopping"], f"disable: reported as 'stopping' (muted), never 'failed', meanwhile ({seen})")
        ev = [e for e in w.events if e in ("engine-stop", "disarm", "gate-remove")]
        check(rc == 0 and ev == ["engine-stop", "disarm", "gate-remove"],
              "disable: engine stopped, then the guard disarmed, then the gate removed")
        check(w.app_target == "alsa_out" and w.wp_pid == wp_pid and "wp-stopped-by-gate" not in w.events,
              "disable: application direct again, WirePlumber not restarted (not stopped with the gate unit: "
              "its drop-in is removed and reloaded before the gate unit stops)")
        calls = w.calls[call_mark:]
        reload_i = [i for i, c in enumerate(calls) if c[:3] == ["systemctl", "--user", "daemon-reload"]]
        stop_gate = [i for i, c in enumerate(calls) if c[:4] == ["systemctl", "--user", "stop", w.names.gate]]
        check(stop_gate and reload_i and min(reload_i) < stop_gate[0],
              "disable order: drop-in removed + daemon-reload before the gate unit is stopped")
        check(w.enabled_units == set(), "disable: the engine's runtime enablement removed")
        check(snapshot(w.home) == before and cr.current_routing(w.paths, w.names) is None,
              "disable: units, drop-in and state removed (HOME as before enable)")
        check(status(cr, w)["safety"] == "off", "status after disable: off")


def test_stray_gate(cr, check, make_binary, snapshot):
    with world(cr, make_binary) as w:
        w.gate = True               # e.g. left by a ciayn-audio --smart started by hand
        w.relink()
        s = status(cr, w)
        check(s["safety"] == "failed" and (s["failure"] or {}).get("step") == "gate" and s["routing_mode"] is None,
              "a gate while routing is off: reported as failed (applications silent), not off")
        rc, out, err = quietly(cr.cmd_disable, args_for(w), w.paths, w.names)
        check(rc == 0 and not w.gate and w.app_target == "alsa_out" and status(cr, w)["safety"] == "off",
              "disable removes a stray gate: applications direct, off")


def test_persistent(cr, check, make_binary, snapshot):
    with world(cr, make_binary) as w:
        rc, out, err = quietly(cr.cmd_enable, args_for(w, persistent=True, preset="demo"), w.paths, w.names)
        r = cr.Routing(w.paths, w.names, "persistent")
        check(rc == 0 and os.path.isfile(r.dropin_path())
              and r.dropin_path().startswith(os.path.join(w.home, ".config", "systemd", "user"))
              and {w.names.gate, w.names.engine} <= w.enabled_units
              and "--preset demo" in open(r.unit_path(w.names.engine)).read(),
              "enable --persistent: units in ~/.config/systemd/user, gate and engine enabled")
        rc, out, err = quietly(cr.cmd_disable, args_for(w), w.paths, w.names)
        check(rc == 0 and not r.present() and not w.enabled_units, "disable (persistent): units disabled and removed")


def test_e0_refusals(cr, check, make_binary, snapshot):
    for label, setup, want in (
            ("unsupported WirePlumber version", lambda w: setattr(w, "version", "0.5.20"), "not supported"),
            ("guard not installed", lambda w: cr.guard_uninstall(w.paths, log=lambda m: None), "guard install"),
            ("foreign ExecStart drop-in", None, "overrides the WirePlumber command line")):
        with world(cr, make_binary) as w:
            if label == "foreign ExecStart drop-in":
                p = os.path.join(w.home, "override.conf")
                with open(p, "w") as f:
                    f.write("[Service]\nExecStart=\nExecStart=/usr/bin/wireplumber -p custom\n")
                w.extra_dropins.append(p)
            else:
                setup(w)
            before = snapshot(w.home)
            rc, out, err = quietly(cr.cmd_enable, args_for(w), w.paths, w.names)
            check(rc == 2 and want in err and snapshot(w.home) == before and not sys_calls(w, "restart")
                  and w.app_target == "alsa_out",
                  f"E0 refuses ({label}): exit 2, nothing written, WirePlumber untouched")
    with world(cr, make_binary) as w:
        w.engine = True
        rc, out, err = quietly(cr.cmd_enable, args_for(w), w.paths, w.names)
        check(rc == 1 and "already running" in err and not sys_calls(w, "restart"),
              "enable refuses while an engine runs outside CiAYN routing")
    with world(cr, make_binary) as w:
        p = os.path.join(w.paths.wp_fragment_dir, "70-mine.conf")
        with open(p, "w") as f:
            f.write("wireplumber.profiles = { main = { hooks.linking.target.prepare-link = disabled } }\n")
        rc, out, err = quietly(cr.cmd_enable, args_for(w), w.paths, w.names)
        check(rc == 2 and "linking hooks" in err, "E0 refuses a user fragment that disables the linking hooks")
    with world(cr, make_binary) as w:
        p = os.path.join(w.paths.wp_fragment_dir, "70-mine.conf")
        with open(p, "w") as f:
            f.write("wireplumber.profiles = {\n  ciayn-guarded = { inherits = [ main ] }\n}\n")
        rc, out, err = quietly(cr.cmd_enable, args_for(w), w.paths, w.names)
        check(rc == 2 and "defines the ciayn-guarded profile" in err, "E0 refuses a foreign definition of ciayn-guarded")
    with world(cr, make_binary) as w:
        p = os.path.join(w.paths.wp_fragment_dir, "70-mine.conf")
        with open(p, "w") as f:
            f.write("# like CiAYN's ciayn-guarded profile\nwireplumber.settings = { device.restore-profile = false }\n")
        rc, out, err = quietly(cr.cmd_enable, args_for(w), w.paths, w.names)
        check(rc == 0, "an unrelated user WirePlumber fragment does not block enabling")
        quietly(cr.cmd_disable, args_for(w), w.paths, w.names)
        check(open(p).read().endswith("wireplumber.settings = { device.restore-profile = false }\n"),
              "the user's own WirePlumber fragment is never changed")


def test_failures(cr, check, make_binary, snapshot):
    with world(cr, make_binary) as w:
        before = snapshot(w.home)
        w.faults.add("reload")
        rc, out, err = quietly(cr.cmd_enable, args_for(w), w.paths, w.names)
        check(rc == 1 and "E1" in err and snapshot(w.home) == before and not sys_calls(w, "restart")
              and w.app_target == "alsa_out",
              "E1 failure: units removed, nothing restarted, still off")
    for fault, step, label in (("gate", "E2", "gate creation fails"), ("wp", "E2", "guarded WirePlumber fails"),
                               ("no-echo", "E3", "no activation echo"),
                               ("unconfined", "E3", "a stream stays linked around the gate"),
                               ("engine", "E4", "the engine never becomes ready")):
        with world(cr, make_binary) as w:
            w.faults.add(fault)
            rc, out, err = quietly(cr.cmd_enable, args_for(w), w.paths, w.names)
            st = cr.current_routing(w.paths, w.names).state()
            s = status(cr, w)
            engine_started = "engine-start" in w.events
            check(rc == 1 and st["failure"]["step"] == step and s["safety"] == "failed"
                  and (fault == "engine" or not engine_started)
                  and w.app_target in (None, "gate", "unconfined" if fault == "unconfined" else "gate"),
                  f"{step} failure ({label}): failed, muted, engine not started before E4")
            check(cr.current_routing(w.paths, w.names).present(), f"{step} failure ({label}): drop-in kept (muted)")
            if fault == "engine":
                check(w.units[w.names.engine]["ActiveState"] != "active" and sys_calls(w, "stop")
                      and sys_calls(w, "stop")[-1][-1] == w.names.engine,
                      "E4 failure: the engine is stopped (no restart loop of a never-ready engine)")
            first = cr.Routing(w.paths, w.names, "session").nonce()
            w.faults.clear()
            rc, out, err = quietly(cr.cmd_retry, args_for(w), w.paths, w.names)
            s = status(cr, w)
            check(rc == 0 and s["safety"] in ("starting", "processing") and s["failure"] is None
                  and cr.Routing(w.paths, w.names, "session").nonce() != first and w.app_target == "gate",
                  f"{step} failure ({label}): retry after the fault is removed enables (fresh nonce)")
            rc, out, err = quietly(cr.cmd_disable, args_for(w), w.paths, w.names)
            check(rc == 0 and w.app_target == "alsa_out", f"{step} failure ({label}): then disable -> direct")
    with world(cr, make_binary) as w:
        w.faults.add("gate")
        quietly(cr.cmd_enable, args_for(w), w.paths, w.names)
        check(w.units[w.names.wireplumber]["ActiveState"] != "active" and w.app_target is None,
              "gate failure at E2: WirePlumber held back, nothing linked (muted)")
        w.faults.clear()
        rc, out, err = quietly(cr.cmd_disable, args_for(w), w.paths, w.names)
        check(rc == 0 and w.units[w.names.wireplumber]["ActiveState"] == "active" and w.app_target == "alsa_out",
              "turn off after a gate failure: WirePlumber started with the stock profile, direct audio")


def test_runtime_failures(cr, check, make_binary, snapshot):
    with world(cr, make_binary) as w:
        quietly(cr.cmd_enable, args_for(w), w.paths, w.names)
        w.units[w.names.engine].update(ActiveState="failed", Result="start-limit-hit")
        s = status(cr, w)
        check(s["safety"] == "failed" and s["failure"]["step"] == "engine",
              "engine start limit hit -> failed (engine), muted")
        rc, out, err = quietly(cr.cmd_retry, args_for(w), w.paths, w.names)
        check(rc == 0 and status(cr, w)["safety"] == "starting", "retry after an engine failure")
        w.units[w.names.gate].update(ActiveState="failed", Result="exit-code")
        check(status(cr, w)["failure"]["step"] == "gate", "gate unit failed -> failed (gate)")


def test_restart_preset(cr, check, make_binary, snapshot):
    with world(cr, make_binary) as w:
        rc, out, err = quietly(cr.cmd_restart, args_for(w, preset="demo"), w.paths, w.names)
        check(rc == 1, "restart while routing is off: refused")
        quietly(cr.cmd_enable, args_for(w), w.paths, w.names)
        wp, n_restart = w.wp_pid, len(sys_calls(w, "restart"))
        w.events.clear()
        cid = "custom:" + "cd" * 16
        rc, out, err = quietly(cr.cmd_restart, args_for(w, preset=cid, preset_dir="/srv/p"), w.paths, w.names)
        eng = open(cr.Routing(w.paths, w.names, "session").unit_path(w.names.engine)).read()
        check(rc == 0 and f"--preset {cid} --preset-dir /srv/p" in eng and w.wp_pid == wp
              and len(sys_calls(w, "restart")) == n_restart + 1 and w.gate and "gate-remove" not in w.events
              and w.app_target == "gate",
              "restart --preset: engine unit rewritten and restarted; gate kept (muted meanwhile), WirePlumber untouched")


def test_test_units(cr, check, make_binary, snapshot):
    n = cr.Names("ciayn-test-abc")
    check(n.wireplumber == "ciayn-test-abc-wp.service" and n.guarded_profile == "ciayn-test-guarded"
          and n.failed == "ciayn-test-abc-failed@.service",
          "--test-units: unit names and the test guarded profile")
    bad = 0
    for p in ("wireplumber", "ciayn-x", "ciayn-test-", "ciayn-test-a b", "../ciayn-test-x"):
        try:
            cr.Names(p)
        except ValueError:
            bad += 1
    check(bad == 5, "--test-units refuses anything not named ciayn-test-*")
    rc, out, err = quietly(cr.main, ["--test-runtime", "/tmp/x", "status"])
    check(rc == 2, "--test-runtime without --test-units: usage error")
    with world(cr, make_binary, mode_test=True) as w:
        rc, out, err = quietly(cr.cmd_enable, args_for(w, test_env=["CIAYN_TEST_FAULT=nan-output"],
                                                       test_runtime="/tmp/priv"), w.paths, w.names)
        r = cr.Routing(w.paths, w.names, "session")
        eng = open(r.unit_path(w.names.engine)).read()
        check(rc == 0 and 'Environment="XDG_RUNTIME_DIR=/tmp/priv"' in eng
              and 'Environment="CIAYN_TEST_FAULT=nan-output"' in eng and "StartLimitBurst=8" in eng
              and "StartLimitIntervalSec=0" in open(r.unit_path(w.names.gate)).read()
              and "-p ciayn-test-guarded" in open(r.dropin_path()).read()
              and "Requires=ciayn-test-w-gate.service" in open(r.dropin_path()).read(),
              "test units: private stack environment, test profile, test unit names")
        rc, out, err = quietly(cr.cmd_enable, args_for(w, persistent=True), w.paths, w.names)
        quietly(cr.cmd_disable, args_for(w), w.paths, w.names)
        rc, out, err = quietly(cr.cmd_enable, args_for(w, persistent=True), w.paths, w.names)
        en = [c for c in w.calls if c[:3] == ["systemctl", "--user", "enable"]]
        check(rc == 0 and en and en[-1][3] == "--runtime",
              "test persistent mode: units enabled with --runtime only (never in ~/.config)")
        quietly(cr.cmd_disable, args_for(w), w.paths, w.names)


def test_held_and_migration(cr, check, make_binary, snapshot):
    check(cr.parse_held("firefox(41)->alsa_out;mpv(52)->bluez_output.x") ==
          [{"stream": "firefox", "id": 41, "target": "alsa_out"},
           {"stream": "mpv", "id": 52, "target": "bluez_output.x"}] and cr.parse_held("") == [],
          "held streams parsed from the guard status (name(id)->target;...)")
    with world(cr, make_binary) as w:
        legacy = cr.Paths(w.home)
        cr.install(legacy, w.binary, "demo", log=lambda m: None)
        check(cr.load_manifest(legacy) is not None, "setup: Milestone 13 installation present")
        rc, out, err = quietly(cr.cmd_enable, args_for(w, persistent=True), w.paths, w.names)
        r = cr.Routing(w.paths, w.names, "persistent")
        eng = open(r.unit_path(w.names.engine)).read()
        check(rc == 0 and cr.load_manifest(legacy) is None and eng.startswith(cr.UNIT_HEADER) and "Type=notify" in eng
              and not os.path.exists(legacy.binary),
              "migration: the M13 install is removed and replaced by the M19 persistent units")
        quietly(cr.cmd_disable, args_for(w), w.paths, w.names)
    with world(cr, make_binary) as w:
        r = cr.Routing(w.paths, w.names, "session")
        os.makedirs(os.path.dirname(r.unit_path(w.names.gate)), exist_ok=True)
        with open(r.unit_path(w.names.gate), "w") as f:
            f.write("[Unit]\nDescription=someone else's\n")
        rc, out, err = quietly(cr.cmd_enable, args_for(w), w.paths, w.names)
        check(rc == 1 and open(r.unit_path(w.names.gate)).read() == "[Unit]\nDescription=someone else's\n",
              "a foreign unit file with our name is never overwritten")


def test_systemd_verify(cr, check, make_binary, snapshot):
    tool = shutil.which("systemd-analyze")
    if tool is None:
        check(True, "systemd-analyze not available: unit verification skipped")
        return
    with tempfile.TemporaryDirectory() as tmp:
        binary = make_binary(tmp)
        n = cr.Names()
        units = {n.gate: cr.gate_unit_text(n, binary), n.engine: cr.engine_unit_text(n, binary, "startup", "/x/p"),
                 n.failed: cr.failed_unit_text(n)}
        for name, text in units.items():
            with open(os.path.join(tmp, name), "w") as f:
                f.write(text)
        env = dict(os.environ, SYSTEMD_UNIT_PATH=tmp + ":")
        r = subprocess.run([tool, "--user", "verify", "--man=no",
                            *[os.path.join(tmp, u) for u in (n.gate, n.engine)]],
                           capture_output=True, text=True, env=env, timeout=60)
        msgs = [l for l in (r.stdout + r.stderr).splitlines() if l.strip()
                and "ciayn" in l.lower() and "Documentation" not in l]
        check(r.returncode == 0 and not msgs, "systemd-analyze --user verify: gate and engine units are clean"
              + (f" ({msgs[:3]})" if msgs else ""))
        d = cr.dropin_text(n, "ab" * 16)
        check(d.count("ExecStart=") == 2 and "\nExecStart=\n" in d, "drop-in resets ExecStart before setting it")


def run_all(cr, check, make_binary, snapshot):
    for t in (test_enable_session, test_disable, test_stray_gate, test_persistent, test_e0_refusals, test_failures,
              test_runtime_failures, test_restart_preset, test_test_units, test_held_and_migration,
              test_systemd_verify):
        t(cr, check, make_binary, snapshot)
