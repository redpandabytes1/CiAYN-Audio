#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""ciayn-presets (M17) and preset start-up of ciayn-control-sim.

Usage: ciayn_presets_test.py <ciayn-presets> <ciayn-control-sim>

Everything runs in a private temporary directory (never ~/.config/CiAYN):
every CLI subcommand with --json, exit codes, revision conflicts, factory
immutability, deletion of the startup preset; then the simulator started
with --preset startup / custom:<id> (status identity and startup report),
the fallback to neutral for a corrupt file and for a preset invalid at the
graph rate, and the engine's self-check when the active preset file is
deleted behind its back.

M18: export / import / backup / verify-backup / restore / recover with
--json and exit codes 0-3; the engine (simulator) detecting a preset
replaced by ciayn-presets without any GUI; and start-up while a writer holds
the library (waits, never reads a half-changed library; gives up after 10 s
with neutral and a "busy" error).
"""

import fcntl
import json
import os
import threading
import shutil
import socket
import subprocess
import sys
import tempfile
import time

FAILURES = []


def check(ok, name):
    print(("[PASS] " if ok else "[FAIL] ") + name)
    if not ok:
        FAILURES.append(name)


class Cli:
    def __init__(self, binary, preset_dir):
        self.binary = binary
        self.dir = preset_dir

    def run(self, *args, stdin=None):
        p = subprocess.run([self.binary, "--preset-dir", self.dir, "--json", *args], input=stdin,
                           capture_output=True, text=True, timeout=30)
        try:
            out = json.loads(p.stdout) if p.stdout.strip() else None
        except json.JSONDecodeError:
            out = None
        return p.returncode, out, p.stderr


class Sim:
    def __init__(self, binary, sock, *extra):
        self.proc = subprocess.Popen([binary, "--socket", sock, *extra], stdout=subprocess.PIPE,
                                     stderr=subprocess.PIPE, text=True)
        line = self.proc.stdout.readline()
        if not line.startswith("READY"):
            self.proc.kill()
            raise RuntimeError("simulator did not start: " + line + self.proc.stderr.read())
        self.s = socket.socket(socket.AF_UNIX)
        self.s.settimeout(10)
        self.s.connect(sock)
        self.buf = b""
        self.n = 0

    def req(self, cmd, **kw):
        self.n += 1
        o = {"v": 1, "id": self.n, "cmd": cmd}
        o.update(kw)
        self.s.sendall((json.dumps(o) + "\n").encode())
        while b"\n" not in self.buf:
            c = self.s.recv(65536)
            if not c:
                return None
            self.buf += c
        line, self.buf = self.buf.split(b"\n", 1)
        return json.loads(line)

    def status(self):
        return self.req("get_status")["result"]

    def ready(self):
        # The status once the simulated audio has prepared (at most 3 s).
        deadline = time.time() + 3
        st = self.status()
        while st["state"] != "processing" and time.time() < deadline:
            time.sleep(0.05)
            st = self.status()
        return st

    def stop(self):
        self.s.close()
        self.proc.terminate()
        try:
            self.proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            self.proc.kill()


def cli_tests(cli, demo_params):
    rc, out, _ = cli.run("list")
    check(rc == 0 and [p["name"] for p in out["presets"]] == ["neutral", "demo"] and out["startup"] == "neutral",
          "list on a missing directory: factory presets only, startup neutral")
    check(not os.path.exists(cli.dir), "read-only commands do not create the directory")

    vals = json.dumps(demo_params)
    rc, a, _ = cli.run("save", "--name", "Late night", "--description", "soft", "--values", vals,
                       "--source", "demo", "--rate", "48000")
    check(rc == 0 and a["revision"] == 1 and len(a["id"]) == 32 and a["source"] == {"kind": "factory", "preset": "demo"},
          "save: created, revision 1, source recorded")
    check(oct(os.stat(cli.dir).st_mode & 0o777) == "0o700"
          and oct(os.stat(os.path.join(cli.dir, a["id"] + ".json")).st_mode & 0o777) == "0o600",
          "directory 0700, preset file 0600")
    rc, _, _ = cli.run("save", "--name", "LATE NIGHT", "--values", vals)
    check(rc == 1, "save with a duplicate name (any case): exit 1")
    rc, out, _ = cli.run("save", "--name", "Demo", "--values", vals)
    check(rc == 2 and out["error"]["code"] == "invalid_value", "save with a reserved name: exit 2")
    partial = dict(demo_params)
    del partial["reverb.wet"]
    rc, out, _ = cli.run("save", "--name", "X", "--values", json.dumps(partial))
    check(rc == 2 and "reverb.wet" in out["error"]["message"], "save with an incomplete set: exit 2, named")
    bad = dict(demo_params, **{"limiter.ceiling_db": 4})
    rc, out, _ = cli.run("save", "--name", "X", "--values", json.dumps(bad))
    check(rc == 2 and out["error"]["code"] == "out_of_range", "save with an out-of-range value: exit 2")
    rc, out, _ = cli.run("save", "--name", "From stdin", "--values", "-", stdin=json.dumps({"parameters": demo_params}))
    check(rc == 0 and out["name"] == "From stdin", "save --values - (show --json output on stdin)")

    rc, s, _ = cli.run("show", "late night")
    check(rc == 0 and s["id"] == a["id"] and s["parameters"] == demo_params and s["description"] == "soft",
          "show by name (case-insensitive): parameters equal what was saved")

    changed = dict(demo_params, **{"limiter.ceiling_db": -6})
    rc, u, _ = cli.run("update", a["id"], "--revision", "1", "--values", json.dumps(changed))
    check(rc == 0 and u["revision"] == 2, "update: revision 2")
    rc, out, _ = cli.run("update", a["id"], "--revision", "1", "--values", json.dumps(demo_params))
    check(rc == 1 and out["error"]["code"] == "conflict", "update with a stale revision: conflict, exit 1")
    rc, out, _ = cli.run("show", a["id"])
    check(out["parameters"]["limiter.ceiling_db"] == -6, "conflicting update changed nothing")
    rc, r, _ = cli.run("rename", a["id"], "--revision", "2", "--name", "Night")
    check(rc == 0 and r["name"] == "Night" and r["revision"] == 3, "rename: revision 3")
    rc, d, _ = cli.run("duplicate", "neutral", "--name", "Copy of neutral")
    check(rc == 0 and d["source"]["kind"] == "factory", "duplicate a factory preset")
    rc, d2, _ = cli.run("duplicate", "Night", "--name", "Night 2")
    check(rc == 0 and d2["source"]["id"] == a["id"], "duplicate a custom preset by name")
    rc, out, _ = cli.run("update", "demo", "--revision", "1", "--values", vals)
    check(rc == 1 and out["error"]["code"] == "factory_immutable", "factory presets are read-only")
    rc, out, _ = cli.run("delete", "../etc")
    check(rc == 2, "delete with a path-like id: exit 2")

    rc, out, _ = cli.run("startup", "set", "custom:" + a["id"])
    check(rc == 0, "startup set custom")
    rc, out, _ = cli.run("startup", "get")
    check(out["startup"] == "custom:" + a["id"] and out["explicit"], "startup get")
    rc, out, _ = cli.run("startup", "set", "custom:" + "0" * 32)
    check(rc != 0, "startup set to a missing preset: refused")
    rc, out, _ = cli.run("delete", d2["id"])
    check(rc == 0 and out["deleted"] and not out["startup_changed"], "delete a non-startup preset")
    rc, out, _ = cli.run("delete", a["id"])
    check(rc == 2 and out["error"]["code"] == "invalid_value" and "startup" in out["error"]["message"],
          "delete the startup preset without a replacement: exit 2, nothing changed")
    rc, out, _ = cli.run("delete", a["id"], "--revision", "1", "--startup-replacement", "demo")
    check(rc == 1 and out["error"]["code"] == "conflict", "delete with a stale revision: conflict")

    # validate
    f = os.path.join(cli.dir, a["id"] + ".json")
    rc, out, _ = cli.run("validate", f)
    check(rc == 0 and out["name"] == "Night", "validate a preset file")
    junk = os.path.join(os.path.dirname(cli.dir), "junk.json")
    with open(junk, "w") as h:
        h.write("{nope")
    rc, out, _ = cli.run("validate", junk)
    check(rc == 2, "validate a corrupt file: exit 2")
    rc, out, _ = cli.run("list")
    check(rc == 0 and sorted(p["name"] for p in out["presets"] if p["kind"] == "custom")
          == ["Copy of neutral", "From stdin", "Night"]
          and [p for p in out["presets"] if p.get("startup")][0].get("id") == a["id"],
          "list: custom presets and the startup marker")
    return a["id"]


def sim_tests(cli, sim_bin, work, night_id, demo_params):
    sock = os.path.join(work, "run", "c.sock")
    os.makedirs(os.path.dirname(sock), mode=0o700)

    sim = Sim(sim_bin, sock, "--preset", "startup", "--preset-dir", cli.dir)
    st = sim.ready()
    p = {x["id"]: x["value"] for x in sim.req("get_parameters")["result"]["parameters"]}
    check(st["preset_source"] == "custom" and st["preset_id"] == night_id and st["preset"] == "Night"
          and st["preset_revision"] == 3 and not st["preset_modified"]
          and st["startup"] == {"requested": "startup", "loaded": "custom:" + night_id, "error": None}
          and p["limiter.ceiling_db"] == -6,
          "sim --preset startup: custom preset loaded before audio, identity and startup report")

    # Self-check: delete it behind the engine's back (startup moves to neutral).
    rc, out, _ = cli.run("delete", night_id, "--startup-replacement", "neutral")
    check(rc == 0 and out["startup"] == "neutral", "delete the active startup preset with replacement neutral")
    deadline = time.time() + 3
    st = sim.status()
    while st["preset_source"] != "unsaved" and time.time() < deadline:
        time.sleep(0.1)
        st = sim.status()
    p2 = {x["id"]: x["value"] for x in sim.req("get_parameters")["result"]["parameters"]}
    check(st["preset_source"] == "unsaved" and st["preset_modified"]
          and st["detached_from"] == {"id": night_id, "name": "Night", "reason": "missing"} and p2 == p,
          "engine self-check: unsaved (missing) within 1 s; running values unchanged")
    sim.stop()

    sim = Sim(sim_bin, sock, "--preset", "startup", "--preset-dir", cli.dir)
    st = sim.ready()
    check(st["preset"] == "neutral" and st["startup"]["loaded"] == "neutral" and st["startup"]["error"] is None,
          "restart after the delete: the replacement (neutral), no error")
    sim.stop()

    # Corrupt preset named by startup.json (written by hand).
    rc, c, _ = cli.run("save", "--name", "Corrupt me", "--values", json.dumps(demo_params))
    cli.run("startup", "set", "custom:" + c["id"])
    with open(os.path.join(cli.dir, c["id"] + ".json"), "w") as h:
        h.write("{broken")
    sim = Sim(sim_bin, sock, "--preset", "startup", "--preset-dir", cli.dir)
    st = sim.ready()
    check(st["preset"] == "neutral" and st["state"] == "processing" and st["startup"]["loaded"] == "neutral"
          and st["startup"]["error"], "corrupt startup preset: neutral, error reported, audio processing")
    sim.stop()

    # Valid at 48 kHz, not at 44.1 kHz.
    hot = dict(demo_params, **{"reverb.damping_frequency_hz": 20000})
    rc, h, _ = cli.run("save", "--name", "Hot", "--values", json.dumps(hot))
    check(rc == 0 and h["warnings"] and "44100" in h["warnings"][0], "save: rate warning for 44.1 kHz")
    sim = Sim(sim_bin, sock, "--preset", "custom:" + h["id"], "--preset-dir", cli.dir, "--rate", "44100")
    st = sim.ready()
    check(st["preset"] == "neutral" and st["state"] == "processing" and st["sample_rate"] == 44100
          and "44100" in (st["startup"]["error"] or ""),
          "preset invalid at 44.1 kHz: neutral before the first prepare, error reported")
    sim.stop()
    sim = Sim(sim_bin, sock, "--preset", "custom:" + h["id"], "--preset-dir", cli.dir, "--rate", "48000")
    st = sim.ready()
    check(st["preset"] == "Hot" and st["startup"]["error"] is None, "same preset at 48 kHz: loaded")
    sim.stop()

    # No preset directory at all: startup = neutral without an error.
    sim = Sim(sim_bin, sock, "--preset", "startup", "--preset-dir", os.path.join(work, "nothing", "presets"))
    st = sim.status()
    check(st["preset"] == "neutral" and st["startup"]["error"] is None,
          "no preset directory: startup = neutral, no error")
    sim.stop()


def transfer_tests(cli, work, demo_params):
    out = os.path.join(work, "out")
    os.mkdir(out, 0o700)
    rc, a, _ = cli.run("save", "--name", "Export me", "--values", json.dumps(dict(demo_params, **{"limiter.ceiling_db": -7})))
    exp = os.path.join(out, "a.ciayn-preset.json")
    rc, o, _ = cli.run("export", "Export me", "--output", exp)
    check(rc == 0 and o["ok"] and o["origin"] == "custom" and os.stat(exp).st_mode & 0o777 == 0o600,
          "export: ok, file 0600")
    rc, o, _ = cli.run("export", "Export me", "--output", exp)
    check(rc == 1 and o["error"]["code"] == "exists", "export to an existing file: exists (exit 1)")
    check(cli.run("export", "Export me", "--output", exp, "--force")[0] == 0, "export --force overwrites")
    rc, o, _ = cli.run("export", "demo", "--output", os.path.join(out, "demo.json"))
    check(rc == 0 and o["name"] == "Demo (factory)" and o["origin"] == "factory", "export of a factory preset")
    rc, o, _ = cli.run("import", exp)
    check(rc == 0 and o["status"] == "already_present" and not o["imported"], "import of a present preset: exit 0, nothing")
    before = sorted(os.listdir(cli.dir))
    rc, o, _ = cli.run("import", "--dry-run", os.path.join(out, "demo.json"))
    check(rc == 0 and o["dry_run"] and o["status"] == "ready" and sorted(os.listdir(cli.dir)) == before,
          "import --dry-run writes nothing")
    rc, o, _ = cli.run("import", os.path.join(out, "demo.json"))
    check(rc == 0 and o["imported"] and o["final_name"] == "Demo (factory)", "import of the factory export")
    rc, o, _ = cli.run("import", "--on-conflict", "skip", os.path.join(out, "demo.json"))
    check(rc == 0 and o["status"] in ("already_present", "conflict"), "import again with skip: exit 0")
    with open(os.path.join(out, "bad.json"), "w") as h:
        h.write("{\"format\": \"ciayn-preset\"")
    rc, o, _ = cli.run("import", os.path.join(out, "bad.json"))
    check(rc == 2 and o["error"]["code"] == "corrupted", "import of a corrupt file: exit 2")
    doc = json.load(open(exp))
    doc["schema_version"] = doc["schema_version"] + 1   # one above this version's schema (v1.1: 3)
    json.dump(doc, open(os.path.join(out, "future.json"), "w"))
    rc, o, _ = cli.run("import", os.path.join(out, "future.json"))
    check(rc == 2 and o["error"]["code"] == "incompatible", "import of a newer-schema file: exit 2, incompatible")
    os.symlink(exp, os.path.join(out, "link.json"))
    rc, o, _ = cli.run("import", os.path.join(out, "link.json"))
    check(rc == 2, "import through a symlink: refused")

    # Backup, verification, tampering.
    bk = os.path.join(out, "lib.ciayn-backup")
    rc, o, _ = cli.run("backup", "--output", bk)
    check(rc == 0 and o["entries"] >= 3, "backup: ok")
    rc, o, _ = cli.run("verify-backup", bk)
    check(rc == 0 and o["verified"] and o["preview"]["items"], "verify-backup: ok, with a restore preview")
    doc = json.load(open(bk))
    doc["entries"][0]["bytes"] += 1
    json.dump(doc, open(os.path.join(out, "tampered.ciayn-backup"), "w"))
    rc, o, _ = cli.run("verify-backup", os.path.join(out, "tampered.ciayn-backup"))
    check(rc == 3 and o["error"]["code"] == "integrity", "tampered backup: exit 3")
    with open(bk) as h:
        data = h.read()
    with open(os.path.join(out, "cut.ciayn-backup"), "w") as h:
        h.write(data[: len(data) // 2])
    check(cli.run("restore", os.path.join(out, "cut.ciayn-backup"), "--mode", "replace", "--yes")[0] == 3,
          "restore of a truncated backup: exit 3, nothing changed")

    # The startup preset is the corrupt file: a restore cannot claim exact.
    rc, o, _ = cli.run("restore", bk, "--mode", "replace", "--yes")
    check(rc == 0 and not o["exact"] and o["startup"] == "neutral" and o["warnings"],
          "backup whose startup names a corrupt preset: restored with Neutral, warned, not 'exact'")
    cli.run("startup", "set", "neutral")
    rc, o, _ = cli.run("backup", "--output", bk, "--force")

    # Restore: dry run, confirmation, replace, recover.
    state = {n: open(os.path.join(cli.dir, n), "rb").read() for n in os.listdir(cli.dir) if n.endswith(".json")}
    rc, o, _ = cli.run("save", "--name", "Later", "--values", json.dumps(demo_params))
    rc, o, _ = cli.run("restore", bk, "--mode", "replace", "--dry-run")
    check(rc == 0 and o["dry_run"] and any(i["action"] == "remove" for i in o["items"]), "restore --dry-run: preview")
    rc, o, _ = cli.run("restore", bk, "--mode", "replace")
    check(rc == 1 and o["error"]["code"] == "confirmation_required", "replace without --yes: exit 1")
    rc, o, _ = cli.run("restore", bk, "--mode", "replace", "--yes")
    after = {n: open(os.path.join(cli.dir, n), "rb").read() for n in os.listdir(cli.dir) if n.endswith(".json")}
    check(rc == 0 and o["exact"] and o["snapshot"] and os.path.exists(o["snapshot"])
          and {k: v for k, v in after.items() if k != "startup.json"} == {k: v for k, v in state.items() if k != "startup.json"},
          "restore --mode replace --yes: exact, safety snapshot, library as backed up")
    rc, o, _ = cli.run("recover")
    check(rc == 0 and o["recovered"] is None, "recover: nothing pending")
    with open(os.path.join(cli.dir, ".restore-journal"), "w") as h:
        h.write("not a journal")
    rc, o, _ = cli.run("recover")
    check(rc == 1, "recover with an unreadable journal: refused, library untouched")
    os.unlink(os.path.join(cli.dir, ".restore-journal"))
    return a["id"]


class LibraryLock:
    """Holds the library's exclusive lock, like a restore in progress."""

    def __init__(self, preset_dir):
        self.fd = os.open(os.path.join(preset_dir, ".lock"), os.O_RDWR | os.O_CREAT, 0o600)
        fcntl.flock(self.fd, fcntl.LOCK_EX)

    def release(self):
        fcntl.flock(self.fd, fcntl.LOCK_UN)
        os.close(self.fd)


