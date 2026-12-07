#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""`ciayn-routing status` reports the engine's live preset (v1.0.0 fix).

Private PipeWire + WirePlumber stack (measure_rig.Rig, ciayn-test-<id>
units); the real session is only read (RealSessionGuard).

  P1  enable --preset neutral            -> running_preset neutral
  P2  ciayn-ctl preset demo (live)       -> running_preset demo, source engine,
                                            startup_preset still neutral
  P3  ciayn-ctl preset neutral (live)    -> running_preset neutral
  P4  restart --preset demo              -> running_preset demo
  P5  disable                            -> running_preset null (engine inactive)

Usage: preset_status_live.py <ciayn-audio> <ciayn-presets>
"""
import json
import os
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, HERE)
import measure_rig as mr  # noqa: E402

CTL = os.path.join(ROOT, "tools", "ciayn-ctl")
FAILED = []


def check(ok, label, **detail):
    print(("PASS " if ok else "FAIL ") + label + (f"  {json.dumps(detail, default=str)}" if detail else ""), flush=True)
    if not ok:
        FAILED.append(label)
    return ok


def wait(pred, timeout=20.0):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        try:
            if pred():
                return True
        except Exception:  # noqa: BLE001
            pass
        time.sleep(0.25)
    return False


def fields(st):
    return {k: st.get(k) for k in ("safety", "running_preset", "running_preset_source", "startup_preset",
                                   "preset_modified")}


def ctl(rig, sock, *args):
    r = subprocess.run([sys.executable, "-I", CTL, "--socket", sock, *args], env=rig.tool_env(),
                       capture_output=True, text=True, timeout=60)
    return r.returncode, (r.stdout + r.stderr).strip()


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        return 2
    rig = mr.Rig(sys.argv[1], sys.argv[2])
    problems = []
    player = None
    try:
        # A silent stream keeps the graph running, so live preset loads are
        # confirmed by the audio thread (as during real playback).
        player = subprocess.Popen(["pw-cat", "--playback", "--raw", "--format", "s16", "--rate", "48000",
                                   "--channels", "2", "-P", "{ node.name = ciayn-test-preset-player "
                                   "state.restore-props = false state.restore-target = false }", "/dev/zero"],
                                  env=rig.tool_env(), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        rc, out = rig.enable("neutral")
        ok = rc == 0 and wait(lambda: rig.status().get("safety") == "processing")
        st = rig.status()
        check(ok and st.get("running_preset") == "neutral",
              "P1: enable --preset neutral -> running_preset neutral", **fields(st))
        sock = st.get("control_socket")
        check(bool(sock), "P1: the engine's control socket is reported", socket=sock)

        rc, out = ctl(rig, sock, "--allow-reconfigure", "--wait", "10", "preset", "demo")
        st = rig.status()
        check(rc == 0 and st.get("running_preset") == "demo" and st.get("running_preset_source") == "engine"
              and st.get("startup_preset") == "neutral",
              "P2: live `ciayn-ctl preset demo` -> running_preset demo (from the engine), startup_preset neutral",
              rc=rc, out=out[-200:], **fields(st))

        rc, out = ctl(rig, sock, "--allow-reconfigure", "--wait", "10", "preset", "neutral")
        st = rig.status()
        check(rc == 0 and st.get("running_preset") == "neutral",
              "P3: live `ciayn-ctl preset neutral` -> running_preset neutral", rc=rc, **fields(st))

        rc, out = rig.restart("demo")
        ok = rc == 0 and wait(lambda: rig.status().get("running_preset") == "demo"
                              and rig.status().get("safety") == "processing")
        st = rig.status()
        check(ok and st.get("startup_preset") == "demo",
              "P4: restart --preset demo -> running_preset demo", rc=rc, **fields(st))

        rc, out = rig.cli("disable")
        st = rig.status()
        check(rc == 0 and st.get("running_preset") is None and st.get("running_preset_source") is None,
              "P5: disable -> running_preset null (engine not running)", rc=rc, **fields(st))
    finally:
        if player is not None:
            player.kill()
            player.wait(timeout=10)
        problems = rig.close()
    check(not problems, "private stack closed cleanly; real session unchanged", problems=problems)
    print(f"preset_status_live: {'OK' if not FAILED else 'FAILED'} ({len(FAILED)} failed)")
    return 0 if not FAILED else 1


if __name__ == "__main__":
    sys.exit(main())
