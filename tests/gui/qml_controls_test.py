#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""QML live-controls test (Milestone 16), run by CTest.

Starts ciayn-control-sim on a socket in a private 0700 directory, then runs
`ciayn-audio-gui --self-test-controls` with the fake helper
tests/gui/fake-ciayn-routing-running (routing "running" with that control
socket). The GUI drives every control through keyboard input on the real UI
and verifies each value with ciayn-ctl; at the end it stops the simulator
($CIAYN_TEST_SIM_PID) and checks the disconnect banner. This script checks
the exit status and that the helper was never asked to run a routing
command (enable / restart / ...): presets load live.

Usage: qml_controls_test.py GUI SIM PRESET_INFO FAKE_HELPER CIAYN_CTL
"""

import os
import stat
import subprocess
import sys
import tempfile
import time


def main(argv):
    if len(argv) != 6:
        print(__doc__, file=sys.stderr)
        return 2
    gui, sim, preset_info, helper, ctl = argv[1:]
    with tempfile.TemporaryDirectory(prefix="ciayn-gui-ctl-") as tmp:
        os.chmod(tmp, stat.S_IRWXU)
        sock = os.path.join(tmp, "control.sock")
        log = os.path.join(tmp, "helper.log")
        simp = subprocess.Popen([sim, "--socket", sock], stdout=subprocess.PIPE, text=True)
        try:
            line = simp.stdout.readline()
            if not line.startswith("READY"):
                print(f"simulator did not start: {line!r}")
                return 1
            env = dict(os.environ)
            env.update({
                "QT_QPA_PLATFORM": "offscreen",
                "CIAYN_TEST_SOCKET": sock,
                "CIAYN_FAKE_LOG": log,
                "CIAYN_PRESET_INFO": preset_info,
                "CIAYN_CTL": ctl,
                "CIAYN_TEST_SIM_PID": str(simp.pid),
            })
            env.pop("CIAYN_CONTROL_SOCKET", None)   # discovered through the helper
            t0 = time.monotonic()
            r = subprocess.run([gui, "--self-test-controls", "--helper", helper],
                               env=env, text=True, capture_output=True, timeout=240)
            sys.stdout.write(r.stdout)
            sys.stderr.write(r.stderr)
            print(f"[driver] GUI exit status {r.returncode} after {time.monotonic() - t0:.1f} s")
        finally:
            if simp.poll() is None:
                simp.terminate()
                simp.wait(5)
        calls = open(log).read().splitlines() if os.path.exists(log) else []
        routing = [c for c in calls if not (c.startswith("status") or c.startswith("preset-info")
                                            or " status" in c or " preset-info" in c)]
        values = [c for c in calls if "--values" in c]
        print(f"[driver] helper calls: {len(calls)}; with --values: {len(values)}; routing commands: {routing}")
        ok = r.returncode == 0 and not routing and values
        print("[driver] PASS" if ok else "[driver] FAILED")
        return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
