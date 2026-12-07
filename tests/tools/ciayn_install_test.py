#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""tools/ciayn-install (M19) in a temporary HOME: refusal of test-hook and
incomplete builds, a real `cmake --install` of the build (production files
only), launchers, desktop entry and icon, idempotent re-install, upgrade,
pruning, rollback, verify, foreign and user-modified files, the routing
interlock, gate guard sync, Milestone 13 migration, and an uninstall that
leaves HOME as it was. The preset directory (~/.config/CiAYN) is
byte-identical throughout. No systemctl and no PipeWire are used.

Usage: ciayn_install_test.py <tools/ciayn-install> <build dir>
"""

import importlib.machinery
import importlib.util
import json
import os
import shutil
import subprocess
import sys

sys.dont_write_bytecode = True     # never write __pycache__ into an install tree
import tempfile

FAILURES = []
PY = sys.executable
LAST = []


def check(ok, name):
    print(("[PASS] " if ok else "[FAIL] ") + name)
    if not ok:
        FAILURES.append(name)
        if LAST:
            print(f"       last: ciayn-install {' '.join(LAST[0])} -> {LAST[1]}\n       out: {LAST[2][-400:]!r}"
                  f"\n       err: {LAST[3][-400:]!r}")


def load(path, name):
    loader = importlib.machinery.SourceFileLoader(name, path)
    spec = importlib.util.spec_from_loader(name, loader)
    m = importlib.util.module_from_spec(spec)
    loader.exec_module(m)
    return m


def snapshot(root, skip=()):
    out = {}
    for base, dirs, names in os.walk(root):
        for n in names:
            p = os.path.join(base, n)
            rel = os.path.relpath(p, root)
            if any(rel.startswith(s) for s in skip):
                continue
            out[rel] = os.readlink(p) if os.path.islink(p) else open(p, "rb").read()
    return out


FAKE_CMAKE = r'''#!/usr/bin/env python3
# Test stand-in for `cmake --install BUILD --prefix DIR`: copies a staged tree
# and applies $FAKE_MARK (a different build) to it.
import os, shutil, sys
prefix = sys.argv[sys.argv.index("--prefix") + 1]
shutil.copytree(os.environ["FAKE_STAGE"], prefix, symlinks=True)
mark = os.environ.get("FAKE_MARK")
if mark:
    with open(os.path.join(prefix, "share", "ciayn-audio", "marker"), "w") as f:
        f.write(mark)
if os.environ.get("FAKE_GUARD"):
    with open(os.path.join(prefix, "share", "ciayn-audio", "wireplumber", "ciayn", "gate-guard.lua"), "a") as f:
        f.write("-- " + os.environ["FAKE_GUARD"] + "\n")
if os.environ.get("FAKE_EXTRA"):
    open(os.path.join(prefix, "bin", os.environ["FAKE_EXTRA"]), "w").close()
'''


def main():
    tool, build = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    ci = load(tool, "ciayn_install")
    with tempfile.TemporaryDirectory() as tmp:
        home = os.path.join(tmp, "home")
        presets = os.path.join(home, ".config", "CiAYN", "presets")
        os.makedirs(presets)
        with open(os.path.join(presets, "my-preset.json"), "w") as f:
            f.write('{"name": "mine"}\n')
        with open(os.path.join(home, ".config", "CiAYN", "gui.ini"), "w") as f:
            f.write("[General]\nx=1\n")
        os.makedirs(os.path.join(home, ".local", "bin"))
        with open(os.path.join(home, ".local", "bin", "other-tool"), "w") as f:
            f.write("#!/bin/sh\n")
        user_cfg = snapshot(os.path.join(home, ".config"))
        initial = snapshot(home)
        paths = ci.Paths(home)

        def run(*argv, env=None):
            e = dict(os.environ)
            e.update(env or {})
            r = subprocess.run([PY, tool, "--home", home, *argv], capture_output=True, text=True, env=e,
                               timeout=900)
            LAST[:] = [argv, r.returncode, r.stdout, r.stderr]
            return r.returncode, r.stdout, r.stderr

        # --- refused builds: nothing is written --------------------------------
        bad = os.path.join(tmp, "bad-build")
        os.makedirs(os.path.join(bad, "bin"))
        with open(os.path.join(bad, "CMakeCache.txt"), "w") as f:
            f.write("CIAYN_TEST_HOOKS:BOOL=ON\nCIAYN_BUILD_PIPEWIRE:BOOL=ON\n")
        rc, out, err = run("install", "--build", bad)
        check(rc == 2 and "CIAYN_TEST_HOOKS" in err and snapshot(home) == initial,
              "a CIAYN_TEST_HOOKS build is refused; HOME unchanged")
        rc, out, err = run("check", "--build", bad)
        check(rc == 2 and "CIAYN_TEST_HOOKS" in out, "check reports the test-hooks build")
        rc, out, err = run("install", "--build", os.path.join(tmp, "nowhere"))
        check(rc == 2 and snapshot(home) == initial, "a non-build directory is refused")

        # --- a real cmake --install of the build --------------------------------
        rc, out, err = run("check", "--build", build)
        check(rc == 0, "check: the build can be installed")
        rc, out, err = run("install", "--build", build)
        check(rc == 0, f"install from the real build ({err.strip()[-300:]})")
        cur = ci.link_target(paths.current)
        tree = os.path.join(paths.versions, cur or "?")
        bins = sorted(os.listdir(os.path.join(tree, "bin"))) if cur else []
        with open(os.path.join(build, "ciayn-build-info.json")) as f:
            version = json.load(f)["version"]
        check(cur and cur.startswith(version + "-") and os.path.isdir(tree), f"current -> versions/{cur} ({version})")
        check(set(bins) >= {"ciayn-audio", "ciayn-routing", "ciayn-ctl", "ciayn-doctor", "ciayn-install",
                            "ciayn-presets", "ciayn-preset-info"}
              and not [b for b in bins if b.endswith("_test") or b in ("ciayn-control-sim", "ciayn_pw_filter",
                                                                      "ciayn_pipewire_probe")],
              f"install tree: production executables only ({bins})")
        info = json.load(open(os.path.join(tree, "share", "ciayn-audio", "build-info.json"))) if cur else {}
        check(info.get("test_hooks") is False, "build-info: test_hooks false")
        # Every installed executable reports the project version.
        reported = {}
        for b in ("ciayn-audio", "ciayn-presets", "ciayn-preset-info", "ciayn-routing", "ciayn-ctl",
                  "ciayn-doctor", "ciayn-install"):
            exe = os.path.join(tree, "bin", b)
            argv = [sys.executable, "-I", exe] if b in ("ciayn-routing", "ciayn-ctl", "ciayn-doctor",
                                                         "ciayn-install") else [exe]
            r = subprocess.run(argv + ["--version"], capture_output=True, text=True, timeout=30)
            reported[b] = (r.returncode, r.stdout.strip())
        check(info.get("version") == version
              and all(rc == 0 and out == f"{b} {version}" for b, (rc, out) in reported.items()),
              f"--version: every installed executable reports {version} ({reported})")
        rc, out, err = run("verify")
        check(rc == 0, "verify: every file matches")
        stage = os.path.join(tmp, "stage")
        shutil.copytree(tree, stage, symlinks=True)

        launcher = paths.launcher("ciayn-routing")
        r = subprocess.run([launcher, "--help"], capture_output=True, text=True)
        check(r.returncode == 0 and "ciayn-routing" in r.stdout, "launcher ~/.local/bin/ciayn-routing runs current")
        check(open(launcher).read().count(paths.current) == 1, "launchers exec through current/ (survive upgrades)")
        with_gui = os.path.isfile(os.path.join(tree, "bin", "ciayn-audio-gui"))
        if with_gui:
            desk = open(paths.desktop).read()
            check(f"Exec={paths.launcher('ciayn-audio-gui')}" in desk and "Icon=ciayn-audio" in desk
                  and os.path.isfile(paths.icon), "desktop entry (Exec = launcher) and icon installed")
            dv = shutil.which("desktop-file-validate")
            if dv:
                r = subprocess.run([dv, paths.desktop], capture_output=True, text=True)
                check(r.returncode == 0 and not r.stdout.strip(), f"desktop-file-validate ({r.stdout.strip()})")
        check(snapshot(os.path.join(home, ".config")) == user_cfg, "presets and settings byte-identical (install)")
        check(open(os.path.join(home, ".local", "bin", "other-tool")).read() == "#!/bin/sh\n",
              "an unrelated file in ~/.local/bin untouched")

        # The routing tool in the tree maps a versioned binary to current/.
        cr = load(os.path.join(tree, "bin", "ciayn-routing"), "cr_installed")
        check(cr.stable_binary(os.path.join(tree, "bin", "ciayn-audio"))
              == os.path.join(paths.current, "bin", "ciayn-audio"),
              "ciayn-routing: the GUI's versioned --binary becomes current/bin/ciayn-audio (units survive upgrades)")

        fake = os.path.join(tmp, "fake-cmake")
        with open(fake, "w") as f:
            f.write(FAKE_CMAKE)
        os.chmod(fake, 0o755)
        fenv = {"CIAYN_INSTALL_CMAKE": fake, "FAKE_STAGE": stage}

        # --- idempotent re-install ---------------------------------------------
        before = snapshot(home, skip=(".local/share/ciayn-audio/install-manifest.json",))
        rc, out, err = run("install", "--build", build, env=fenv)
        check(rc == 0 and "already present" in out and ci.link_target(paths.previous) is None
              and snapshot(home, skip=(".local/share/ciayn-audio/install-manifest.json",)) == before,
              "re-install of the same build: idempotent (no previous, nothing changed)")

        # --- upgrade, prune, rollback -------------------------------------------
        rc, out, err = run("install", "--build", build, env={**fenv, "FAKE_MARK": "v2"})
        v2 = ci.link_target(paths.current)
        check(rc == 0 and v2 != cur and ci.link_target(paths.previous) == cur and "upgraded" in out,
              "upgrade: new version current, old version previous")
        rc, out, err = run("install", "--build", build, env={**fenv, "FAKE_MARK": "v3"})
        v3 = ci.link_target(paths.current)
        check(rc == 0 and ci.link_target(paths.previous) == v2 and sorted(os.listdir(paths.versions)) == sorted([v2, v3])
              and f"removed old version {cur}" in out, "second upgrade: only current and previous kept")
        rc, out, err = run("rollback")
        check(rc == 0 and ci.link_target(paths.current) == v2 and ci.link_target(paths.previous) == v3,
              "rollback: current and previous switched")
        rc, out, err = run("verify")
        check(rc == 0, "verify after rollback")
        rc, out, err = run("rollback")
        check(rc == 0 and ci.link_target(paths.current) == v3, "rollback again: back to the newer version")

        # --- verify detects changes ----------------------------------------------
        target = os.path.join(paths.versions, v3, "bin", "ciayn-routing")
        saved = open(target, "rb").read()
        with open(target, "ab") as f:
            f.write(b"# tampered\n")
        rc, out, err = run("verify")
        check(rc == 1 and "files differ" in out, "verify: a modified file in the tree is reported (exit 1)")
        rc, out, err = run("rollback")
        rc2, out2, _ = run("verify")
        with open(target, "wb") as f:
            f.write(saved)
        # (rollback is refused only when the *target* does not verify; here the target is fine)
        check(rc == 0, "rollback to a verified previous version works with a damaged current")
        run("rollback")
        rc, out, err = run("verify")
        check(rc == 0, "verify ok again after repair")

        # --- a refused staged tree: test executables -----------------------------
        rc, out, err = run("install", "--build", build, env={**fenv, "FAKE_MARK": "v4", "FAKE_EXTRA": "ciayn_x_test"})
        check(rc == 2 and "test or development executables" in err and ci.link_target(paths.current) == v3
              and not [n for n in os.listdir(paths.versions) if n.startswith(".staging")],
              "a tree with a test executable is refused; staging removed, current unchanged")

        # --- user-modified and foreign files outside the tree ---------------------
        ctl = paths.launcher("ciayn-ctl")
        with open(ctl, "a") as f:
            f.write("# my edit\n")
        rc, out, err = run("install", "--build", build, env={**fenv, "FAKE_MARK": "v5"})
        check(rc == 0 and os.path.isfile(ctl + ".ciayn-modified") and "my edit" not in open(ctl).read(),
              "a user-modified launcher is kept as *.ciayn-modified on upgrade")
        os.remove(ctl + ".ciayn-modified")

        # --- gate guard: not installed stays not installed; installed is synced ----
        guard_script = os.path.join(home, ".local", "share", "wireplumber", "scripts", "ciayn", "gate-guard.lua")
        check(not os.path.exists(guard_script), "install never installs the gate guard by itself")
        r = subprocess.run([paths.launcher("ciayn-routing"), "--home", home, "guard", "install"],
                           capture_output=True, text=True)
        check(r.returncode == 0 and os.path.isfile(guard_script), "guard installed explicitly (ciayn-routing)")
        rc, out, err = run("install", "--build", build, env={**fenv, "FAKE_MARK": "v6", "FAKE_GUARD": "next"})
        check(rc == 0 and open(guard_script).read().endswith("-- next\n") and "gate guard updated" in out,
              "upgrade: an installed gate guard follows the installed version")

        # --- routing interlock -----------------------------------------------------
        r = cr.Routing(cr.Paths(home), cr.Names(), "session")
        os.makedirs(os.path.dirname(r.dropin_path()), exist_ok=True)
        with open(r.dropin_path(), "w") as f:
            f.write(cr.dropin_text(cr.Names(), "ab" * 16))
        snap = snapshot(home)
        rc, out, err = run("uninstall")
        check(rc == 2 and "routing is enabled" in err and snapshot(home) == snap,
              "uninstall refused while routing is enabled; nothing changed")
        rc, out, err = run("uninstall", "--disable-routing")
        check(rc != 0 and os.path.isdir(paths.current) and os.path.isfile(r.dropin_path()),
              "--disable-routing: a failed disable (no systemctl in an isolated HOME) stops the uninstall")
        os.remove(r.dropin_path())

        # --- uninstall restores a foreign launcher, keeps presets -----------------
        rc, out, err = run("uninstall")
        check(rc == 0 and not os.path.exists(paths.root) and not os.path.exists(guard_script),
              "uninstall: version trees, links and the gate guard removed")
        left = snapshot(home)
        extra = {k for k in left if k not in initial}
        check(not extra and all(left.get(k) == v for k, v in initial.items()),
              f"uninstall: HOME as before install (extra: {sorted(extra)[:5]})")

        foreign = paths.launcher("ciayn-ctl")
        with open(foreign, "w") as f:
            f.write("#!/bin/sh\necho someone else's ciayn-ctl\n")
        with_foreign = snapshot(home)
        rc, out, err = run("install", "--build", build, env=fenv)
        check(rc == 2 and "--replace" in err and snapshot(home) == with_foreign,
              "a foreign file at a launcher path: install refused, nothing changed")
        rc, out, err = run("install", "--build", build, "--replace", env=fenv)
        backups = [n for n in os.listdir(paths.bindir) if n.startswith("ciayn-ctl.ciayn-backup-")]
        check(rc == 0 and len(backups) == 1, "--replace: the foreign file is kept as a backup")
        rc, out, err = run("uninstall")
        check(rc == 0 and snapshot(home) == with_foreign, "uninstall restores the foreign file exactly")
        os.remove(foreign)

        # --- Milestone 13 migration ------------------------------------------------
        legacy = load(os.path.join(stage, "bin", "ciayn-routing"), "cr_legacy")
        lp = legacy.Paths(home)
        legacy.install(lp, os.path.join(stage, "bin", "ciayn-audio"), log=lambda *_: None)
        check(os.path.isfile(lp.manifest) and os.path.isfile(lp.binary), "a Milestone 13 installation exists")
        rc, out, err = run("install", "--build", build, env=fenv)
        check(rc == 0 and "migrated" in out and not os.path.exists(lp.manifest) and not os.path.exists(lp.binary)
              and not os.path.exists(lp.unit), "install migrates the Milestone 13 installation")
        rc, out, err = run("status", "--json")
        st = json.loads(out) if rc == 0 else {}
        check(st.get("installed") and not st.get("legacy_m13") and not st.get("problems"), "status --json")
        rc, out, err = run("uninstall")
        check(rc == 0, "final uninstall")
        check(snapshot(os.path.join(home, ".config")) == user_cfg,
              "~/.config/CiAYN (presets, settings) byte-identical through every step")

    if FAILURES:
        print(f"\n{len(FAILURES)} ciayn-install test(s) failed.")
        return 1
    print("\nAll ciayn-install tests passed.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
