#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Gate guard file lifecycle (M19) for tools/ciayn-routing, in a temporary
HOME: install, upgrade, user-modified files, foreign files (refusal and
--replace with backup + restore), uninstall, and that every other file in the
user's WirePlumber directories stays byte-identical. No systemctl, PipeWire
or WirePlumber is used.

Usage: guard_lifecycle_test.py <path to ciayn-routing> <packaging/wireplumber dir>
"""

import contextlib
import importlib.machinery
import importlib.util
import io
import os
import shutil
import sys
import tempfile

FAILURES = []


def check(ok, name):
    print(("[PASS] " if ok else "[FAIL] ") + name)
    if not ok:
        FAILURES.append(name)


def load(path):
    loader = importlib.machinery.SourceFileLoader("ciayn_routing", path)
    spec = importlib.util.spec_from_loader("ciayn_routing", loader)
    module = importlib.util.module_from_spec(spec)
    loader.exec_module(module)
    return module


def snapshot(root):
    files = {}
    for base, _, names in os.walk(root):
        for n in names:
            p = os.path.join(base, n)
            with open(p, "rb") as f:
                files[os.path.relpath(p, root)] = f.read()
    return files


def user_wireplumber(home):
    """A user's own WirePlumber configuration, which must never change."""
    files = {
        ".config/wireplumber/wireplumber.conf.d/51-my-alsa.conf": b"monitor.alsa.rules = []\n",
        ".config/wireplumber/wireplumber.conf.d/80-bluez.conf": b"monitor.bluez.properties = {}\n",
        ".local/share/wireplumber/scripts/my/thing.lua": b"-- my script\n",
        ".config/wireplumber/main.lua.d/old.lua": b"-- 0.4 leftover\n",
    }
    for rel, data in files.items():
        p = os.path.join(home, rel)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "wb") as f:
            f.write(data)
    return files


def quiet(fn, *a, **kw):
    lines = []
    r = fn(*a, log=lines.append, **kw)
    return r, lines


