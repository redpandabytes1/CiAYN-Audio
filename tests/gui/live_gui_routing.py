#!/usr/bin/env python3
"""Live GUI routing test for ciayn-audio-gui (Milestone 14). Manual, not CTest.

Usage: live_gui_routing.py <ciayn-audio-gui> <ciayn-audio> [screenshot dir]

Uses ONLY a temporary null sink (ciayn-test-gui, priority 1, never made the
default) and the real tools/ciayn-routing with the transient unit restricted
to that sink (--target-sink). The default output is recorded first and must
be unchanged at the end.

  1. --self-test-routing: the GUI presses Enable, Bypass, Resume and Stop in
     the real QML UI. At each state this script independently checks
     `ciayn-routing status --json` and the PipeWire graph.
  2. Closing behaviour: routing is started with the CLI, the GUI is opened
     WINDOWED on the session display (--self-test, page screenshots) and
     closes its window; routing must still run with the same process.
  3. Cleanup: disable, destroy the sink, verify the default, no leftovers,
     and that the user's GUI settings were not touched (temporary INI).

Works without numpy (only non-numeric helpers of routing_validation.py are used).
"""

import importlib.machinery
import importlib.util
import json
import os
import signal
import subprocess
import sys
import tempfile
import time
import math
import struct
import wave

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
SINK = "ciayn-test-gui"
USER_SETTINGS = os.path.expanduser("~/.config/CiAYN")
FAILURES = []


def check(ok, name):
    print(("[PASS] " if ok else "[FAIL] ") + name, flush=True)
    if not ok:
        FAILURES.append(name)


def load(path):
    loader = importlib.machinery.SourceFileLoader("routing_validation", path)
    spec = importlib.util.spec_from_loader("routing_validation", loader)
    module = importlib.util.module_from_spec(spec)
    loader.exec_module(module)
    return module


try:
    import numpy  # noqa: F401  (used by the validation module's signal analysis)
except ImportError:
    # This script only uses the graph, sink and process helpers of
    # routing_validation.py, never its signal analysis: a placeholder lets
    # it load without numpy. Any numeric call would fail loudly.
    import types
    sys.modules["numpy"] = types.ModuleType("numpy")
rv = load(os.path.join(ROOT, "tools", "routing_validation.py"))
HELPER = os.path.join(ROOT, "tools", "ciayn-routing")


def status():
    rc, out = rv.routing_cli("status", "--json")
    try:
        return json.loads(out[out.index("{"):])
    except ValueError:
        return {"_raw": out, "_rc": rc}


def unit_state():
    return rv.run(["systemctl", "--user", "show", "ciayn-audio-routing.service",
                   "--property=ActiveState"]).stdout.strip().split("=")[-1]


def main_pid():
    out = rv.run(["systemctl", "--user", "show", "ciayn-audio-routing.service",
                  "--property=MainPID"]).stdout.strip().split("=")[-1]
    return int(out) if out.isdigit() and int(out) > 0 else None


def bypass_flag():
    node = rv.Graph().id("ciayn-audio-sink")
    if node is None:
        return None
    return any(e.get("key") == "filter.smart.disabled" and str(e.get("value")).lower() == "true"
               for e in rv.filters_entries(node))


def verify_state(state, default_before):
    st = status()
    common = st.get("default_sink") == default_before
    if state == "initial-off":
        check(not st.get("running") and common, "GUI start: routing off, nothing started by the GUI")
    elif state == "active":
        print("    status: " + ", ".join(f"{k}={st.get(k)}" for k in (
            "running_preset", "sample_rate", "sample_rate_source", "graph_quantum",
            "latency_samples", "process_id")), flush=True)
        check(st.get("running") and not st.get("bypassed") and st.get("transient") == "active"
              and st.get("ciayn_output_to") == [SINK] and common,
              f"Enable button -> real CLI: transient unit active, CiAYN -> {SINK}, default unchanged")
    elif state == "bypassed":
        check(st.get("running") and st.get("bypassed") and bypass_flag() is True and common,
              "Bypass button -> real CLI: bypassed, filters metadata filter.smart.disabled=true")
    elif state == "resumed":
        check(st.get("running") and not st.get("bypassed") and bypass_flag() is False and common,
              "Resume button -> real CLI: processing again, bypass flag cleared")
    elif state == "off":
        g, t = rv.wait_for(lambda g: g.id("ciayn-audio-sink") is None, 5)
        check(not st.get("running") and t is not None and unit_state() != "active" and common,
              "Stop button -> real CLI: CiAYN node gone, transient unit stopped")


def tone_wav(path, seconds=30.0, rate=48000):
    """A quiet (-30 dBFS) 440 Hz stereo tone; standard library only."""
    amp = int(32767 * 10 ** (-30 / 20))
    with wave.open(path, "wb") as w:
        w.setnchannels(2)
        w.setsampwidth(2)
        w.setframerate(rate)
        frames = bytearray()
        for n in range(int(seconds * rate)):
            v = int(amp * math.sin(2 * math.pi * 440 * n / rate))
            frames += struct.pack("<hh", v, v)
        w.writeframes(bytes(frames))
    return path


def gui_env(offscreen):
    env = dict(os.environ)
    env["CIAYN_GUI_TEST_TARGET_SINK"] = SINK
    if offscreen:
        env["QT_QPA_PLATFORM"] = "offscreen"
    else:
        env.pop("QT_QPA_PLATFORM", None)
    return env


