#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""v1.2 preset compatibility with real CiAYN 1.1.0 files.

The fixtures in tests/fixtures/v1.1 were written by ciayn-presets 1.1.0
(schema 2): "V11 Custom" (demo-based: dry 0.8, wet 0.35, width 1.7, mix
0.6, delay 4.5 ms, reverse, +2 dB output, clarity off; the startup
selection) and "V11 Max" (the 1.1 maxima: dry 1.0, wet 1.0, width 2.0),
plus an export and a backup.

Checked with this version's ciayn-presets:
  * both presets list and load as "ok" with every value exactly as written
    by 1.1.0 (schema 2 needs no migration in 1.2);
  * reading never rewrites a file (list, show, validate, startup get);
  * the 1.1 export imports and the 1.1 backup verifies and restores;
  * an explicit save writes schema 3; dry 2.0 and width 5.0 save and load
    exactly; dry above 2.0 and width above 5.0 are refused (nothing written).

With a second argument (a ciayn-presets 1.1.0 binary), the rollback case:
  * 1.1.0 lists a schema-3 preset as incompatible, never loads it and
    leaves every file byte-identical; it never loads a preset from a 1.2
    backup; untouched schema-2 presets stay usable in 1.1.0.

Usage: v11_compat_test.py CIAYN_PRESETS [CIAYN_PRESETS_1_1_0]
"""

import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile

FAILURES = []
HERE = os.path.dirname(os.path.abspath(__file__))
FIX = os.path.join(HERE, "..", "fixtures", "v1.1")
CUSTOM = "4ef8bc05a528af073d5cfbbea555f7a2"
MAX = "f8a13ce31d5d479948b11a63055cafb4"


def check(ok, name):
    print(("[PASS] " if ok else "[FAIL] ") + name)
    if not ok:
        FAILURES.append(name)


def run(tool, lib, *args):
    env = dict(os.environ)
    env.pop("CIAYN_PRESET_DIR", None)
    p = subprocess.run([tool, "--preset-dir", lib, "--json", *args], capture_output=True, text=True, env=env,
                       timeout=60)
    try:
        out = json.loads(p.stdout) if p.stdout.strip() else None
    except json.JSONDecodeError:
        out = None
    return p.returncode, out, p.stdout + p.stderr


def digest(d):
    """SHA-256 of every file except the store's empty ".lock" (created on first use)."""
    h = {}
    for root, _, files in os.walk(d):
        for f in files:
            if f == ".lock":
                continue
            path = os.path.join(root, f)
            with open(path, "rb") as fh:
                h[os.path.relpath(path, d)] = hashlib.sha256(fh.read()).hexdigest()
    return h


def private_copy(src, dst):
    shutil.copytree(src, dst)
    os.chmod(dst, 0o700)   # the store refuses a directory other users can read
    for f in os.listdir(dst):
        os.chmod(os.path.join(dst, f), 0o600)