def main():
    cr = load(sys.argv[1])
    src = sys.argv[2]
    with tempfile.TemporaryDirectory() as tmp:
        home = os.path.join(tmp, "home")
        os.makedirs(home)
        mine = user_wireplumber(home)
        paths = cr.Paths(home)
        before = snapshot(home)

        st = cr.guard_files_state(paths, src)
        check(not st["installed"] and set(st["files"].values()) == {"missing"}, "initially: not installed")

        quiet(cr.guard_install, paths, src)
        st = cr.guard_files_state(paths, src)
        check(st["installed"] and st["current"] and st["version"] == cr.GUARD_VERSION,
              "install: both files placed, recorded, current")
        check(paths.guard_script == os.path.join(home, ".local/share/wireplumber/scripts/ciayn/gate-guard.lua")
              and paths.guard_fragment == os.path.join(home, ".config/wireplumber/wireplumber.conf.d/90-ciayn-gate-guard.conf"),
              "install: the two supported user locations only")
        check(open(paths.guard_script, "rb").read() == open(os.path.join(src, "ciayn/gate-guard.lua"), "rb").read()
              and oct(os.stat(paths.guard_script).st_mode & 0o777) == "0o644",
              "install: exact content, mode 0644")
        after = snapshot(home)
        check(all(after[k] == v for k, v in before.items()), "install: every existing file byte-identical")
        added = set(after) - set(before)
        check(added == {".local/share/wireplumber/scripts/ciayn/gate-guard.lua",
                        ".config/wireplumber/wireplumber.conf.d/90-ciayn-gate-guard.conf",
                        ".local/share/ciayn-audio/guard-manifest.json"},
              f"install: adds exactly the two guard files and the manifest ({sorted(added)})")
        frag = open(paths.guard_fragment).read()
        check("ciayn-guarded" in frag and "inherits = [ main ]" in frag and "main = {" not in frag,
              "fragment: defines the ciayn-guarded profile and does not change the stock main profile")

        # Idempotent re-install; upgrade of an unchanged own file.
        quiet(cr.guard_install, paths, src)
        check(snapshot(home).keys() == after.keys(), "re-install: idempotent, no backups of our own files")
        newsrc = os.path.join(tmp, "newsrc")
        shutil.copytree(src, newsrc)
        with open(os.path.join(newsrc, "ciayn/gate-guard.lua"), "a") as f:
            f.write("-- v-next\n")
        check(cr.guard_files_state(paths, newsrc)["current"] is False, "a newer release is detected as not current")
        quiet(cr.guard_install, paths, newsrc)
        check(open(paths.guard_script).read().endswith("-- v-next\n")
              and cr.guard_files_state(paths, newsrc)["current"]
              and not [n for n in os.listdir(os.path.dirname(paths.guard_script)) if "ciayn-" in n and n != "gate-guard.lua"],
              "upgrade: our unchanged file replaced in place, nothing set aside")

        # A file of ours modified by the user is never overwritten silently.
        with open(paths.guard_script, "a") as f:
            f.write("-- user edit\n")
        check(cr.guard_files_state(paths, src)["files"][paths.guard_script] == "modified"
              and not cr.guard_files_state(paths, src)["installed"], "a user-modified guard file is detected")
        _, lines = quiet(cr.guard_install, paths, src)
        kept = [n for n in os.listdir(os.path.dirname(paths.guard_script)) if ".ciayn-modified" in n]
        check(kept and any("modified" in l for l in lines) and cr.guard_files_state(paths, src)["installed"],
              "re-install over a modified file: the edit is kept as *.ciayn-modified")
        for n in kept:
            os.remove(os.path.join(os.path.dirname(paths.guard_script), n))

        # Uninstall: only our files; everything else byte-identical.
        removed, _ = quiet(cr.guard_uninstall, paths)
        check(removed and snapshot(home) == before, "uninstall: HOME byte-identical to before install")
        again, _ = quiet(cr.guard_uninstall, paths)
        check(not again, "second uninstall: harmless no-op")

        # A foreign file at our path: refused, or set aside with --replace.
        os.makedirs(os.path.dirname(paths.guard_fragment), exist_ok=True)
        with open(paths.guard_fragment, "w") as f:
            f.write("# someone else's file with the same name\n")
        before_foreign = snapshot(home)
        try:
            quiet(cr.guard_install, paths, src)
            refused = False
        except RuntimeError as e:
            refused = "--replace" in str(e)
        check(refused and snapshot(home) == before_foreign, "foreign file: install refused, nothing changed")
        quiet(cr.guard_install, paths, src, replace=True)
        backups = [n for n in os.listdir(os.path.dirname(paths.guard_fragment)) if ".ciayn-backup-" in n]
        check(len(backups) == 1 and cr.guard_files_state(paths, src)["installed"],
              "--replace: the foreign file is set aside as a recorded backup")
        quiet(cr.guard_uninstall, paths)
        check(snapshot(home) == before_foreign, "uninstall after --replace: the foreign file is restored exactly")
        os.remove(paths.guard_fragment)

        # The user's own files were never touched at any point.
        final = snapshot(home)
        check(all(final.get(k) == v for k, v in {os.path.normpath(k): v for k, v in mine.items()}.items()),
              "the user's own WirePlumber files are unchanged")

        # CLI: guard uninstall refuses while routing is enabled.
        quiet(cr.guard_install, paths, src)
        r = cr.Routing(paths, cr.Names(), "session")
        os.makedirs(os.path.dirname(r.dropin_path()), exist_ok=True)
        with open(r.dropin_path(), "w") as f:
            f.write(cr.dropin_text(cr.Names(), "ab" * 16))
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            rc = cr.main(["--home", home, "guard", "uninstall"])
        check(rc == 1 and os.path.isfile(paths.guard_script), "guard uninstall refuses while routing is enabled")
        os.remove(r.dropin_path())
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            rc = cr.main(["--home", home, "--guard-source", src, "guard", "status", "--json"])
        check(rc == 0 and '"installed": true' in out.getvalue(), "guard status --json")
        with contextlib.redirect_stdout(io.StringIO()):
            rc = cr.main(["--home", home, "guard", "uninstall"])
        check(rc == 0 and not os.path.exists(paths.guard_script), "CLI guard uninstall")

    if FAILURES:
        print(f"\n{len(FAILURES)} guard lifecycle test(s) failed.")
        return 1
    print("\nAll guard lifecycle tests passed.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
