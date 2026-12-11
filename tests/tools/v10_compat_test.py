#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Preset compatibility (v1.1 and later) with real CiAYN 1.0.0 files.

The fixtures in tests/fixtures/v1.0 were written by ciayn-presets 1.0.0
(schema 1): a custom preset, startup.json, an export and a backup.

Checked with this version's ciayn-presets:
  * the v1.0 preset loads as "upgraded": every v1.0 value is kept and the
    v1.1 parameters get their sound-preserving defaults (switches on);
  * reading never rewrites the file (list, show, validate leave it
    byte-identical, also the startup selection);
  * the v1.0 export imports (migration) and the v1.0 backup verifies and
    restores (dry run and real) into a fresh library;
  * an explicit save writes the current schema (3 since 1.2).

With a second argument (a ciayn-presets 1.0.0 binary), the rollback case:
  * 1.0 lists a library of the current schema as incompatible, never
    loads it, and leaves every file byte-identical; such a backup is refused
    the same way.

Usage: v10_compat_test.py CIAYN_PRESETS [CIAYN_PRESETS_1_0_0]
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
FIX = os.path.join(HERE, "..", "fixtures", "v1.0")
PID = "8cf7c9541f5185898a48c2aecb61ab17"
SCHEMA = 3   # the preset schema this version writes (2 in 1.1, 3 since 1.2)
SWITCHES = ["equalizer.enabled", "clarity.enabled", "surround.enabled", "reverb.enabled", "limiter.enabled"]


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
    h = {}
    for root, _, files in os.walk(d):
        for f in files:
            path = os.path.join(root, f)
            with open(path, "rb") as fh:
                h[os.path.relpath(path, d)] = hashlib.sha256(fh.read()).hexdigest()
    return h


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    tool = sys.argv[1]
    old_tool = sys.argv[2] if len(sys.argv) > 2 and sys.argv[2] else None
    fixture = json.load(open(os.path.join(FIX, "library", PID + ".json")))
    v10_values = fixture["parameters"]
    check(fixture["schema_version"] == 1 and fixture["created_with"]["version"] == "1.0.0",
          "fixture: written by ciayn-presets 1.0.0, schema 1")

    with tempfile.TemporaryDirectory() as tmp:
        lib = os.path.join(tmp, "presets")
        shutil.copytree(os.path.join(FIX, "library"), lib)
        os.chmod(lib, 0o700)   # the store refuses a directory other users can read
        before = digest(lib)

        rc, out, raw = run(tool, lib, "list")
        rows = out.get("presets", []) if isinstance(out, dict) else []
        row = next((r for r in rows if r.get("id") == PID), None)
        check(rc == 0 and row is not None and row.get("status") == "upgraded",
              f"list: the v1.0 preset is listed as upgraded ({row.get('status') if row else raw[:200]})")

        rc, out, raw = run(tool, lib, "show", PID)
        params = out.get("parameters", {}) if isinstance(out, dict) else {}
        kept = all(params.get(k) == v for k, v in v10_values.items())
        check(rc == 0 and kept, "show: every v1.0 value kept exactly")
        check(all(params.get(s) is True for s in SWITCHES),
              "show: the v1.1 switches get their defaults (all on: the preset sounds as in 1.0)")
        check(out is not None and out.get("upgraded") is True and out.get("status") == "upgraded",
              "show: reported as upgraded")

        rc, _, _ = run(tool, lib, "validate", os.path.join(lib, PID + ".json"))
        rc2, out2, _ = run(tool, lib, "startup", "get")
        check(rc == 0 and rc2 == 0, "validate and startup get succeed on the v1.0 library")
        after = digest(lib)
        changed = sorted(k for k in set(before) | set(after) if before.get(k) != after.get(k))
        changed_json = [k for k in changed if k.endswith(".json")]
        check(not changed_json, f"reading (list, show, validate, startup) never rewrites a v1.0 file (changed: {changed})")

        # Export / import (migration) and backup / restore into fresh libraries.
        fresh = os.path.join(tmp, "fresh")
        rc, out, raw = run(tool, fresh, "import", os.path.join(FIX, "v10-export.json"))
        check(rc == 0, f"import of the v1.0 export succeeds ({raw.strip()[:160]})")
        rc, out, _ = run(tool, fresh, "list")
        imported = [r for r in (out or {}).get("presets", []) if r.get("name", "").startswith("V10 Custom")]
        ok = False
        if imported:
            rc, shown, _ = run(tool, fresh, "show", imported[0]["id"])
            ok = rc == 0 and all(shown["parameters"].get(k) == v for k, v in v10_values.items()) \
                and all(shown["parameters"].get(s) is True for s in SWITCHES)
            with open(os.path.join(fresh, imported[0]["id"] + ".json")) as fh:
                stored = json.load(fh)
            ok = ok and stored["schema_version"] == SCHEMA
        check(ok, f"imported v1.0 export: values kept, switches on, stored as schema {SCHEMA}")

        rc, _, raw = run(tool, fresh, "verify-backup", os.path.join(FIX, "v10-backup.json"))
        check(rc == 0, f"verify-backup of the v1.0 backup ({raw.strip()[:160]})")
        restored = os.path.join(tmp, "restored")
        rc_dry, _, _ = run(tool, restored, "restore", os.path.join(FIX, "v10-backup.json"), "--dry-run")
        rc, _, raw = run(tool, restored, "restore", os.path.join(FIX, "v10-backup.json"), "--yes")
        rc_show, shown, _ = run(tool, restored, "show", PID)
        check(rc_dry == 0 and rc == 0 and rc_show == 0
              and all(shown["parameters"].get(k) == v for k, v in v10_values.items()),
              f"restore of the v1.0 backup (dry run, then real): values kept ({raw.strip()[:120]})")

        # An explicit update writes the current schema.
        vals = dict(params)
        vals["limiter.ceiling_db"] = -2.0
        vals["reverb.enabled"] = False
        rc, out, raw = run(tool, lib, "update", PID, "--revision", "1", "--values", json.dumps(vals))
        with open(os.path.join(lib, PID + ".json")) as fh:
            saved = json.load(fh)
        check(rc == 0 and saved["schema_version"] == SCHEMA and saved["parameters"]["reverb.enabled"] is False
              and saved["parameters"]["limiter.ceiling_db"] == -2.0,
              f"explicit update: written as schema {SCHEMA} with the switch ({raw.strip()[:120]})")

        if old_tool:
            # Rollback: CiAYN 1.0.0 against a library and backup of the current schema.
            backup2 = os.path.join(tmp, "v11-backup.json")
            rc_b, _, _ = run(tool, lib, "backup", "--output", backup2)
            frozen = digest(lib)
            with open(backup2, "rb") as fh:
                backup_hash = hashlib.sha256(fh.read()).hexdigest()
            rc, out, raw = run(old_tool, lib, "list")
            rows = (out or {}).get("presets", [])
            row = next((r for r in rows if r.get("id") == PID), None)
            check(rc_b == 0 and row is not None and row.get("status") == "incompatible",
                  f"1.0.0 list: the schema-{SCHEMA} preset is incompatible ({row.get('status') if row else raw[:200]})")
            rc_show, _, _ = run(old_tool, lib, "show", PID)
            rc_vb, _, _ = run(old_tool, lib, "verify-backup", backup2)
            rc_r, _, _ = run(old_tool, os.path.join(tmp, "old-restore"), "restore", backup2, "--yes")
            check(rc_show != 0, "1.0.0 show: a newer-schema preset is not loaded")
            old_restored = os.path.join(tmp, "old-restore", PID + ".json")
            loaded_by_old = False
            if rc_r == 0 and os.path.exists(old_restored):
                rc_l, lst, _ = run(old_tool, os.path.join(tmp, "old-restore"), "list")
                r2 = next((r for r in (lst or {}).get("presets", []) if r.get("id") == PID), None)
                loaded_by_old = r2 is not None and r2.get("status") in ("ok", "upgraded")
            check(not loaded_by_old,
                  f"1.0.0 never loads a preset from a newer-schema backup (verify-backup rc {rc_vb}, restore rc {rc_r})")
            with open(backup2, "rb") as fh:
                same_backup = hashlib.sha256(fh.read()).hexdigest() == backup_hash
            check(digest(lib) == frozen and same_backup,
                  "1.0.0 leaves every newer-schema file and the backup byte-identical (rollback keeps presets)")
        else:
            print("(no ciayn-presets 1.0.0 given: rollback checks skipped)")

    if FAILURES:
        print(f"\n{len(FAILURES)} v1.0 compatibility test(s) failed.")
        return 1
    print("\nAll v1.0 compatibility tests passed.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
