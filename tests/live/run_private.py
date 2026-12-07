#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Runs a PipeWire validation script unchanged against a PRIVATE PipeWire +
WirePlumber (M19 follow-up). Manual, not CTest.

Usage: run_private.py --engine <ciayn-audio> --presets <ciayn-presets>
                      [--sinks a,b] -- <script.py> [script args...]

The script's PipeWire clients (pw-cli, pw-dump, pw-play, pw-record, pw-link,
pw-top, pw-metadata, wpctl, ciayn-audio) reach only the private server:
measure_rig.Rig sets PIPEWIRE_RUNTIME_DIR to the private runtime directory
and verifies, before anything runs, that the server reached is the private
one. CIAYN_VALIDATION_PRIVATE_PIPEWIRE=1 tells tools/control_validation.py
that its smart-mode phase may run (it creates CiAYN's lingering gate, which
must never happen on the real session).

Used for tools/pipewire_validation.py (M12) and tools/control_validation.py
(M15, all phases). Afterwards the real session must be unchanged (real
PipeWire / WirePlumber services, default output, ~/.config/wireplumber,
~/.config/CiAYN, ~/.local/state/wireplumber) and no test unit left; any
difference fails the run (exit 1) even if the script passed.
"""

import argparse
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import measure_rig  # noqa: E402


def main():
    if "--" not in sys.argv:
        print(__doc__)
        return 2
    i = sys.argv.index("--")
    ap = argparse.ArgumentParser()
    ap.add_argument("--engine", required=True)
    ap.add_argument("--presets", required=True)
    ap.add_argument("--sinks", default="")
    args = ap.parse_args(sys.argv[1:i])
    script = sys.argv[i + 1:]
    if not script:
        print(__doc__)
        return 2
    sinks = tuple(s for s in args.sinks.split(",") if s)
    rig = measure_rig.Rig(args.engine, args.presets, sinks=sinks, install_guard=False)
    rc = 1
    try:
        print(f"[run_private] private PipeWire pid {rig.private_pw_pid()} "
              f"(runtime {rig.s.runtime}); running: {' '.join(script)}", flush=True)
        env = dict(os.environ, CIAYN_VALIDATION_PRIVATE_PIPEWIRE="1")
        rc = subprocess.run([sys.executable, "-I", *script], env=env).returncode
        rig.assert_private()
    finally:
        problems = rig.close()
    print(f"[run_private] script exit {rc}; real session and test units: "
          f"{'unchanged / none left' if not problems else problems}", flush=True)
    return rc if not problems else 1


if __name__ == "__main__":
    sys.exit(main())