def live_buttons(gui, binary, work, default_before):
    print("\n== 1. Enable / Bypass / Resume / Stop through the GUI buttons")
    cmd = [gui, "--self-test-routing", "--helper", HELPER, "--binary", binary,
           "--settings", os.path.join(work, "live.ini")]
    p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                         env=gui_env(True), preexec_fn=rv.child_setup())
    seen = []
    for line in p.stdout:
        line = line.rstrip()
        print("    " + line, flush=True)
        if line.startswith("[live] state ") and line.endswith(")") and ": reached" in line:
            state = line.split()[2].rstrip(":")
            seen.append(state)
            verify_state(state, default_before)   # the GUI holds 2 s after each state
    rc = p.wait(timeout=30)
    check(rc == 0 and seen == ["initial-off", "active", "bypassed", "resumed", "off"],
          f"GUI live routing self-test passed (exit {rc}, states {seen})")


def closing(gui, binary, work, shots, default_before):
    print("\n== 2. Windowed launch; closing the window leaves routing running")
    rc, out = rv.routing_cli("--binary", binary, "enable", "--preset", "neutral", "--target-sink", SINK)
    g, t = rv.wait_for(lambda g: g.id("ciayn-audio-sink") is not None, 8)
    pid_before = main_pid()
    check(rc == 0 and t is not None and pid_before is not None,
          f"routing started with the CLI (transient unit MainPID {pid_before})")
    # Play a quiet tone into the test sink: CiAYN prepares its chain and
    # publishes ProcessLatency, so the GUI shows reported, not expected, values.
    procs = rv.Procs()
    rv.player(procs, "ciayn-val-play", tone_wav(os.path.join(work, "tone.wav")), SINK)
    ok = False
    for _ in range(60):
        before = status()
        if before.get("latency_samples") is not None and before.get("streams_into_ciayn"):
            ok = True
            break
        time.sleep(0.25)
    print("    status: " + ", ".join(f"{k}={before.get(k)}" for k in (
        "running_preset", "sample_rate", "sample_rate_source", "graph_quantum",
        "latency_samples", "process_id", "streams_into_ciayn")), flush=True)
    check(ok and before.get("latency_samples") == 751 and before.get("running_preset") == "neutral"
          and before.get("process_id") == pid_before
          and before.get("sample_rate") == 48000,
          # CiAYN's stream format carries no rate (the filter runs at the graph
          # clock), so the source is normally "graph-clock".
          f"while playing: status reports CiAYN's latency (751 samples), its rate "
          f"({before.get('sample_rate')} Hz, {before.get('sample_rate_source')}), running preset and "
          f"process id")
    ini = os.path.join(work, "windowed.ini")
    cmd = [gui, "--self-test", "--helper", HELPER, "--binary", binary, "--settings", ini]
    if shots:
        cmd += ["--screenshots", shots]
    t0 = time.monotonic()
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=90, env=gui_env(False),
                       preexec_fn=rv.child_setup())
    for line in r.stdout.splitlines():
        print("    " + line)
    platform = "wayland" if os.environ.get("WAYLAND_DISPLAY") else "xcb"
    check(r.returncode == 0 and "PASS" in r.stdout and "routing: Active" in r.stdout,
          f"windowed GUI ({platform}) opened, showed every page and active routing, closed its "
          f"window ({time.monotonic() - t0:.1f} s)")
    if r.stderr.strip():
        print("    stderr: " + r.stderr.strip().replace("\n", "\n    stderr: "))
    time.sleep(1.5)
    after = status()
    pid_after = main_pid()
    check(after.get("running") and unit_state() == "active" and pid_after == pid_before,
          f"after the window closed: routing still running, same process (MainPID {pid_after})")
    try:
        with open(ini) as f:
            text = f.read()
    except OSError:
        text = ""
    check("geometry" in text, "closing saved the window geometry to the GUI's own settings file")
    procs.cleanup()
    rc, out = rv.routing_cli("disable")
    g, t = rv.wait_for(lambda g: g.id("ciayn-audio-sink") is None, 8)
    check(rc == 0 and t is not None, "routing stopped again with the CLI")


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    gui, binary = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    shots = os.path.abspath(sys.argv[3]) if len(sys.argv) > 3 else None
    if shots:
        os.makedirs(shots, exist_ok=True)
    signal.signal(signal.SIGTERM, rv._terminate)
    signal.signal(signal.SIGHUP, rv._terminate)
    if not rv.startup_guard():
        return 1
    default_before = rv.Graph().default_sink()
    configured_before = rv.default_metadata().get("default.configured.audio.sink")
    settings_before = os.path.exists(USER_SETTINGS)
    print(f"default output before: {default_before}; configured: {configured_before}")
    guardian = rv.Guardian([[sys.executable, "-I", HELPER, "disable"]])
    sink = None
    try:
        with tempfile.TemporaryDirectory() as work:
            sink = rv.TestSink(SINK, 1)
            live_buttons(gui, binary, work, default_before)
            closing(gui, binary, work, shots, default_before)
    finally:
        if unit_state() in ("active", "activating"):
            rv.routing_cli("disable")
        if sink is not None:
            sink.destroy()
        guardian.dismiss()
        print("\n== 3. Cleanup")
        g, _ = rv.wait_for(lambda g: g.id(SINK) is None and g.id("ciayn-audio-sink") is None, 5)
        left = sorted(str(p.get("node.name")) for p in g.nodes.values()
                      if str(p.get("node.name", "")).startswith("ciayn"))
        check(g.default_sink() == default_before
              and rv.default_metadata().get("default.configured.audio.sink") == configured_before,
              f"default output unchanged ({g.default_sink()}), configured default unchanged")
        check(not left and unit_state() not in ("active", "activating"),
              f"no CiAYN or test nodes left ({left}), transient unit inactive")
        check(os.path.exists(USER_SETTINGS) == settings_before,
              "the user's GUI settings (~/.config/CiAYN) were not touched")
    if FAILURES:
        print(f"\n{len(FAILURES)} check(s) failed.")
        return 1
    print("\nAll live GUI routing checks passed.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