def status_of(out, pid):
    rows = out.get("presets", []) if isinstance(out, dict) else []
    row = next((r for r in rows if r.get("id") == pid), None)
    return row.get("status") if row else None


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    tool = sys.argv[1]
    old_tool = sys.argv[2] if len(sys.argv) > 2 and sys.argv[2] else None
    fixtures = {pid: json.load(open(os.path.join(FIX, "library", pid + ".json"))) for pid in (CUSTOM, MAX)}
    check(all(f["schema_version"] == 2 and f["created_with"]["version"] == "1.1.0" for f in fixtures.values()),
          "fixtures: written by ciayn-presets 1.1.0, schema 2")
    custom = fixtures[CUSTOM]["parameters"]
    check(custom["reverb.dry"] == 0.8 and custom["surround.width"] == 1.7 and custom["clarity.enabled"] is False
          and fixtures[MAX]["parameters"]["reverb.dry"] == 1.0 and fixtures[MAX]["parameters"]["surround.width"] == 2.0,
          "fixtures: the expected v1.1 values (dry 0.8 / width 1.7; maxima dry 1.0 / width 2.0)")

    with tempfile.TemporaryDirectory() as tmp:
        lib = os.path.join(tmp, "presets")
        private_copy(os.path.join(FIX, "library"), lib)
        before = digest(lib)

        rc, out, raw = run(tool, lib, "list")
        check(rc == 0 and status_of(out, CUSTOM) == "ok" and status_of(out, MAX) == "ok",
              f"list: both v1.1 presets are ok ({status_of(out, CUSTOM)}, {status_of(out, MAX)})")
        for pid, fx in fixtures.items():
            rc, out, raw = run(tool, lib, "show", pid)
            params = out.get("parameters", {}) if isinstance(out, dict) else {}
            kept = rc == 0 and len(params) == len(fx["parameters"]) \
                and all(params.get(k) == v for k, v in fx["parameters"].items())
            check(kept and out.get("status") == "ok",
                  f"show {fx['name']}: status ok, all {len(fx['parameters'])} values exactly as written by 1.1.0")
        rc, _, _ = run(tool, lib, "validate", os.path.join(lib, CUSTOM + ".json"))
        rc2, out2, _ = run(tool, lib, "startup", "get")
        check(rc == 0 and rc2 == 0 and isinstance(out2, dict) and out2.get("startup") == "custom:" + CUSTOM,
              "validate and startup get succeed; the startup selection is kept")
        check(digest(lib) == before, "reading (list, show, validate, startup) never rewrites a v1.1 file")

        # Export / import and backup / restore into fresh libraries.
        fresh = os.path.join(tmp, "fresh")
        rc, _, raw = run(tool, fresh, "import", os.path.join(FIX, "v11-export.json"))
        rc_l, lst, _ = run(tool, fresh, "list")
        imp = [r for r in (lst or {}).get("presets", []) if r.get("name", "").startswith("V11 Custom")]
        ok = False
        if rc == 0 and imp:
            _, shown, _ = run(tool, fresh, "show", imp[0]["id"])
            ok = all(shown["parameters"].get(k) == v for k, v in custom.items())
        check(ok, f"import of the v1.1 export: every value kept ({raw.strip()[:120]})")

        rc, _, raw = run(tool, fresh, "verify-backup", os.path.join(FIX, "v11-backup.json"))
        check(rc == 0, f"verify-backup of the v1.1 backup ({raw.strip()[:160]})")
        restored = os.path.join(tmp, "restored")
        rc_dry, _, _ = run(tool, restored, "restore", os.path.join(FIX, "v11-backup.json"), "--dry-run")
        rc, _, raw = run(tool, restored, "restore", os.path.join(FIX, "v11-backup.json"), "--yes")
        ok = rc_dry == 0 and rc == 0
        for pid, fx in fixtures.items():
            _, shown, _ = run(tool, restored, "show", pid)
            ok = ok and isinstance(shown, dict) and all(shown["parameters"].get(k) == v for k, v in fx["parameters"].items())
        check(ok, f"restore of the v1.1 backup (dry run, then real): both presets, values kept ({raw.strip()[:100]})")

        # 1.2 ranges: an explicit save writes schema 3; boundaries.
        vals = dict(custom)
        vals["reverb.dry"] = 2.0
        vals["surround.width"] = 5.0
        rc, out, raw = run(tool, lib, "update", CUSTOM, "--revision", "1", "--values", json.dumps(vals))
        with open(os.path.join(lib, CUSTOM + ".json")) as fh:
            saved = json.load(fh)
        check(rc == 0 and saved["schema_version"] == 3 and saved["parameters"]["reverb.dry"] == 2.0
              and saved["parameters"]["surround.width"] == 5.0,
              f"update to dry 2.0 / width 5.0: written as schema 3 ({raw.strip()[:120]})")
        rc, shown, _ = run(tool, lib, "show", CUSTOM)
        check(rc == 0 and shown["parameters"]["reverb.dry"] == 2.0 and shown["parameters"]["surround.width"] == 5.0
              and all(shown["parameters"].get(k) == v for k, v in vals.items()),
              "show after update: dry 2.0, width 5.0 and every other value exact")
        frozen = digest(lib)
        refused = []
        for key, bad in (("reverb.dry", 2.01), ("surround.width", 5.01), ("reverb.wet", 1.01)):
            v = dict(vals)
            v[key] = bad
            rc, out, raw = run(tool, lib, "update", CUSTOM, "--revision", "2", "--values", json.dumps(v))
            refused.append(rc != 0)
        check(all(refused) and digest(lib) == frozen,
              "update with dry 2.01, width 5.01 or wet 1.01: refused, nothing written")
        check(digest(lib)[MAX + ".json"] == before[MAX + ".json"],
              "the untouched v1.1 preset stays schema 2, byte-identical")

        if old_tool:
            # Rollback: CiAYN 1.1.0 against the mixed library (one schema-3, one schema-2 preset).
            backup3 = os.path.join(tmp, "v12-backup.json")
            rc_b, _, _ = run(tool, lib, "backup", "--output", backup3)
            frozen = digest(lib)
            with open(backup3, "rb") as fh:
                backup_hash = hashlib.sha256(fh.read()).hexdigest()
            rc, out, raw = run(old_tool, lib, "list")
            check(rc_b == 0 and status_of(out, CUSTOM) == "incompatible",
                  f"1.1.0 list: the schema-3 preset is incompatible ({status_of(out, CUSTOM) or raw[:200]})")
            check(status_of(out, MAX) == "ok", "1.1.0 list: the untouched schema-2 preset is still ok")
            rc_show, _, _ = run(old_tool, lib, "show", CUSTOM)
            rc_show2, shown2, _ = run(old_tool, lib, "show", MAX)
            check(rc_show != 0, "1.1.0 show: a schema-3 preset is not loaded")
            check(rc_show2 == 0 and all(shown2["parameters"].get(k) == v for k, v in fixtures[MAX]["parameters"].items()),
                  "1.1.0 show: the schema-2 preset loads with its values")
            rc_vb, _, _ = run(old_tool, lib, "verify-backup", backup3)
            old_restore = os.path.join(tmp, "old-restore")
            rc_r, _, _ = run(old_tool, old_restore, "restore", backup3, "--yes")
            loaded = False
            if os.path.exists(os.path.join(old_restore, CUSTOM + ".json")):
                _, l2, _ = run(old_tool, old_restore, "list")
                loaded = status_of(l2, CUSTOM) in ("ok", "upgraded")
            check(not loaded, f"1.1.0 never loads a schema-3 preset from a 1.2 backup (verify-backup rc {rc_vb}, "
                              f"restore rc {rc_r})")
            with open(backup3, "rb") as fh:
                same_backup = hashlib.sha256(fh.read()).hexdigest() == backup_hash
            check(digest(lib) == frozen and same_backup,
                  "1.1.0 leaves every file and the 1.2 backup byte-identical (rollback keeps presets)")
        else:
            print("(no ciayn-presets 1.1.0 given: rollback checks skipped)")

    if FAILURES:
        print(f"\n{len(FAILURES)} v1.1 compatibility test(s) failed.")
        return 1
    print("\nAll v1.1 compatibility tests passed.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
