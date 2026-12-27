#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""ciayn-ctl and protocol v1 against ciayn-control-sim (no PipeWire).

Usage: ciayn_ctl_test.py <ciayn-control-sim> <tools/ciayn-ctl>

Covers every command, the error codes, pending/get_ticket, superseded and
rejected tickets, concurrent clients, path rules (exit 2/3), the 9-client
limit, oversized lines and clean shutdown (socket removed, lock kept).
"""

import json
import os
import shutil
import socket
import stat
import subprocess
import sys
import tempfile
import threading
import time

FAILURES = []


def check(ok, name):
    print(("[PASS] " if ok else "[FAIL] ") + name)
    if not ok:
        FAILURES.append(name)


class Sim:
    def __init__(self, binary, sock, *extra):
        self.sock = sock
        self.proc = subprocess.Popen([binary, "--socket", sock, *extra], stdout=subprocess.PIPE,
                                     stderr=subprocess.PIPE, text=True)
        line = self.proc.stdout.readline()
        if not line.startswith("READY"):
            self.proc.kill()
            raise RuntimeError("simulator did not start: " + line + self.proc.stderr.read())

    def stop(self):
        self.proc.terminate()
        try:
            return self.proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            return -1


class Conn:
    def __init__(self, path):
        self.s = socket.socket(socket.AF_UNIX)
        self.s.settimeout(10)
        self.s.connect(path)
        self.buf = b""
        self.n = 0

    def line(self):
        while b"\n" not in self.buf:
            c = self.s.recv(65536)
            if not c:
                return None
            self.buf += c
        l, self.buf = self.buf.split(b"\n", 1)
        return json.loads(l)

    def req(self, cmd, **kw):
        self.n += 1
        o = {"v": 1, "id": self.n, "cmd": cmd}
        o.update(kw)
        self.s.sendall((json.dumps(o) + "\n").encode())
        return self.line()

    def raw(self, text):
        self.s.sendall(text.encode())
        return self.line()

    def close(self):
        self.s.close()


def ctl(tool, sock, *args):
    r = subprocess.run([sys.executable, "-I", tool, "--socket", sock, *args], capture_output=True,
                       text=True, timeout=30)
    return r.returncode, r.stdout, r.stderr


def wait_terminal(c, ticket, timeout=5.0):
    end = time.monotonic() + timeout
    while True:
        t = c.req("get_ticket", ticket=ticket)["result"]
        if t["state"] != "pending" or time.monotonic() > end:
            return t
        time.sleep(0.02)


def protocol_tests(sim_bin, tool, d):
    sock = os.path.join(d, "control.sock")
    sim = Sim(sim_bin, sock)
    try:
        st = os.stat(sock)
        lock = os.stat(sock + ".lock")
        check(stat.S_ISSOCK(st.st_mode) and stat.S_IMODE(st.st_mode) == 0o600
              and stat.S_IMODE(lock.st_mode) == 0o600,
              "socket and lock file are 0600")
        c = Conn(sock)

        h = c.req("hello")
        check(h["ok"] and h["v"] == 1 and h["id"] == 1 and h["result"]["protocol"] == 1
              and h["result"]["capabilities"]["eq_live"] is True,
              "hello: protocol 1, id echoed, eq_live")
        end = time.monotonic() + 5
        while c.req("get_status")["result"]["state"] != "processing" and time.monotonic() < end:
            time.sleep(0.02)
        s = c.req("get_status")["result"]
        check(s["state"] == "processing" and s["sample_rate"] == 48000 and s["latency_samples"] == 751,
              "get_status: processing at 48 kHz, latency 751")
        p = c.req("get_parameters")["result"]["parameters"]
        ids = [x["id"] for x in p]
        check(len(p) == 32 and "limiter.ceiling_db" in ids and "equalizer.bands" in ids
              and all(x["state"] == "applied" for x in p),
              "get_parameters: 32 parameters with value/state")
        cls = {x["id"]: x["class"] for x in p}
        check(cls["limiter.ceiling_db"] == "live_ramped" and cls["limiter.lookahead_ms"] == "reconfigure"
              and cls["reverb.room_size"] == "reconfigure" and cls["clarity.attack_ms"] == "live",
              "get_parameters: classes per the support matrix")

        r = c.req("set_parameters", changes=[{"param": "limiter.ceiling_db", "value": -3}])
        check(r["ok"] and r["result"]["state"] == "applied"
              and r["result"]["values"] == {"limiter.ceiling_db": -3},
              "set_parameters: applied within the response wait")

        # Errors.
        e = lambda r: r["error"]["code"] if not r["ok"] else "ok"
        check(e(c.req("set_parameters", changes=[{"param": "limiter.ceiling_db", "value": 3}])) == "out_of_range",
              "out_of_range (not clamped)")
        check(e(c.req("set_parameters", changes=[{"param": "nope.x", "value": 1}])) == "unknown_parameter",
              "unknown_parameter")
        check(e(c.req("set_parameters", changes=[{"param": "limiter.ceiling_db", "value": "x"}])) == "invalid_value",
              "invalid_value (wrong type)")
        check(e(c.req("set_parameters", changes=[{"param": "reverb.room_size", "value": 0.9}])) == "requires_reconfigure",
              "requires_reconfigure without allow_reconfigure")
        check(e(c.req("set_parameters", changes=[{"param": "equalizer.kaiser_beta", "value": 6},
                                                {"param": "limiter.ceiling_db", "value": -2}])) == "bad_request",
              "EQ mixed with another parameter: bad_request")
        check(e(c.req("set_parameters", changes=[])) == "bad_request", "empty changes: bad_request")
        check(e(c.req("set_parameters", changes=[{"param": "limiter.ceiling_db", "value": -2}], extra=1)) == "bad_request",
              "unknown member: bad_request")
        check(e(c.req("load_preset", preset="loud")) == "invalid_value", "unknown preset: invalid_value")
        check(e(c.req("bogus")) == "unknown_command", "unknown_command")
        r = c.raw('{"v":2,"id":"x","cmd":"hello"}\n')
        check(not r["ok"] and r["error"]["code"] == "unsupported_version" and r["id"] == "x",
              "unsupported_version (string id echoed)")
        r = c.raw('{"v":1,"id":7,"cmd":"hello"\n')
        check(not r["ok"] and r["error"]["code"] == "bad_request" and r["id"] is None,
              "malformed JSON: bad_request, connection stays usable")
        r = c.raw('[1,2]\n')
        check(not r["ok"] and r["error"]["code"] == "bad_request", "non-object request: bad_request")
        check(c.req("hello")["ok"], "connection still usable after errors")

        # Reconfigure with allow.
        r = c.req("set_parameters", changes=[{"param": "reverb.pre_delay_ms", "value": 25}], allow_reconfigure=True)
        t = r["result"] if r["result"]["state"] != "pending" else wait_terminal(c, r["result"]["ticket"])
        check(r["ok"] and t["state"] == "applied", "reconfigure with allow_reconfigure: applied")
        st = c.req("get_status")["result"]
        check(st["reconfigure"]["count"] == 1 and "last_ms" in st["reconfigure"],
              "get_status reports the reconfiguration and its duration")

        # Suspended: pending, then applied after resume; superseded scalar.
        c.req("sim_suspend")
        time.sleep(0.25)
        a = c.req("set_parameters", changes=[{"param": "limiter.ceiling_db", "value": -4}])["result"]
        b = c.req("set_parameters", changes=[{"param": "limiter.ceiling_db", "value": -6}])["result"]
        check(a["state"] == "pending" and b["state"] == "pending", "suspended graph: responses are pending")
        time.sleep(0.5)
        check(c.req("get_ticket", ticket=a["ticket"])["result"]["state"] == "pending"
              and c.req("get_status")["result"]["state"] == "suspended",
              "suspended: still pending, status 'suspended'")
        c.req("sim_resume")
        ta = wait_terminal(c, a["ticket"])
        tb = wait_terminal(c, b["ticket"])
        check(ta["state"] == "superseded" and ta["superseded_by"] == [b["ticket"]]
              and ta["params_superseded"] == ["limiter.ceiling_db"] and tb["state"] == "applied",
              "resume: earlier value superseded by the later ticket, later applied")
        rc, out, _ = ctl(tool, sock, "ticket", str(a["ticket"]))
        check(rc == 0 and "superseded by ticket" in out, "ciayn-ctl ticket describes a superseded ticket")

        # EQ live, then a design failure (rejected, rolled back).
        bands = [{"frequency_hz": 1000, "gain_db": 5, "bandwidth_octaves": 1}]
        r = c.req("set_parameters", changes=[{"param": "equalizer.bands", "value": bands}])["result"]
        t = r if r["state"] != "pending" else wait_terminal(c, r["ticket"])
        check(t["state"] == "applied", "EQ change applied")
        c.req("sim_fail_next_design", mode="bad_alloc")
        r = c.req("set_parameters", changes=[{"param": "equalizer.bands",
                                              "value": [{"frequency_hz": 300, "gain_db": -3, "bandwidth_octaves": 1}]}])
        t = r["result"] if r["result"]["state"] != "pending" else wait_terminal(c, r["result"]["ticket"])
        cur = [x for x in c.req("get_parameters")["result"]["parameters"] if x["id"] == "equalizer.bands"][0]
        check(t["state"] == "rejected" and t["error"]["code"] == "design_failed" and cur["value"] == bands,
              "design failure: rejected (design_failed), EQ rolled back to the previous design")

        # Reconfigure failure: rejected and rolled back.
        c.req("sim_fail_next_prepare", count=1)
        r = c.req("set_parameters", changes=[{"param": "reverb.pre_delay_ms", "value": 40}], allow_reconfigure=True)
        t = r["result"] if r["result"]["state"] != "pending" else wait_terminal(c, r["result"]["ticket"])
        cur = [x for x in c.req("get_parameters")["result"]["parameters"] if x["id"] == "reverb.pre_delay_ms"][0]
        check(r["ok"] and t["state"] == "rejected" and t["error"]["code"] == "reconfigure_failed"
              and cur["value"] == 25 and c.req("get_status")["result"]["state"] == "processing",
              "prepare failure: rejected (reconfigure_failed), previous value restored")

        # Presets.
        rc, out, err = ctl(tool, sock, "preset", "demo")
        check(rc == 1 and "requires_reconfigure" in err, "ciayn-ctl preset demo without --allow-reconfigure: exit 1")
        rc, out, _ = ctl(tool, sock, "preset", "demo", "--allow-reconfigure", "--wait")
        check(rc == 0 and "applied" in out, "ciayn-ctl preset demo --allow-reconfigure --wait: applied")
        rc, out, _ = ctl(tool, sock, "get", "surround.width")
        check(rc == 0 and out.strip() == "1.3", "ciayn-ctl get: demo surround.width 1.3")

        # ciayn-ctl front end.
        rc, out, _ = ctl(tool, sock, "set", "surround.width=1.1", "clarity.attack_ms=8", "--wait")
        check(rc == 0 and "applied" in out, "ciayn-ctl set (two parameters) --wait: applied")
        rc, out, _ = ctl(tool, sock, "set", "equalizer.bands=100:3:1,8000:-2:1.5", "--wait")
        check(rc == 0 and "applied" in out and "100 Hz +3 dB" in out, "ciayn-ctl set EQ short form: applied")
        rc, out, _ = ctl(tool, sock, "status")
        check(rc == 0 and "state:" in out and "latency:" in out, "ciayn-ctl status")
        rc, out, _ = ctl(tool, sock, "params")
        check(rc == 0 and "limiter.ceiling_db" in out and "reconfigure" in out, "ciayn-ctl params")
        rc, out, _ = ctl(tool, sock, "hello", "--json")
        check(rc == 0 and json.loads(out)["result"]["protocol"] == 1, "ciayn-ctl hello --json")
        rc, out, _ = ctl(tool, sock, "params")
        check(rc == 0 and "step 1, odd" in out and "< 0.45 x rate" in out and "combined gain <= 30 dB" in out,
              "ciayn-ctl params: structured constraints (step, parity, rate fraction, combined gain) shown")
        rc, out, _ = ctl(tool, sock, "status")
        check(rc == 0 and "(modified)" in out and "instance:" in out,
              "ciayn-ctl status: preset shown as modified after live changes; instance id shown")
        rc, _, err = ctl(tool, sock, "set", "limiter.ceiling_db=abc")
        check(rc == 2, "ciayn-ctl usage error: exit 2")
        rc, _, err = ctl(tool, sock, "set", "limiter.ceiling_db=5")
        check(rc == 1 and "out_of_range" in err, "ciayn-ctl refused request: exit 1")
        rc, out, _ = ctl(tool, sock, "raw", '{"cmd":"get_ticket","ticket":1}')
        check(rc == 0 and '"ticket": 1' in out, "ciayn-ctl raw")

        # Concurrent clients: per-client FIFO, all answered.
        results = {}

        def worker(k):
            cc = Conn(sock)
            ok = True
            for i in range(30):
                r = cc.req("set_parameters", changes=[{"param": "surround.width", "value": 1.0 + k * 0.01 + i * 0.001}])
                ok = ok and r is not None and r["ok"] and r["id"] == i + 1
            results[k] = ok
            cc.close()

        th = [threading.Thread(target=worker, args=(k,)) for k in range(6)]
        for x in th:
            x.start()
        for x in th:
            x.join()
        check(len(results) == 6 and all(results.values()), "6 concurrent clients x 30 sets: all answered in order")

        # Client limit: 8 clients (c + 7 more); the 9th is refused.
        # The workers' closes free their slots only when the server has seen
        # them; until then a new client is refused as busy. Admit each extra
        # client within a bounded deadline (same reason as the check below).
        def admitted(deadline):
            while True:
                x = Conn(sock)
                try:
                    r = x.req("hello")
                except (BrokenPipeError, ConnectionResetError):
                    r = None
                if r is not None and r.get("ok"):
                    return x
                x.close()
                if time.monotonic() > deadline:
                    return None
                time.sleep(0.05)

        admit_deadline = time.monotonic() + 5
        extra = [admitted(admit_deadline) for _ in range(7)]
        check(all(x is not None for x in extra), "8 clients admitted (c + 7 more)")
        extra = [x for x in extra if x is not None]
        ninth = Conn(sock)
        r = ninth.line()
        check(r is not None and not r["ok"] and r["error"]["code"] == "busy", "9th client: busy, closed")
        for x in extra:
            x.close()
        ninth.close()
        # The server frees a slot when it sees the peer's close; under load a
        # new connection can be dispatched before those closes (M20 P0: the
        # oversized-line check got 'busy'). Wait until a slot is free.
        deadline = time.monotonic() + 5
        while True:
            probe = Conn(sock)
            pr = probe.req("hello")
            probe.close()
            if (pr is not None and pr.get("ok")) or time.monotonic() > deadline:
                break
            time.sleep(0.05)
        check(pr is not None and pr.get("ok"), f"closed clients free their slots ({pr})")

        # Oversized line.
        big = Conn(sock)
        big.s.sendall(b'{"v":1,"cmd":"hello","pad":"' + b"x" * 20000 + b'"}\n')
        r = big.line()
        check(r is not None and r["error"]["code"] == "bad_request" and big.line() is None,
              f"oversized request line: bad_request, connection closed ({r})")
        big.close()

        # Shutdown with a pending request: answered with cancelled.
        c.req("sim_suspend")
        time.sleep(0.25)
        r = c.req("set_parameters", changes=[{"param": "limiter.ceiling_db", "value": -2}])["result"]
        check(r["state"] == "pending", "pending request before shutdown")
        c.close()
        ino = os.stat(sock + ".lock").st_ino
    finally:
        code = sim.stop()
    check(code == 0 and not os.path.exists(sock) and os.path.exists(sock + ".lock")
          and os.stat(sock + ".lock").st_ino == ino,
          "SIGTERM: exit 0, socket removed, lock file kept (same inode)")

    rc, _, err = ctl(tool, sock, "status")
    check(rc == 3 and "not running" in err, "ciayn-ctl with the engine stopped: exit 3, 'engine not running'")

    # Path rules and in-use.
    sim = Sim(sim_bin, sock)
    try:
        r = subprocess.run([sim_bin, "--socket", sock], capture_output=True, text=True, timeout=10)
        check(r.returncode == 3, "second instance on the same socket: exit 3 (in use)")
    finally:
        sim.stop()
    wide = os.path.join(d, "wide")
    os.mkdir(wide, 0o700)
    os.chmod(wide, 0o777)
    r = subprocess.run([sim_bin, "--socket", os.path.join(wide, "c.sock")], capture_output=True, text=True, timeout=10)
    check(r.returncode == 2 and not os.path.exists(os.path.join(wide, "c.sock")),
          "world-writable socket directory: exit 2, nothing created")
    r = subprocess.run([sim_bin, "--socket", os.path.join(d, "missing", "c.sock")], capture_output=True, text=True,
                       timeout=10)
    check(r.returncode == 2 and not os.path.exists(os.path.join(d, "missing")),
          "missing socket directory: exit 2, never created")
    link = os.path.join(d, "link")
    os.symlink(d, link)
    r = subprocess.run([sim_bin, "--socket", os.path.join(link, "c.sock")], capture_output=True, text=True, timeout=10)
    check(r.returncode == 2, "symlinked socket directory: exit 2")

    # Stale socket after SIGKILL is replaced.
    sim = Sim(sim_bin, sock)
    sim.proc.kill()
    sim.proc.wait()
    check(os.path.exists(sock), "SIGKILL leaves a stale socket")
    rc, _, err = ctl(tool, sock, "status")
    check(rc == 3, "ciayn-ctl against a stale socket: exit 3")
    first_id = None
    sim = Sim(sim_bin, sock)
    try:
        c = Conn(sock)
        h = c.req("hello")
        check(h["ok"], "restart after SIGKILL: stale socket replaced, serving")
        first_id = h["result"].get("instance_id")
        c.close()
    finally:
        sim.stop()
    sim = Sim(sim_bin, sock)
    try:
        c = Conn(sock)
        second_id = c.req("hello")["result"].get("instance_id")
        check(isinstance(first_id, str) and len(first_id) == 32 and isinstance(second_id, str)
              and second_id != first_id,
              "two engine processes on the same socket path report different instance_ids")
        c.close()
    finally:
        sim.stop()

    # Worker unavailable.
    sim = Sim(sim_bin, sock, "--no-eq-worker")
    try:
        c = Conn(sock)
        h = c.req("hello")["result"]
        p = {x["id"]: x["class"] for x in c.req("get_parameters")["result"]["parameters"]}
        check(h["capabilities"]["eq_live"] is False and p["equalizer.bands"] == "reconfigure",
              "EQ worker unavailable: eq_live false, equalizer.bands class reconfigure")
        c.close()
    finally:
        sim.stop()


def preset_tests(sim_bin, tool, presets_bin, d):
    """M17: preset custom:, save-as, delete (with detach) and status output."""
    os.mkdir(os.path.join(d, "cfg"), 0o700)
    pdir = os.path.join(d, "cfg", "CiAYN", "presets")
    run_dir = os.path.join(d, "prun")
    os.mkdir(run_dir, 0o700)
    sock = os.path.join(run_dir, "c.sock")
    common = ["--presets-tool", presets_bin, "--preset-dir", pdir]
    sim = Sim(sim_bin, sock, "--preset-dir", pdir)
    try:
        c = Conn(sock)
        t = c.req("set_parameters", changes=[{"param": "limiter.ceiling_db", "value": -7},
                                             {"param": "surround.width", "value": 0.3}])["result"]
        wait_terminal(c, t["ticket"])
        rc, out, err = ctl(tool, sock, *common, "save-as", "Quiet", "--description", "test")
        st = c.req("get_status")["result"]
        check(rc == 0 and "now the active preset" in out and st["preset_source"] == "custom"
              and st["preset"] == "Quiet" and not st["preset_modified"],
              "ctl save-as: saved, engine adopts it (custom, not modified)")
        qid = st["preset_id"]
        r = subprocess.run([presets_bin, "--json", "--preset-dir", pdir, "show", qid], capture_output=True,
                           text=True, timeout=30)
        saved = json.loads(r.stdout)
        check(saved["parameters"]["limiter.ceiling_db"] == -7 and saved["parameters"]["surround.width"] == 0.3
              and saved["description"] == "test",
              "ctl save-as: the file holds the engine's values")

        rc, out, err = ctl(tool, sock, "--allow-reconfigure", "--wait", "preset", "demo")
        check(rc == 0 and c.req("get_status")["result"]["preset"] == "demo", "ctl preset demo (factory) still works")
        rc, out, err = ctl(tool, sock, *common, "--wait", "--allow-reconfigure", "preset", "custom:quiet")
        st = c.req("get_status")["result"]
        p = {x["id"]: x["value"] for x in c.req("get_parameters")["result"]["parameters"]}
        check(rc == 0 and "applied" in out and st["preset_id"] == qid and not st["preset_modified"]
              and p["limiter.ceiling_db"] == -7 and p["reverb.wet"] == saved["parameters"]["reverb.wet"],
              "ctl preset custom:NAME: load_config applied, identity and values match the file")
        rc, out, err = ctl(tool, sock, *common, "preset", "custom:nothing-like-this")
        check(rc != 0 and "nothing-like-this" in err, "ctl preset custom: unknown name: refused")
        rc, out, err = ctl(tool, sock, "status")
        check(rc == 0 and f"'Quiet' (custom {qid}, rev 1)" in out and "startup:" in out,
              "ctl status: custom identity and startup report")

        subprocess.run([presets_bin, "--preset-dir", pdir, "startup", "set", "custom:" + qid],
                       capture_output=True, timeout=30)
        rc, out, err = ctl(tool, sock, *common, "delete", "Quiet")
        check(rc == 1 and "startup" in err and c.req("get_status")["result"]["preset_id"] == qid,
              "ctl delete of the startup preset without a replacement: refused, nothing changed")
        before = {x["id"]: x["value"] for x in c.req("get_parameters")["result"]["parameters"]}
        rc, out, err = ctl(tool, sock, *common, "delete", "Quiet", "--startup-replacement", "neutral")
        st = c.req("get_status")["result"]
        after = {x["id"]: x["value"] for x in c.req("get_parameters")["result"]["parameters"]}
        check(rc == 0 and "unsaved configuration" in out and "startup preset is now neutral" in out
              and st["preset_source"] == "unsaved" and st["detached_from"]["id"] == qid
              and st["detached_from"]["reason"] == "deleted" and st["preset_modified"] and after == before,
              "ctl delete of the active + startup preset: file gone, engine detached (values kept)")
        rc, out, err = ctl(tool, sock, "status")
        check("unsaved configuration, was 'Quiet' (deleted)" in out, "ctl status: unsaved, was 'Quiet'")
        c.close()
    finally:
        sim.stop()


def main():
    sim_bin, tool = sys.argv[1], sys.argv[2]
    base = tempfile.mkdtemp(prefix="ciayn-ctl-test-")
    try:
        os.chmod(base, 0o700)
        protocol_tests(sim_bin, tool, base)
        if len(sys.argv) > 3:
            preset_tests(sim_bin, tool, sys.argv[3], base)
    finally:
        shutil.rmtree(base, ignore_errors=True)
    if FAILURES:
        print(f"\n{len(FAILURES)} ciayn-ctl test(s) failed.")
        return 1
    print("\nAll ciayn-ctl tests passed.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
