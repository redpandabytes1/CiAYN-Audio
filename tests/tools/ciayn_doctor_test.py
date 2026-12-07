#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""tools/ciayn-doctor (M19): every check and its exit status, with fake
PipeWire/WirePlumber version commands, a fake `ciayn-routing status --json`
and a temporary HOME (with a ciayn-install installation built from a fake
tree). Proves the doctor is read-only: HOME is byte-identical after every
run.

Usage: ciayn_doctor_test.py <tools dir> <packaging/wireplumber dir>
"""

import json
import os
import shutil
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True

FAILURES = []
PY = sys.executable


def check(ok, name, detail=""):
    print(("[PASS] " if ok else "[FAIL] ") + name)
    if not ok:
        FAILURES.append(name)
        if detail:
            print("       " + detail.replace("\n", "\n       ")[:1500])


def snapshot(root):
    out = {}
    for base, _, names in os.walk(root):
        for n in names:
            p = os.path.join(base, n)
            out[os.path.relpath(p, root)] = os.readlink(p) if os.path.islink(p) else open(p, "rb").read()
        out[os.path.relpath(base, root) + "/"] = oct(os.stat(base).st_mode)
    return out


def write(path, text, mode=0o644):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w") as f:
        f.write(text)
    os.chmod(path, mode)


FAKE_ROUTING = '''#!/usr/bin/env python3
import json, os, sys
st = json.load(open(os.environ["DOCTOR_STATUS"]))
print(json.dumps(st))
sys.exit(0)
'''

FAKE_CMAKE = '''#!/usr/bin/env python3
import os, shutil, sys
shutil.copytree(os.environ["FAKE_STAGE"], sys.argv[sys.argv.index("--prefix") + 1])
'''


def status(**kw):
    st = {"pipewire": "connected", "safety": "off", "failure": None, "routing_mode": None, "units": {},
          "issues": [], "guard": {"installed": False, "version_ok": False, "effective": False},
          "held_streams": [], "default_sink": "alsa_output.pci", "configured_default_sink": "alsa_output.pci"}
    for k, v in kw.items():
        if k == "guard":
            st["guard"].update(v)
        else:
            st[k] = v
    return st


def main():
    tools, guard_src = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    doctor = os.path.join(tools, "ciayn-doctor")
    with tempfile.TemporaryDirectory() as tmp:
        home = os.path.join(tmp, "home")
        write(os.path.join(home, ".config", "CiAYN", "presets", "a.json"), "{}\n")
        write(os.path.join(home, ".config", "CiAYN", "presets", "b.json"), "{}\n")
        fakebin = os.path.join(tmp, "fakebin")
        wpver = os.path.join(tmp, "wp-version")
        write(wpver, "0.5.19")
        write(os.path.join(fakebin, "pipewire"),
              "#!/bin/sh\necho 'pipewire\\nCompiled with libpipewire 1.4.9\\nLinked with libpipewire 1.4.9'\n", 0o755)
        write(os.path.join(fakebin, "wireplumber"),
              f"#!/bin/sh\necho \"wireplumber\\nCompiled with libwireplumber $(cat {wpver})\\n"
              f"Linked with libwireplumber $(cat {wpver})\"\n", 0o755)
        # Anything that would change the session fails loudly if ever called.
        for forbidden in ("systemctl", "pw-metadata", "pw-link", "wpctl", "pw-cli"):
            write(os.path.join(fakebin, forbidden),
                  f"#!/bin/sh\necho called >> {tmp}/forbidden-{forbidden}\nexit 1\n", 0o755)
        routing = os.path.join(tmp, "fake-routing")
        write(routing, FAKE_ROUTING, 0o755)
        status_file = os.path.join(tmp, "status.json")
        env = dict(os.environ, PATH=fakebin + os.pathsep + os.environ["PATH"], DOCTOR_STATUS=status_file)

        def doctor_run(st, *extra):
            with open(status_file, "w") as f:
                json.dump(st, f)
            before = snapshot(home)
            r = subprocess.run([PY, doctor, "--home", home, "--routing", routing, "--json", *extra],
                               capture_output=True, text=True, env=env, timeout=120)
            unchanged = snapshot(home) == before
            try:
                out = json.loads(r.stdout)
            except ValueError:
                out = {"checks": [], "raw": r.stdout + r.stderr}
            return r.returncode, out, unchanged

        def has(out, section, level, text=""):
            return any(c["section"] == section and c["level"] == level and text in c["message"]
                       for c in out["checks"])

        rc, out, same = doctor_run(status())
        check(rc == 0 and out.get("result") == "ok" and same, "routing off, nothing installed: exit 0, read-only",
              json.dumps(out, indent=1))
        check(has(out, "versions", "ok", "WirePlumber 0.5.19") and has(out, "versions", "ok", "PipeWire 1.4.9"),
              "versions reported")
        check(has(out, "install", "info", "not installed") and has(out, "presets", "ok", "2 preset file(s)")
              and has(out, "default", "ok", "alsa_output.pci") and has(out, "guard", "info", "not installed"),
              "install / presets / default / guard sections")

        write(wpver, "0.5.20")
        rc, out, same = doctor_run(status())
        check(rc == 1 and has(out, "versions", "warning", "0.5.20") and same,
              "unsupported WirePlumber version: warning, exit 1")
        write(wpver, "0.5.19")

        g_ok = {"installed": True, "version_ok": True, "effective": True, "armed": True}
        rc, out, same = doctor_run(status(safety="processing", routing_mode="session", guard=g_ok,
                                          held_streams=[{"stream": "firefox", "id": 71, "target": "hdmi-out"}]))
        check(rc == 0 and has(out, "routing", "ok", "processed") and has(out, "guard", "ok", "effective")
              and has(out, "guard", "info", "firefox -> hdmi-out") and same,
              "processing, guard effective, held stream listed: exit 0")

        rc, out, same = doctor_run(status(safety="failed", routing_mode="persistent", guard=g_ok,
                                          failure={"step": "E4", "detail": "engine not ready"}))
        hint = [c["hint"] for c in out["checks"] if c["section"] == "routing" and c["level"] == "error"]
        check(rc == 2 and has(out, "routing", "error", "E4") and hint and "retry" in hint[0] and same,
              "failed: error with step and a retry / disable hint, exit 2")

        rc, out, same = doctor_run(status(safety="guard-lost", routing_mode="session",
                                          guard={"installed": True, "version_ok": True, "effective": False}))
        check(rc == 2 and has(out, "routing", "error", "no longer effective")
              and has(out, "guard", "error", "not effective") and same, "guard lost: errors, exit 2")

        rc, out, same = doctor_run(status(safety="failed", routing_mode="session", guard=g_ok, units={
            "ciayn-audio.service": {"LoadState": "loaded", "ActiveState": "failed", "SubState": "failed",
                                    "NRestarts": "8"},
            "ciayn-gate.service": {"LoadState": "not-found", "ActiveState": "inactive"}}))
        check(has(out, "routing", "warning", "ciayn-audio.service: failed (failed), restarted 8 time(s)")
              and not any("ciayn-gate.service" in c["message"] for c in out["checks"]),
              "unit states summarised (a failed unit warns; units that do not exist are omitted)")

        rc, out, same = doctor_run(status(safety="bypassed", routing_mode="session", guard=g_ok))
        check(rc == 1 and has(out, "routing", "warning", "bypassed"), "bypassed: warning, exit 1")

        rc, out, same = doctor_run(status(default_sink="ciayn-audio-sink"))
        check(rc == 2 and has(out, "default", "error", "ciayn-audio-sink"), "the gate as default output: error")

        rc, out, same = doctor_run({"pipewire": "unavailable", "safety": "unavailable", "guard": {}})
        check(rc == 2 and has(out, "routing", "error", "PipeWire is not available"), "PipeWire unavailable: error")

        # An installation (fake tree through ciayn-install), verified and then damaged.
        stage = os.path.join(tmp, "stage")
        for name in ("ciayn-routing", "ciayn-ctl", "ciayn-doctor", "ciayn-install"):
            os.makedirs(os.path.join(stage, "bin"), exist_ok=True)
            shutil.copy(os.path.join(tools, name), os.path.join(stage, "bin", name))
        for name in ("ciayn-audio", "ciayn-presets", "ciayn-preset-info"):
            write(os.path.join(stage, "bin", name), "#!/bin/sh\n", 0o755)
        shutil.copytree(guard_src, os.path.join(stage, "share", "ciayn-audio", "wireplumber"))
        write(os.path.join(stage, "share", "ciayn-audio", "build-info.json"),
              json.dumps({"version": "9.9.9", "test_hooks": False}))
        build = os.path.join(tmp, "build")
        write(os.path.join(build, "CMakeCache.txt"),
              "CIAYN_TEST_HOOKS:BOOL=OFF\nCIAYN_BUILD_PIPEWIRE:BOOL=ON\nCMAKE_BUILD_TYPE:STRING=Release\n")
        for name in ("ciayn-audio", "ciayn-presets", "ciayn-preset-info"):
            write(os.path.join(build, "bin", name), "#!/bin/sh\n", 0o755)
        fake_cmake = os.path.join(tmp, "fake-cmake")
        write(fake_cmake, FAKE_CMAKE, 0o755)
        r = subprocess.run([PY, os.path.join(tools, "ciayn-install"), "--home", home, "install", "--build", build],
                           capture_output=True, text=True,
                           env=dict(env, CIAYN_INSTALL_CMAKE=fake_cmake, FAKE_STAGE=stage))
        check(r.returncode == 0, "test installation created", r.stdout + r.stderr)
        rc, out, same = doctor_run(status())
        check(rc == 0 and has(out, "install", "ok", "9.9.9-") and same, "installed version verified")
        launcher = os.path.join(home, ".local", "bin", "ciayn-ctl")
        with open(launcher, "a") as f:
            f.write("# changed\n")
        rc, out, same = doctor_run(status())
        check(rc == 2 and has(out, "install", "error", "ciayn-ctl was modified") and same,
              "a modified installed file: error, exit 2")

        presets = os.path.join(home, ".config", "CiAYN", "presets")
        os.chmod(presets, 0o000)
        try:
            rc, out, same = doctor_run(status())
            readable = os.access(presets, os.R_OK)        # running as root?
            check(readable or has(out, "presets", "error", "not readable"), "unreadable preset directory: error")
        finally:
            os.chmod(presets, 0o700)

        r = subprocess.run([PY, doctor, "--home", home, "--routing", routing], capture_output=True, text=True,
                           env=env, timeout=120)
        check(r.returncode == 2 and "[FAIL]" in r.stdout and "Errors found." in r.stdout, "text output")
        called = [n for n in os.listdir(tmp) if n.startswith("forbidden-")]
        check(not called, f"no session-changing command was ever run ({called})")

    if FAILURES:
        print(f"\n{len(FAILURES)} ciayn-doctor test(s) failed.")
        return 1
    print("\nAll ciayn-doctor tests passed.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