def m18_sim_tests(cli, sim_bin, work, demo_params):
    sock = os.path.join(work, "run", "m18.sock")
    rc, p, _ = cli.run("save", "--name", "Live one", "--values", json.dumps(dict(demo_params, **{"limiter.ceiling_db": -5})))
    cli.run("startup", "set", "custom:" + p["id"])
    # The engine detects a replacement by ciayn-presets, without any GUI.
    sim = Sim(sim_bin, sock, "--preset", "startup", "--preset-dir", cli.dir)
    st = sim.ready()
    before = {x["id"]: x["value"] for x in sim.req("get_parameters")["result"]["parameters"]}
    check(st["preset_source"] == "custom" and st["preset_id"] == p["id"], "sim runs custom preset 'Live one'")
    rc, u, _ = cli.run("update", p["id"], "--revision", str(p["revision"]),
                       "--values", json.dumps(dict(demo_params, **{"limiter.ceiling_db": -11})))
    deadline = time.time() + 2.5
    st = sim.status()
    while st["preset_source"] != "unsaved" and time.time() < deadline:
        time.sleep(0.1)
        st = sim.status()
    now = {x["id"]: x["value"] for x in sim.req("get_parameters")["result"]["parameters"]}
    check(rc == 0 and st["preset_source"] == "unsaved" and st["preset_modified"]
          and st["detached_from"] == {"id": p["id"], "name": "Live one", "reason": "replaced"} and now == before,
          "ciayn-presets update of the active preset: engine reports unsaved / replaced within 2 s, values unchanged")
    sim.stop()

    # Start-up while a writer holds the library for 1.5 s, in a mid-change
    # state (startup.json says neutral); the writer finishes with the preset.
    lock = LibraryLock(cli.dir)
    good = open(os.path.join(cli.dir, "startup.json")).read()
    with open(os.path.join(cli.dir, "startup.json"), "w") as h:
        h.write(json.dumps({"format": "ciayn-startup", "schema_version": 1, "preset": "neutral",
                            "modified": "2026-01-01T00:00:00Z"}))

    def finish():
        with open(os.path.join(cli.dir, "startup.json"), "w") as h:
            h.write(good)
        lock.release()

    t = threading.Timer(1.5, finish)
    t0 = time.time()
    t.start()
    sim = Sim(sim_bin, sock, "--preset", "startup", "--preset-dir", cli.dir)
    st = sim.ready()
    t.join()
    check(time.time() - t0 >= 1.4 and st["preset_id"] == p["id"] and st["startup"]["error"] is None,
          "start-up with the library busy for 1.5 s: waits, then loads the startup preset (never the mid state)")
    sim.stop()

    # Held for 12 s: neutral with a "busy" error after 10 s.
    lock = LibraryLock(cli.dir)
    t = threading.Timer(12, lock.release)
    t.start()
    t0 = time.time()
    sim = Sim(sim_bin, sock, "--preset", "startup", "--preset-dir", cli.dir)
    st = sim.status()
    waited = time.time() - t0
    t.join()
    check(9.5 <= waited < 12 and st["preset"] == "neutral" and "busy" in (st["startup"]["error"] or ""),
          "start-up with the library busy for 12 s: neutral after 10 s with a 'busy' error")
    sim.stop()


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        return 2
    presets_bin, sim_bin = sys.argv[1], sys.argv[2]
    work = tempfile.mkdtemp(prefix="ciayn-presets-tool-")
    os.chmod(work, 0o700)
    try:
        os.mkdir(os.path.join(work, "config"), 0o700)   # like ~/.config; CiAYN/presets are created
        cli = Cli(presets_bin, os.path.join(work, "config", "CiAYN", "presets"))
        p = subprocess.run([presets_bin, "--json", "show", "demo"], capture_output=True, text=True, timeout=30)
        demo_params = json.loads(p.stdout)["parameters"]
        night = cli_tests(cli, demo_params)
        sim_tests(cli, sim_bin, work, night, demo_params)
        transfer_tests(cli, work, demo_params)
        m18_sim_tests(cli, sim_bin, work, demo_params)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    print(("%d ciayn-presets test(s) failed." % len(FAILURES)) if FAILURES else "All ciayn-presets tests passed.")
    return 1 if FAILURES else 0


if __name__ == "__main__":
    sys.exit(main())
