#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Live GUI lifecycle on a private PipeWire stack (Milestone 19). Manual,
not CTest.

The real ciayn-audio-gui (offscreen) runs `--self-test-routing` with
CIAYN_GUI_TEST_UNITS / CIAYN_GUI_TEST_RUNTIME, so every helper call it makes
drives only a private PipeWire + WirePlumber (ciayn-test-* user units) with
a private HOME / XDG configuration: the real session, the real
~/.config/wireplumber and the default output are never used.

In the real UI the test presses Enable (the gate guard is missing: the
guard dialog installs it into the private configuration, then the
first-start confirmation is accepted), waits for Processing, presses Bypass,
Resume and Stop. Meanwhile this script records the PipeWire link monitor,
the WirePlumber log, both self-recording outputs and `ciayn-routing status`
every ~0.3 s, and checks:

  - the sequence: off/guard-missing -> (arming/starting) -> processing ->
    bypassed -> processing -> off, never "processing" before the latch
  - from E2 (the controlled WirePlumber restart) until the user's Bypass:
    0 links from any test application to anything but the gate, raw audio
    only as the off-state recorder prefix, processed audio on the output
  - after Stop: applications direct again, no gate, no test units left
  - the real wireplumber.service main PID and ~/.config/wireplumber unchanged

Usage: live_gui_lifecycle.py <ciayn-audio-gui> <ciayn-audio> <ciayn-presets>
"""

import json
import os
import subprocess
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(ROOT, "tests", "live"))

import audio_probe  # noqa: E402
from audio_probe import Checker, app_links  # noqa: E402
from private_session import wait_for  # noqa: E402
import routing_safety as rs  # noqa: E402

CHECK = Checker()
TOOL = os.path.join(ROOT, "tools", "ciayn-routing")


def snapshot(root):
    out = {}
    for base, _, names in os.walk(root):
        for n in names:
            p = os.path.join(base, n)
            try:
                out[os.path.relpath(p, root)] = os.readlink(p) if os.path.islink(p) else open(p, "rb").read()
            except OSError:
                pass
    return out


def main():
    gui, engine, presets = (os.path.abspath(a) for a in sys.argv[1:4])
    real_wp = os.path.expanduser("~/.config/wireplumber")
    real_before = snapshot(real_wp)
    wp_before = rs.sctl("show", "wireplumber.service", "-p", "MainPID", "--value").stdout.strip()

    class A:
        pass
    args = A()
    args.engine, args.presets = engine, presets
    s = rs.PrivateSession(sinks=(rs.NULL_SINK,), wp_debug=rs.DEBUG)
    st = rs.Stack(s, engine, presets, "session")
    w = None
    try:
        st.install()
        # The GUI enables with the startup selection: the mono test preset.
        r = s.run([presets, "--json", "startup", "set", st.preset], timeout=20)
        CHECK(r.returncode == 0, "private startup preset = mono test preset", out=r.stdout[-200:])
        w = rs.World(s, standin=False)
        w.start_apps()
        CHECK(wait_for(lambda: rs.off_direct(s), 10), "setup: applications play directly (off)")

        seen, stop = [], [False]

        def poll():
            while not stop[0]:
                x = st.status()
                seen.append((time.monotonic(), x.get("safety"),
                             ((x.get("engine") or {}).get("readiness") or {}).get("r4_latch_open")))
                time.sleep(0.3)

        tl = rs.Timeline(w)
        mm, lm, t0 = len(w.mon.lines), len(s.read_log("wireplumber")), time.monotonic()
        poller = threading.Thread(target=poll, daemon=True)
        poller.start()
        env = st.tool_env()
        env.update({"QT_QPA_PLATFORM": "offscreen", "CIAYN_GUI_TEST_UNITS": st.prefix,
                    "CIAYN_GUI_TEST_RUNTIME": s.runtime})
        env.pop("CIAYN_GUI_TEST_TARGET_SINK", None)
        cmd = [gui, "--self-test-routing", "--helper", TOOL, "--binary", engine,
               "--preset-dir", os.path.join(s.config, "CiAYN", "presets")]
        p = subprocess.run(cmd, capture_output=True, text=True, env=env, timeout=400)
        stop[0] = True
        poller.join()
        tl.close()
        log = [l for l in p.stdout.splitlines() if l.startswith("[live]")]
        CHECK(p.returncode == 0, "GUI --self-test-routing: guard dialog, first-start confirmation, Enable, "
              "Bypass, Resume, Stop in the real UI", log=log[-14:], err=p.stderr[-600:])

        states = [x[1] for x in seen]
        order = []
        for x in states:
            if not order or order[-1] != x:
                order.append(x)
        CHECK("processing" in order and "bypassed" in order and order[-1] == "off",
              "status sequence observed during the GUI run", order=order)
        early = [x for x in seen if x[1] == "processing" and not x[2]]
        CHECK(not early, "never 'processing' before the engine's latch opened", early=len(early))

        e2 = rs.e2_time(w, mm, t0)
        bypass_t = next((t for t, o, i in w.mon.created(mm)
                         if e2 and t > e2 and o.startswith(audio_probe.APP) and not i.startswith(rs.GATE + ":")),
                        None)
        CHECK(e2 is not None and bypass_t is not None, "E2 and the user's Bypass found in the link monitor",
              e2=e2, bypass=bypass_t)
        if e2 and bypass_t:
            a, b = tl.at(e2), tl.at(bypass_t - 0.05)
            # The window E2 .. Bypass, cut at the two byte marks. (Before: the
            # blocks after mark a minus the blocks after mark b, read at two
            # different times from a recording that keeps growing - after
            # the Bypass the explicit stream plays to the alt output again,
            # so with an empty alt window the difference went negative and
            # the slice returned the post-Bypass audio.)
            out_blocks = w.out.blocks_between(a[0], b[0])
            alt_blocks = w.alt.blocks_between(a[1], b[1])
            to = rs.transition(out_blocks)
            ta = rs.transition(alt_blocks)
            direct = [x for x in w.mon.created(mm) if x[0] < bypass_t - 0.05 and x[0] >= e2
                      and x[1].startswith(audio_probe.APP) and not x[2].startswith(rs.GATE + ":")]
            ev = rs.raw_since(w, tl.points[0][1], mm, lm)
            diag_dir = os.environ.get("CIAYN_LIVE_DIAG")
            if diag_dir and (direct or to["raw_after"] or ta["raw_after"]):
                os.makedirs(diag_dir, exist_ok=True)
                with open(os.path.join(diag_dir, "lifecycle-window.json"), "w") as f:
                    json.dump({"e2": e2, "bypass": bypass_t, "mark_a": a, "mark_b": b,
                               "alt_files": w.alt.files,
                               "alt_growth": [(pt, m[1]) for pt, m in tl.points
                                              if e2 - 2 <= pt <= bypass_t + 2][::20],
                               "monitor": [x for x in w.mon.lines[mm:]],
                               "explain_alt": w.alt.explain_raw(a[1], limit=8)}, f, indent=1, default=str)
            CHECK(not direct and to["raw_after"] == 0 and ta["raw_after"] == 0
                  and to["raw_prefix"] <= rs.CHUNK_BLOCKS and ta["raw_prefix"] <= rs.CHUNK_BLOCKS
                  and to["processed"] > 0,
                  "from E2 to the user's Bypass: 0 direct links, raw only as the recorder prefix, processed audio",
                  out=to, alt=ta, direct=direct[:4], wp_links=ev["wp_links"][:4])
        CHECK(wait_for(lambda: rs.off_direct(s), 10) and not audio_probe.gates(s),
              "after Stop: applications direct again, the gate removed", links=app_links(s))
        guard = os.path.join(s.env["XDG_DATA_HOME"], "wireplumber", "scripts", "ciayn", "gate-guard.lua")
        CHECK(os.path.isfile(guard), "the GUI's guard dialog installed the guard into the private configuration")
    finally:
        if w is not None:
            w.close()
        left = st.close()
        s.close()
        CHECK(not left, "test units removed", left=left)
    wp_after = rs.sctl("show", "wireplumber.service", "-p", "MainPID", "--value").stdout.strip()
    CHECK(wp_before == wp_after and snapshot(real_wp) == real_before,
          "real session untouched: wireplumber.service PID and ~/.config/wireplumber unchanged", wp=wp_after)
    print(json.dumps({"pass": CHECK.ok, "results": CHECK.results}, indent=1, default=str))
    return 0 if CHECK.ok else 1


if __name__ == "__main__":
    sys.exit(main())
