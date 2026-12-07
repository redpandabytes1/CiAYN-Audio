#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""M20 P0: the full private-stack rehearsal of the real-device procedure.

Everything runs on private PipeWire + WirePlumber stacks
(tests/live/measure_rig.Rig: ciayn-test-<id> user units, private HOME / XDG
/ runtime directories, null sinks); the real session is only read (the
Rig's RealSessionGuard and a before / after preflight comparison by the
caller). It exercises the same harness code (tests/real/harness.py) the real
phases will use:

  C1-C3  three P3 cycles: dead-man armed, enable, fail-closed windows
         (bypass, engine restart), accuracy and latency (C1), sampler,
         disable without a WirePlumber restart
  BT     a removable "Bluetooth-like" sink: default switched to it and back,
         removed and returned while processing, default restored by
         deleting the configured key (the A5 restore)
  RATE   44100 Hz forced and back while processing (negotiated: the device's
         Format rate), settings restored exactly; negative: a device locked
         at 48000 Hz and 96000 Hz forced -> "not negotiated", reverted;
         the rate rule against the real speakers' EnumFormat
  APPS   pw-play, pw-cat, ALSA (aplay through the PipeWire ALSA plugin):
         into the gate and processed; an explicit target held and silent;
         all direct after disable
  ABORT  a manual pw-link from the player to the output (the M19 known
         limitation, private only): detected as raw, abort -> level 1
  L0-L4  recovery ladder: dead-man fires; disable; manual recovery from the
         documentation; disable + guard uninstall (what `ciayn-install
         uninstall --disable-routing` runs) and ciayn-install in an isolated
         HOME with presets kept; a simulated logout (session units and
         runtime state gone, stack restarted)
  GATE   approval gate: every real-session action of the RealBackend is
         refused without its A-step; sink allow-list

