#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""QML preset workflow test (Milestone 17), run by CTest.

Starts ciayn-control-sim on a socket in a private 0700 directory with a
temporary preset directory (never ~/.config/CiAYN), then runs
`ciayn-audio-gui --self-test-presets --preset-dir DIR` with the fake helper
tests/gui/fake-ciayn-routing-running. The GUI drives Save As, Update,
Duplicate, Load (live and with a reconfiguration), Rename, Set as startup and
Delete in its three cases through the real UI and verifies the engine and the
files. This script checks the exit status, that the helper was never asked to
run a routing command (presets load live), and the files left behind.

Usage: qml_presets_test.py GUI SIM PRESET_INFO FAKE_HELPER CIAYN_CTL
"""

import json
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
    with tempfile.TemporaryDirectory(prefix="ciayn-gui-presets-") as tmp:
        os.chmod(tmp, stat.S_IRWXU)
        sock = os.path.join(tmp, "control.sock")
        log = os.path.join(tmp, "helper.log")
        os.mkdir(os.path.join(tmp, "config"), 0o700)
        pdir = os.path.join(tmp, "config", "CiAYN", "presets")
        simp = subprocess.Popen([sim, "--socket", sock, "--preset-dir", pdir], stdout=subprocess.PIPE, text=True)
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
            })
            env.pop("CIAYN_CONTROL_SOCKET", None)
            env.pop("CIAYN_PRESET_DIR", None)
            t0 = time.monotonic()
            r = subprocess.run([gui, "--self-test-presets", "--helper", helper, "--preset-dir", pdir],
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
        files = sorted(os.listdir(pdir)) if os.path.isdir(pdir) else []
        startup = json.load(open(os.path.join(pdir, "startup.json"))) if "startup.json" in files else {}
        temps = [f for f in files if ".tmp-" in f]
        print(f"[driver] helper routing commands: {routing}; files: {files}; startup: {startup.get('preset')}")
        ok = (r.returncode == 0 and not routing and not temps and startup.get("preset") == "neutral"
              and oct(os.stat(pdir).st_mode & 0o777) == "0o700")
        print("[driver] PASS" if ok else "[driver] FAILED")
        return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