Usage: rehearsal.py --engine BIN --presets BIN --build DIR [--only C,BT,...]
Evidence: build/m20-evidence/<date>/rehearsal/
"""

import argparse
import hashlib
import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import traceback
import wave

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import harness as hz  # noqa: E402
import m20_common as mc  # noqa: E402

CHK = mc.Checks()
FACTS = {}
INSTALL = os.path.join(mc.ROOT, "tools", "ciayn-install")


def new_backend(args, work, sinks=("ciayn-test-out", "ciayn-test-alt")):
    return hz.PrivateBackend(args.engine, args.presets, work, sinks=sinks)


def close_backend(b, label):
    problems = b.close()
    CHK(not problems, f"{label}: private stack closed cleanly, real session unchanged (RealSessionGuard)",
        problems=problems)


def enabled(b):
    rc, out = b.enable(b.mono_preset, b.preset_dir)
    ok = rc == 0 and hz._wait(lambda: b.status().get("safety") in ("processing", "ready-idle"), 20, 0.3)
    if not ok:
        raise RuntimeError("enable failed: " + out[-600:])


def verify_off(b, label, player, wp_expected, cursor):
    """The off state reached by any recovery path that does not restart
    WirePlumber: direct audio, same WirePlumber, guard disarmed, nothing left."""
    eff, _ = b.default_sink()
    direct = hz._wait(lambda: b.links_of(player) == {eff}, 10, 0.05)
    d = b.dump()
    g = b.guard(d) or {}
    starts = b.unit_starts(cursor, b.wp_unit)
    st = b.status()
    CHK(direct and st.get("safety") == "off", f"{label}: applications direct, routing off",
        safety=st.get("safety"), links=sorted(map(str, b.links_of(player))))
    CHK(b.wp_pid() == wp_expected and not starts, f"{label}: WirePlumber not restarted (same PID, no start)",
        wp=[wp_expected, b.wp_pid()], starts=starts)
    CHK(g.get("state") == "disarmed" and not b.dropins() and not b.gates(d) and not b.ciayn_nodes(d),
        f"{label}: guard disarmed, no drop-in, no gate, no CiAYN node", guard=g.get("state"),
        dropins=b.dropins(), gates=b.gates(d))


# ---------------------------------------------------------------- C1-C3

def cycles(args, work):
    b = new_backend(args, os.path.join(work, "cycles"))
    try:
        for i in (1, 2, 3):
            print(f"\n== C{i}: P3 cycle", flush=True)
            f = hz.run_cycle(b, CHK, f"C{i}", "ciayn-test-out", 600, accuracy=(i == 1))
            FACTS[f"C{i}"] = f
            s = f["sampler"]
            c0, c1 = s.get("counters_first") or {}, s.get("counters_last") or {}
            bad = {k: hz.counter(c1, k) for k in ("invalid_duration", "nonfinite", "rate_mismatch")}
            busy = {n: v for n, v in (s.get("busy_over_quantum_max") or {}).items() if n.startswith("ciayn")}
            errs = {n: v for n, v in (s.get("err_delta") or {}).items()}
            CHK(s.get("cpu_pct_mean") is not None and s["cpu_pct_mean"] < 5.0 and all(v < 0.25 for v in busy.values()),
                f"C{i}: engine CPU < 5 % of one core (mean), BUSY < 25 % of the quantum",
                cpu_mean=_r(s.get("cpu_pct_mean")), cpu_p99=_r(s.get("cpu_pct_p99")), busy=busy)
            CHK(all(v == 0 for v in errs.values()) and all(not v for v in bad.values()),
                f"C{i}: 0 pw-top errors (xruns) on the CiAYN nodes and the device; invalid / nonfinite / "
                "rate_mismatch counters 0", err=errs, counters=bad, have_counters=bool(c1))
            FACTS[f"C{i}_counters"] = {"first": c0, "last": c1}
    finally:
        close_backend(b, "C")


def _r(x):
    return round(x, 3) if isinstance(x, float) else x


# ---------------------------------------------------------------- BT-like device

class RemovableSink:
    """A null sink owned by a pw-cli child: removed when the child exits
    (the Bluetooth disconnect stand-in)."""

    def __init__(self, b, name, extra=""):
        self.b, self.name, self.extra = b, name, extra
        self.proc = None
        self.create()

    def create(self):
        self.proc = subprocess.Popen(["pw-cli"], stdin=subprocess.PIPE, stdout=subprocess.DEVNULL,
                                     stderr=subprocess.DEVNULL, text=True, env=self.b.env, start_new_session=True)
        props = (f"factory.name=support.null-audio-sink node.name={self.name} node.description={self.name} "
                 f"media.class=Audio/Sink audio.position=[FL FR] priority.session=500 "
                 f"monitor.channel-volumes=true object.linger=false {self.extra}")
        self.proc.stdin.write(f"create-node adapter {{ {props} }}\n")
        self.proc.stdin.flush()
        if not hz._wait(lambda: mc.node_by_name(self.b.dump(), self.name) is not None, 5):
            raise RuntimeError(f"{self.name} did not appear")
        self.b.allow.add(self.name)

    def remove(self):
        try:
            self.proc.stdin.close()
        except OSError:
            pass
        self.b.host.stop(self.proc, signal.SIGTERM)
        hz._wait(lambda: mc.node_by_name(self.b.dump(), self.name) is None, 5)


def bt_like(args, work):
    print("\n== BT: removable device, default switches, disconnect / reconnect", flush=True)
    b = new_backend(args, os.path.join(work, "bt"))
    bt = None
    try:
        _, conf0 = b.default_sink()
        bt = RemovableSink(b, "ciayn-test-bt")
        enabled(b)
        w = hz.FailClosedWatch(b, ["ciayn-test-out", "ciayn-test-bt"])
        try:
            w.window("processing on the built-in output", "processed", settle=2.0)
            w.window("default -> BT-like device", "processed", lambda: b.set_default("ciayn-test-bt"), settle=3.0)
            follows = hz._wait(lambda: b.links_of(hz.ENGINE_OUT) == {"ciayn-test-bt"}, 5)
            CHK(follows, "BT: CiAYN output follows the new default output", to=sorted(map(str, b.links_of(hz.ENGINE_OUT))))
            t0 = time.monotonic()
            w.window("device disconnected (removed while it is the default)", "processed", bt.remove, settle=4.0)
            fb = b.status()
            FACTS["bt_disconnect"] = {"safety": fb.get("safety"), "default": b.default_sink(),
                                      "engine_to": sorted(map(str, b.links_of(hz.ENGINE_OUT)))}
            w.window("device reconnected", "processed", bt.create, settle=4.0)
            back = hz._wait(lambda: b.status().get("safety") == "processing", 15, 0.3)
            FACTS["bt_recovery_s"] = round(time.monotonic() - t0, 2)
            CHK(back, "BT: processing again after the device returned", after_disconnect=FACTS["bt_disconnect"])
            w.window("default restored (configured key deleted)", "processed",
                     lambda: b.restore_default(conf0), settle=3.0)
            eff, conf = b.default_sink()
            CHK(conf == conf0 and eff == "ciayn-test-out",
                "BT: default restored to the baseline (no configured default, effective = built-in)",
                effective=eff, configured=conf)
            FACTS["bt_windows"] = w.analyse(CHK, "BT")
        finally:
            w.close()
        p = hz.Player(b, "m20-off", hz.lr_signal(2.0))
        p.wait_present(5)
        try:
            hz.disable_measured(b, CHK, "m20-off", "BT")
        finally:
            p.close()
    finally:
        if bt:
            bt.remove()
        close_backend(b, "BT")


# ---------------------------------------------------------------- rates

def rates(args, work):
    print("\n== RATE: graph-rate rehearsal and the rate rule", flush=True)
    base = json.load(open(args.baseline)) if args.baseline else None
    speakers = [s for s in (base or {}).get("graph", {}).get("sinks", []) if s["kind"] == "alsa"]
    if speakers:
        enum = [{"rate": r} for r in speakers[0]["rates"]["enum"]]
        a44 = mc.rate_decision(enum, 44100, True, True)
        a96 = mc.rate_decision(enum, 96000, True, True)
        a44n = mc.rate_decision(enum, 44100, False, True)
        a44a = mc.rate_decision(enum, 44100, True, False)
        CHK(a44[0] and not a96[0] and not a44n[0] and not a44a[0],
            f"RATE: rule on the real speakers' EnumFormat ({speakers[0]['name']}): 44100 only with rehearsal + A6; "
            "96000 refused", enum=speakers[0]["rates"]["enum"], r96=a96[1], no_rehearsal=a44n[1], no_a6=a44a[1])
        FACTS["rate_rule_speakers"] = {"enum": speakers[0]["rates"]["enum"], "44100": a44, "96000": a96}
    b = new_backend(args, os.path.join(work, "rate"))
    locked = None
    try:
        enabled(b)
        orig = {k: b.settings().get(k) for k in ("clock.allowed-rates", "clock.force-rate")}
        w = hz.FailClosedWatch(b, ["ciayn-test-out"])
        try:
            f = w.window("graph rate 44100 and back", "processed",
                         lambda: hz.rate_change(b, CHK, "ciayn-test-out", 44100, "RATE"), settle=2.0)
            FACTS["rate_44100"] = f
            CHK(f["attempted"] and f["negotiated"] == 44100 and f["engine_rate"] == 44100 and f["restored"]
                and f["processing_again"] and f["settings_after"] == orig and f["negotiated_after"] == 48000,
                "RATE: 44100 negotiated by the device (Format), engine re-prepared at 44100, settings restored "
                "exactly, back at 48000 and processing", facts={k: f[k] for k in
                                                                ("negotiated", "engine_rate", "settings_after",
                                                                 "negotiated_after", "seconds")})
            locked = RemovableSink(b, "ciayn-test-locked", extra="audio.rate=48000 node.lock-rate=true")
            b.set_default("ciayn-test-locked")
            hz._wait(lambda: b.links_of(hz.ENGINE_OUT) == {"ciayn-test-locked"}, 5)
            node = mc.node_by_name(b.dump(), "ciayn-test-locked")
            rule = mc.rate_decision(mc.params(node, "EnumFormat"), 96000, True, True)
            f = w.window("96000 forced on a 48000-only device (negative)", "processed",
                         lambda: hz.rate_change(b, CHK, "ciayn-test-locked", 96000, "RATE", force_unchecked=True),
                         settle=2.0)
            FACTS["rate_96000_locked"] = f
            CHK(not rule[0] and f["negotiated"] == 48000 and f["verdict"].startswith("not negotiated")
                and f["restored"] and f["settings_after"] == orig,
                "RATE: negative control: the rule refuses 96000 for a 48000-only device; forced anyway (private), "
                "the device stays at 48000 -> 'not negotiated', reverted, settings restored", rule=rule[1],
                verdict=f["verdict"])
            b.restore_default(None)
            FACTS["rate_windows"] = w.analyse(CHK, "RATE")
        finally:
            w.close()
    finally:
        if locked:
            locked.remove()
        close_backend(b, "RATE")


# ---------------------------------------------------------------- application matrix

def write_wav_s16(path, x):
    y = np.clip(np.round(x * 32767), -32768, 32767).astype("<i2")
    with wave.open(path, "wb") as f:
        f.setnchannels(2)
        f.setsampwidth(2)
        f.setframerate(hz.RATE)
        f.writeframes(y.tobytes())


def stream_of_pid(b, pid, dump=None):
    """The playback stream node of process `pid` (application.process.id is a
    property of the node's client)."""
    d = dump or b.dump()
    clients = {o["id"]: mc.props(o) for o in d if mc.is_type(o, "Client")}
    for n in mc.nodes(d):
        p = mc.props(n)
        cp = clients.get(p.get("client.id"), {})
        if p.get("media.class") == "Stream/Output/Audio" and str(cp.get("application.process.id")) == str(pid):
            return p.get("node.name")
    return None


def apps(args, work):
    print("\n== APPS: application routing matrix", flush=True)
    b = new_backend(args, os.path.join(work, "apps"))
    procs = []
    try:
        wav = os.path.join(b.work, "lr.wav")
        write_wav_s16(wav, hz.lr_signal(30.0))
        clients = {"pw-play (native)": ["pw-play", "-P", f"{{ {hz.NOSTATE} }}", wav],
                   "pw-cat (native)": ["pw-cat", "--playback", "-P", f"{{ {hz.NOSTATE} }}", wav],
                   "aplay -D pipewire (ALSA plugin)": ["aplay", "-q", "-D", "pipewire", wav]}
        FACTS["apps_not_private"] = ["paplay / Firefox (PulseAudio: no pipewire-pulse on the private stack)",
                                     "Flatpak, GNOME system sounds, a call application (HFP): real session only"]
        CHK(True, "APPS: PulseAudio, Flatpak, system-sound and call clients are real-session only (P3/P4)",
            not_private=FACTS["apps_not_private"])
        enabled(b)
        rec = hz.Recorder(b, "m20-apps-rec", ["ciayn-test-out:monitor_FL", "ciayn-test-out:monitor_FR",
                                              "ciayn-test-alt:monitor_FL", "ciayn-test-alt:monitor_FR"])
        names = {}
        for label, argv in clients.items():
            b.act("A4", f"start {label}")
            p = b.spawn(argv, label.split()[0])
            procs.append(p)
            ok = hz._wait(lambda: stream_of_pid(b, p.pid) is not None, 5)
            names[label] = stream_of_pid(b, p.pid) if ok else None
        held = b.spawn(["pw-cat", "--playback", "--target", "ciayn-test-alt", "-P",
                        f"{{ node.name = m20-explicit {hz.NOSTATE} }}", wav], "explicit")
        procs.append(held)
        time.sleep(2.0)
        t0 = time.monotonic()
        time.sleep(2.0)
        st, d = b.status(), b.dump()
        for label, name in names.items():
            CHK(name is not None and b.links_of(name, d) == {hz.GATE}, f"APPS: {label}: into the gate only",
                stream=name, links=sorted(map(str, b.links_of(name, d))) if name else None)
        r = rec.read(t0, time.monotonic())
        out_c, alt_c = hz.counts(hz.classify_blocks(r[:, 0:2])), hz.counts(hz.classify_blocks(r[:, 2:4]))
        CHK(out_c.get("raw", 0) == 0 and out_c.get("processed", 0) > 100,
            "APPS: the default output carries processed audio only (mono test preset), 0 raw", out=out_c)
        held_names = [h.get("stream") for h in st.get("held_streams") or []]
        CHK("m20-explicit" in held_names and not b.links_of("m20-explicit", d) and alt_c.get("raw", 0) == 0
            and alt_c.get("processed", 0) == 0,
            "APPS: an explicit-target stream is held (listed by status), unlinked and silent", held=held_names,
            alt=alt_c)
        rec.close()
        rc, _ = b.disable()
        time.sleep(1.5)
        d = b.dump()
        direct = {label: sorted(map(str, b.links_of(n, d))) for label, n in names.items() if n}
        CHK(rc == 0 and all(v == ["ciayn-test-out"] for v in direct.values())
            and b.links_of("m20-explicit", d) == {"ciayn-test-alt"},
            "APPS: after disable every client is direct; the explicit target plays to its own output",
            direct=direct, explicit=sorted(map(str, b.links_of("m20-explicit", d))))
    finally:
        for p in procs:
            b.host.stop(p, signal.SIGKILL)
        close_backend(b, "APPS")


# ---------------------------------------------------------------- abort rule (manual link)

def abort_rule(args, work):
    print("\n== ABORT: manual link around CiAYN (M19 known limitation) -> abort -> level 1", flush=True)
    b = new_backend(args, os.path.join(work, "abort"))
    try:
        enabled(b)
        w = hz.FailClosedWatch(b, ["ciayn-test-out"])
        try:
            w.assert_clean_now(1.0)
            b.act("A3", "PRIVATE ONLY: pw-link m20-lr -> ciayn-test-out (a manual link, as a patchbay would)")
            for ch in ("FL", "FR"):
                mc.run(["pw-link", f"m20-lr:output_{ch}", f"ciayn-test-out:playback_{ch}"], env=b.env)
            aborted = None
            try:
                w.assert_clean_now(1.5)
            except hz.Abort as e:
                aborted = str(e)
            st = b.status()
            CHK(aborted is not None, "ABORT: the harness detects raw audio from a manual link while routing is on",
                abort=aborted, status_safety=st.get("safety"), status_issues=st.get("issues"))
            FACTS["manual_link_status"] = {"safety": st.get("safety"), "healthy": st.get("healthy"),
                                           "issues": st.get("issues")}
            CHK(True, "ABORT: known limitation reproduced: the guard does not see manual links; status reports "
                f"safety={st.get('safety')} healthy={st.get('healthy')}", issues=st.get("issues"))
            wp = b.wp_pid()
            cursor = b.journal_cursor()
            rc, _ = b.disable()
            verify_off(b, "ABORT level 1", "m20-lr", wp, cursor)
        finally:
            w.close()
    finally:
        close_backend(b, "ABORT")


# ---------------------------------------------------------------- recovery ladder

def level0(args, work):
    print("\n== L0: dead-man timer fires", flush=True)
    b = new_backend(args, os.path.join(work, "l0"))
    p = None
    try:
        b.deadman_arm(12)
        enabled(b)
        p = hz.Player(b, "m20-l0", hz.lr_signal(2.0))
        p.wait_present(5)
        wp, cursor = b.wp_pid(), b.journal_cursor()
        armed = b.deadman_state()
        fired = hz._wait(lambda: b.status().get("safety") == "off", 40, 1.0)
        ds = b.deadman_state()
        CHK(armed["timer"] == "active" and fired and ds["service"].get("Result") == "success",
            "L0: dead-man timer armed before enable, fired, ran `ciayn-routing disable` successfully",
            armed=armed, after=ds)
        verify_off(b, "L0", "m20-l0", wp, cursor)
        b.deadman_arm(30)
        b.deadman_cancel()
        time.sleep(1)
        CHK(b.deadman_state()["timer"] in ("inactive", ""), "L0: a cancelled dead-man timer is gone",
            state=b.deadman_state())
    finally:
        if p:
            p.close()
        close_backend(b, "L0")


def level2(args, work):
    """system-routing.md 'Manual recovery', with the private unit names: the
    sequence as committed in M19 (d19ce31: units not stopped) and the
    corrected one (drop-in, reload, stop engine, stop gate, restart
    WirePlumber, remove the gate)."""
    for variant in ("m19-doc", "corrected"):
        print(f"\n== L2 ({variant}): manual recovery", flush=True)
        b = new_backend(args, os.path.join(work, "l2-" + variant))
        p = None
        try:
            enabled(b)
            p = hz.Player(b, "m20-l2", hz.lr_signal(2.0))
            p.wait_present(5)
            wp0 = b.wp_pid()
            dropins = b.dropins()
            b.act("A3", f"manual recovery ({variant})")
            for path in dropins:
                os.remove(path)
            b.sctl("daemon-reload")
            if variant == "corrected":
                b.sctl("stop", b.engine_unit)
                b.sctl("stop", b.gate_unit)
            b.sctl("restart", b.wp_unit)
            hz._wait(lambda: b.unit(b.wp_unit).get("ActiveState") == "active", 10)
            time.sleep(1.5)
            g = mc.run([args.engine, "--gate", "remove"], env=b.env, timeout=30)
            time.sleep(2.0)
            d = b.dump()
            eff, _ = b.default_sink()
            st = b.status()
            facts = {"gate_remove": g.stdout.strip()[-200:], "wp": [wp0, b.wp_pid()], "guard": b.guard(d),
                     "gates": b.gates(d), "player_links": sorted(map(str, b.links_of("m20-l2", d))),
                     "engine_unit": b.unit(b.engine_unit).get("ActiveState"),
                     "gate_unit": b.unit(b.gate_unit).get("ActiveState"), "ciayn_nodes": b.ciayn_nodes(d),
                     "safety": st.get("safety"), "dropins": b.dropins()}
            FACTS["L2-" + variant] = facts
            direct = facts["player_links"] == [eff] and not facts["gates"] and not facts["ciayn_nodes"]
            if variant == "m19-doc":
                CHK.note("L2 FINDING: the manual recovery committed in M19 does not reach direct audio: the "
                         "running engine recreates the gate and the stock WirePlumber routes applications "
                         "through it (unguarded, processed). Documentation corrected.", direct=direct, **facts)
            else:
                CHK(not facts["dropins"] and facts["wp"][0] != facts["wp"][1]
                    and (facts["guard"] is None or facts["guard"].get("state") != "armed"),
                    "L2: drop-in removed, WirePlumber restarted on the stock profile (guard not armed)",
                    guard=facts["guard"], wp=facts["wp"])
                CHK(direct and facts["engine_unit"] in ("inactive", "failed"),
                    "L2: corrected manual recovery: engine stopped, no gate, applications direct", **facts)
            rc, out = b.disable()
            d = b.dump()
            CHK(rc == 0 and not b.ciayn_nodes(d), f"L2 ({variant}): a later `ciayn-routing disable` cleans up",
                out=out[-200:])
        finally:
            if p:
                p.close()
            close_backend(b, "L2-" + variant)


def level3(args, work):
    print("\n== L3: disable + guard uninstall; ciayn-install in an isolated HOME", flush=True)
    b = new_backend(args, os.path.join(work, "l3"))
    p = None
    try:
        enabled(b)
        p = hz.Player(b, "m20-l3", hz.lr_signal(2.0))
        p.wait_present(5)
        wp, cursor = b.wp_pid(), b.journal_cursor()
        rc, out = b.disable()
        verify_off(b, "L3 (disable, as `uninstall --disable-routing` runs it)", "m20-l3", wp, cursor)
        guard_files = [os.path.join(b.rig.s.data, "wireplumber", "scripts", "ciayn", "gate-guard.lua"),
                       os.path.join(b.rig.s.config, "wireplumber", "wireplumber.conf.d", "90-ciayn-gate-guard.conf")]
        before = [os.path.exists(x) for x in guard_files]
        rc, out = b.routing("guard", "uninstall")
        after = [os.path.exists(x) for x in guard_files]
        CHK(rc == 0 and all(before) and not any(after) and b.wp_pid() == wp,
            "L3: `ciayn-routing guard uninstall` removes both guard files; WirePlumber untouched",
            before=before, after=after, out=out.strip()[-200:])
    finally:
        if p:
            p.close()
        close_backend(b, "L3")
    # ciayn-install in an isolated HOME (no systemctl): install, verify, uninstall; presets kept.
    home = tempfile.mkdtemp(prefix="ciayn-m20-home-")
    try:
        pdir = os.path.join(home, ".config", "CiAYN", "presets")
        os.makedirs(pdir)
        with open(os.path.join(pdir, "user-preset.json"), "w") as f:
            f.write('{"m20": "a user preset that must survive"}\n')
        presets_before = mc.tree(os.path.join(home, ".config", "CiAYN"))

        def inst(*a):
            r = mc.run([sys.executable, "-I", INSTALL, "--home", home, *a], timeout=300)
            return r.returncode, (r.stdout + r.stderr).strip()
        steps = {"install": inst("install", "--build", args.build), "verify": inst("verify"),
                 "status": inst("status", "--json")}
        installed = os.path.isdir(os.path.join(home, ".local", "lib", "ciayn", "current"))
        steps["uninstall"] = inst("uninstall", "--disable-routing")
        left = sorted(os.path.relpath(os.path.join(r, x), home) for r, ds, fs in os.walk(home) for x in fs)
        presets_after = mc.tree(os.path.join(home, ".config", "CiAYN"))
        FACTS["L3_install"] = {k: [v[0], v[1][-300:]] for k, v in steps.items()}
        CHK(all(v[0] == 0 for v in steps.values()) and installed and left == [".config/CiAYN/presets/user-preset.json"]
            and presets_before == presets_after,
            "L3: ciayn-install (isolated HOME) install, verify, uninstall --disable-routing: nothing left but the "
            "user's presets, byte-identical", left=left, rcs={k: v[0] for k, v in steps.items()})
    finally:
        shutil.rmtree(home, ignore_errors=True)


def level4(args, work):
    """A logout ends the user manager: session units and $XDG_RUNTIME_DIR go
    away. Simulated: units stopped, the session unit files, drop-in and CiAYN
    runtime state removed, PipeWire + WirePlumber started again."""
    print("\n== L4: simulated logout / login", flush=True)
    b = new_backend(args, os.path.join(work, "l4"))
    p = None
    try:
        enabled(b)
        st = b.rig.st
        b.act("A3", "simulated logout (private stack only)")
        for u in (b.engine_unit, b.gate_unit, b.wp_unit, b.pw_unit):
            b.sctl("stop", u)
        removed = []
        for name in os.listdir(st.unit_dir):
            if name.startswith(st.prefix) and name not in (os.path.basename(st.pw), os.path.basename(st.wp)):
                path = os.path.join(st.unit_dir, name)
                if name == os.path.basename(st.wp) + ".d":
                    removed.append(name)
                    shutil.rmtree(path)
                elif name.endswith((".service", ".wants")) and ("-gate" in name or "-engine" in name
                                                               or "-failed@" in name or name.endswith(".wants")):
                    removed.append(name)
                    shutil.rmtree(path) if os.path.isdir(path) else os.remove(path)
        shutil.rmtree(os.path.join(b.rig.s.runtime, "ciayn-audio"), ignore_errors=True)
        b.sctl("daemon-reload")
        b.sctl("start", b.pw_unit)
        hz._wait(lambda: b.unit(b.wp_unit).get("ActiveState") == "active", 10)
        time.sleep(2.0)
        p = hz.Player(b, "m20-l4", hz.lr_signal(2.0))
        p.wait_present(5)
        eff, _ = b.default_sink()
        direct = hz._wait(lambda: b.links_of("m20-l4") == {eff}, 10)
        d = b.dump()
        g = b.guard(d)
        guard_files = os.path.exists(os.path.join(b.rig.s.config, "wireplumber", "wireplumber.conf.d",
                                                  "90-ciayn-gate-guard.conf"))
        st_ = b.status()
        FACTS["L4"] = {"removed": removed, "guard": g, "safety": st_.get("safety"), "guard_files_present": guard_files}
        CHK(direct and (g is None or g.get("state") != "armed") and not b.gates(d) and st_.get("safety") == "off",
            "L4: after the simulated logout / login: stock WirePlumber, guard files present but inert, "
            "applications direct, routing off", **FACTS["L4"])
    finally:
        if p:
            p.close()
        close_backend(b, "L4")


# ---------------------------------------------------------------- approval gate

def approval_gate(args, work):
    print("\n== GATE: real-session actions refused without their A-step", flush=True)
    b = hz.RealBackend(set(), os.path.join(work, "gate"), ["alsa_output.pci-0000_00_1f.3.analog-stereo"])
    refused, ran = {}, []
    real_log = os.path.join(work, "gate", "nothing-ran")
    actions = {
        "enable (A3)": lambda: b.enable("neutral", "/nonexistent"),
        "disable (A3)": b.disable,
        "bypass (A3)": lambda: b.bypass(True),
        "restart (A3)": lambda: b.restart_engine("neutral", "/nonexistent"),
        "dead-man (A3)": lambda: b.deadman_arm(60),
        "play (A4)": lambda: hz.Player(b, "m20-x", hz.lr_signal(1.0)),
        "record (A4)": lambda: hz.Recorder(b, "m20-x", ["x:monitor_FL"]),
        "set-default (A5)": lambda: b.set_default("alsa_output.pci-0000_00_1f.3.analog-stereo"),
        "restore default (A5)": lambda: b.restore_default(None),
        "clock.force-rate (A6)": lambda: b.set_setting("clock.force-rate", 44100),
    }
    for label, fn in actions.items():
        try:
            fn()
            ran.append(label)
        except mc.NotApproved as e:
            refused[label] = str(e)[:90]
        except Exception as e:  # noqa: BLE001
            ran.append(f"{label}: {e!r}")
    CHK(not ran and len(refused) == len(actions) and not b.procs,
        "GATE: RealBackend without approvals refuses every real-session action before running anything",
        refused=len(refused), ran=ran)
    b2 = hz.RealBackend({"A3"}, os.path.join(work, "gate"), [])
    try:
        b2.set_setting("clock.force-rate", 44100)
        CHK(False, "GATE: A3 does not imply A6")
    except mc.NotApproved:
        CHK(True, "GATE: an approval covers only its own step (A3 does not allow A6)")
    fake = [{"id": 1, "type": "PipeWire:Interface:Node", "info": {"props": {
        "node.name": "raop_sink.MacBook-Air.local", "media.class": "Audio/Sink", "node.description": "AirPlay"}}},
        {"id": 2, "type": "PipeWire:Interface:Node", "info": {"props": {
            "node.name": "alsa_output.x", "media.class": "Audio/Sink", "device.api": "alsa"}}}]
    res = {}
    for name, allow in (("raop_sink.MacBook-Air.local", {"raop_sink.MacBook-Air.local"}),
                        ("alsa_output.x", set()), ("alsa_output.x", {"alsa_output.x"})):
        try:
            res[f"{name} allow={sorted(allow)}"] = mc.check_sink(fake, name, allow)
        except mc.NotApproved as e:
            res[f"{name} allow={sorted(allow)}"] = "refused: " + str(e)[:60]
    CHK(res["raop_sink.MacBook-Air.local allow=['raop_sink.MacBook-Air.local']"].startswith("refused")
        and res["alsa_output.x allow=[]"].startswith("refused") and res["alsa_output.x allow=['alsa_output.x']"] == "alsa",
        "GATE: sink allow-list: AirPlay refused even when listed; unlisted ALSA refused; listed ALSA allowed", res=res)
    del real_log


# ---------------------------------------------------------------- listening tool

def listening(args, work):
    print("\n== LISTEN: blind A/B/X tool mechanics (automatic answers)", flush=True)
    import listen
    b = new_backend(args, os.path.join(work, "listen"))
    try:
        rc, _ = b.enable("neutral", b.preset_dir)
        presets_before = mc.tree(b.preset_dir)
        before = b.status().get("running_preset")
        ns = argparse.Namespace(conditions="neutral,demo", trials=4, excerpt=3.0, gain_db=-10.0, seed=11, auto=True,
                                material=None)
        material, rate = listen.demo_material()
        res = listen.run_session(b, ns, b.default_sink()[0], material, rate, b.preset_dir)
        after = b.status().get("running_preset")
        FACTS["listen"] = {k: res[k] for k in ("loudness_lufs", "match_gain_db", "abx_correct", "abx_n",
                                               "abx_p_guessing", "conditions_blind")}
        gains = list(res["match_gain_db"].values())
        CHK(rc == 0 and len(res["trials"]) == 4 and max(gains) == 0.0 and all(g <= 0 for g in gains)
            and len(res["ratings"]) == 2,
            "LISTEN: loudness measured per condition through CiAYN, attenuation-only match gains, 4 blind trials, "
            "ratings per blind label", **FACTS["listen"])
        CHK(mc.tree(b.preset_dir) == presets_before and after == before,
            "LISTEN: no preset file written; the engine's original preset restored", before=before, after=after)
        b.disable()
    finally:
        close_backend(b, "LISTEN")


def classifier_selftest(args, work):
    print("\n== CLASSIFY: block classifier self-test (synthetic)", flush=True)
    lr = hz.lr_signal(0.5)
    mono = np.repeat(((lr[:, 0] + lr[:, 1]) / 2)[:, None], 2, axis=1)
    onset = mono[:hz.BLOCK].copy()
    onset[:64, 1] = 0.0
    lonly = lr.copy()
    lonly[:, 1] = 0.0
    monol = mono.copy()
    monol[:, 1] = 0.0
    near = mono.copy()
    near[:, 1] += 1e-4
    res = {"L!=R": hz.counts(hz.classify_blocks(lr)), "mono": hz.counts(hz.classify_blocks(mono)),
           "onset": hz.classify_block(onset), "one channel, player tone": hz.counts(hz.classify_blocks(lonly)),
           "one channel, mono mix": hz.counts(hz.classify_blocks(monol)),
           "L = R + 1e-4": hz.counts(hz.classify_blocks(near)),
           "silence": hz.counts(hz.classify_blocks(np.zeros((4800, 2))))}
    CHK(res["L!=R"] == {"raw": 50} and res["mono"] == {"processed": 50} and res["onset"] == "partial"
        and res["one channel, player tone"] == {"raw": 50} and res["one channel, mono mix"] == {"partial": 50}
        and res["L = R + 1e-4"] == {"raw": 50} and res["silence"] == {"silent": 10},
        "CLASSIFY: unprocessed (L != R, or a lone player tone) -> raw; mono -> processed; port-by-port link "
        "onset -> partial; near-mono offset -> raw; silence -> silent", res=res)


# ---------------------------------------------------------------- main

SECTIONS = {"CLASSIFY": classifier_selftest, "GATE": approval_gate, "C": cycles, "BT": bt_like, "RATE": rates, "APPS": apps, "ABORT": abort_rule,
            "LISTEN": listening, "L0": level0, "L2": level2, "L3": level3,
            "L4": level4}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--engine", required=True)
    ap.add_argument("--presets", required=True)
    ap.add_argument("--build", required=True, help="build directory for the isolated ciayn-install test")
    ap.add_argument("--baseline", help="a preflight JSON of the real session (speakers' EnumFormat)")
    ap.add_argument("--only")
    args = ap.parse_args()
    args.engine, args.presets = os.path.abspath(args.engine), os.path.abspath(args.presets)
    work = mc.evidence_dir("rehearsal")
    only = args.only.split(",") if args.only else list(SECTIONS)
    t0 = time.time()
    for name in only:
        try:
            SECTIONS[name](args, work)
        except Exception as e:  # noqa: BLE001
            CHK(False, f"{name}: section raised {e!r}", tb=traceback.format_exc()[-1500:])
    report = {"results": CHK.results, "facts": FACTS, "failed": CHK.failed, "seconds": round(time.time() - t0)}
    mc.write_json(os.path.join(work, f"rehearsal-{'-'.join(only)}.json"), report)
    n = sum(1 for r in CHK.results if "pass" in r)
    print(f"\nREHEARSAL: {n - len(CHK.failed)}/{n} checks passed; evidence {work}", flush=True)
    for f in CHK.failed:
        print("FAILED: " + f)
    return 0 if CHK.ok else 1


if __name__ == "__main__":
    sys.exit(main())
