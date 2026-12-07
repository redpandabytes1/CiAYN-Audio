#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""M19 step 0a: gate topology and object.linger checks (L1-L7, L10).

Proves, on a private PipeWire + WirePlumber (private_session.py), the
platform behaviour the fail-closed design rests on:

  L1  a lingering gate node survives SIGKILL of the client that created it
  L2  it keeps the same valid identity while no engine is attached
  L3  applications stay captured into it (silence), never linked to the output
  L4  a newly started engine attaches to the same gate
  L5  a lock-protected ensure never produces duplicate gates
  L6  engine kill/restart x10: no raw audio, no raw link
  L7  negative control: stock WirePlumber restarts with the gate present DO
      link applications raw (the startup race the gate guard closes); the
      detectors must see it, or every zero elsewhere is meaningless
  L7g the same restarts under the guarded profile: 0 raw (see also G2)
  L10 latency of the gate hop (reported)
  L11 (--engine) --gate remove / ensure / reuse / replace
  L12 (--engine) gate start while PipeWire is not ready (M19 follow-up):
      a  PipeWire started 1.5 s after `--gate ensure`: ensure waits (bounded
         retry), then creates exactly one valid gate
      b  PipeWire never starts: ensure fails (exit 1) within its ~10 s budget,
         bounded attempts, no indefinite retry
      c  (--hooks-engine) a genuine failure (gate creation refused) is not
         retried: exit 1 after one attempt

The "engine" is a stand-in (audio_probe.start_standin): pw-loopback on the
gate monitor, configured like the planned engine streams, downmixing to mono;
with --engine BIN --presets BIN it is the real `ciayn-audio --smart` with a
mono test preset (surround.width 0), and gates are ensured by the native
`ciayn-audio --gate ensure` (L5, L5n). The test signal has L != R, so any
non-mono output block is unprocessed.

Evidence: LinkMonitor (every link creation) and SelfRecordingSink (the
default output records what reaches it, classified in 10 ms blocks).
Stdlib only. Prints a JSON report.
"""

import argparse
import json
import os
import signal
import subprocess
import sys
import threading
import time
import uuid

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from audio_probe import (GATE, RATE, STANDIN_IN, App, Checker, engine_nodes, use_engine, LinkMonitor, SelfRecordingSink,  # noqa: E402
                         apps_into_gate, ensure_gate, gate_identity, gate_props, gates, identity_valid,
                         raw_links_now, standin_attached, start_standin, summary)
from private_session import PrivateSession, wait_for  # noqa: E402

CHECK = Checker()
PLAYER = "ciayn-test-app-1"


def wp_restarts(s, out, mon, gate_id, n, profile, env=None):
    rec_mark, mon_mark = out.mark(), len(mon.lines)
    ok, relink_ms = True, []
    for i in range(n):
        s.stop_wireplumber(signal.SIGTERM if i % 2 == 0 else signal.SIGKILL)
        time.sleep(0.3)
        ident = gate_identity(s)
        ok &= ident is not None and ident["id"] == gate_id
        t0 = time.monotonic()
        s.start_wireplumber(profile=profile, extra_env=env)
        ok &= wait_for(lambda: standin_attached(s, gate_id) and apps_into_gate(s, [PLAYER]), 8)
        relink_ms.append(round((time.monotonic() - t0) * 1e3))
        time.sleep(0.7)
    time.sleep(0.5)
    return ok, summary(out.blocks(rec_mark)), mon.raw_events(mon_mark), relink_ms


def run(args):
    if args.engine:
        use_engine(os.path.abspath(args.engine), os.path.abspath(args.presets))
    with PrivateSession(root=args.root, sinks=()) as s:
        s.install_guard()
        s.start_pipewire()
        out = SelfRecordingSink(s)          # exists before WirePlumber: the worst case
        s.start_wireplumber()
        lock = os.path.join(s.runtime, "ciayn-gate.lock")
        mon = LinkMonitor(s)
        CHECK(s.default_sink() == out.name, "setup: the self-recording sink is the private default output")

        # ---- L1 / L2: lingering gate survives SIGKILL of its creator -------
        inst = uuid.uuid4().hex
        creator = s.spawn(["pw-cli"], "creator", stdin=subprocess.PIPE)
        creator.stdin.write(f"create-node adapter {gate_props(inst)}\n".encode())
        creator.stdin.flush()
        CHECK(wait_for(lambda: gates(s), 5), "L1: gate created by an interactive pw-cli client")
        before = gate_identity(s)
        os.killpg(creator.pid, signal.SIGKILL)
        creator.wait()
        t_kill, survived, polls = time.monotonic(), True, 0
        while time.monotonic() - t_kill < 10:
            polls += 1
            if gate_identity(s) is None:
                survived = False
                break
            time.sleep(0.5)
        CHECK(survived and creator.returncode == -signal.SIGKILL,
              "L1: gate survives SIGKILL of the creating client for 10 s", creator_rc=creator.returncode,
              polls=polls)
        after = gate_identity(s)
        same = before is not None and after is not None and all(
            before[k] == after[k] for k in ("id", "serial", "instance", "name", "class", "smart", "group"))
        CHECK(same and identity_valid(after) and after["instance"] == inst,
              "L2: same valid identity after the creator died",
              before={k: before[k] for k in ("id", "serial", "instance", "client")} if before else None,
              after=after)
        gate_id = after["id"]

        # ---- L3: applications captured into silence -----------------------
        rec_mark = out.mark()
        player = App(s, 1)
        CHECK(wait_for(lambda: apps_into_gate(s, [PLAYER]), 5), "L3: player stream linked into the gate")
        f0, t0 = player.frames, time.monotonic()
        raw_seen = False
        for _ in range(20):
            time.sleep(0.5)
            raw_seen |= bool(raw_links_now(s))
        f1, t1 = player.frames, time.monotonic()
        speed = (f1 - f0) / RATE / (t1 - t0)
        blocks = out.blocks(rec_mark)
        CHECK(not raw_seen and blocks.count("raw") == 0 and blocks.count("processed") == 0,
              "L3: 10 s with no engine: no raw link, output silent or idle", blocks=summary(blocks))
        CHECK(0.9 < speed < 1.1, "L3: player advances in real time into the gate (no stall, no pile-up)",
              speed=round(speed, 3))
        CHECK(gate_identity(s)["id"] == gate_id, "L3: gate identity unchanged")

        # ---- L4: a new engine attaches to the same gate --------------------
        rec_mark = out.mark()
        engine = start_standin(s, "1")
        CHECK(wait_for(lambda: standin_attached(s, gate_id), 5),
              "L4: stand-in engine attached to the same gate (gate monitor -> capture, output -> sink)",
              gate=gate_id)
        time.sleep(2.0)
        blocks = out.blocks(rec_mark)
        CHECK(blocks.count("processed") > 100 and blocks.count("raw") == 0,
              "L4: processed (mono) audio reaches the output, no raw", blocks=summary(blocks))

        # ---- L5n: the native ensure (engine mode) ------------------------
        if args.engine:
            r = s.run([args.engine, "--gate", "status"], timeout=20)
            st = json.loads(r.stdout)
            CHECK(r.returncode == 0 and st["count"] == 1 and st["gates"][0]["id"] == gate_id
                  and st["gates"][0]["valid"], "L5n: --gate status lists the one valid gate", status=st)
            r = s.run([args.engine, "--gate", "bogus"], timeout=20)
            CHECK(r.returncode == 2, "L5n: --gate with an unknown command exits 2", rc=r.returncode)

        # ---- L5: concurrent ensure never duplicates -----------------------
        results = []

        def worker():
            for _ in range(4):
                results.append(ensure_gate(s, lock))

        ths = [threading.Thread(target=worker) for _ in range(5)]
        for t in ths:
            t.start()
        for t in ths:
            t.join()
        CHECK(len(gates(s)) == 1 and set(results) == {gate_id} and len(results) == 20,
              "L5: 20 concurrent ensure calls (5 workers) reuse the one gate", gates=len(gates(s)))
        r = s.run(["pw-cli", "create-node", "adapter", gate_props("injected-duplicate")])
        CHECK(r.returncode == 0 and wait_for(lambda: len(gates(s)) == 2, 3), "L5: duplicate gate injected")
        kept = ensure_gate(s, lock)
        CHECK(kept == gate_id and wait_for(lambda: len(gates(s)) == 1, 3),
              "L5: ensure reduces duplicates to the original gate (oldest serial)", kept=kept)

        # ---- L6: engine kill / restart x10 ---------------------------------
        rec_mark, mon_mark = out.mark(), len(mon.lines)
        ok, attach_ms = True, []
        for i in range(10):
            s.stop(engine, signal.SIGKILL)
            time.sleep(0.3)
            ident = gate_identity(s)
            ok &= ident is not None and ident["id"] == gate_id
            t0 = time.monotonic()
            engine = start_standin(s, f"r{i}")
            ok &= wait_for(lambda: standin_attached(s, gate_id), 5)
            attach_ms.append(round((time.monotonic() - t0) * 1e3))
            time.sleep(0.5)
        time.sleep(0.5)
        blocks = out.blocks(rec_mark)
        bad = mon.raw_events(mon_mark)
        CHECK(ok and blocks.count("raw") == 0 and not bad and not raw_links_now(s),
              "L6: 10 x engine SIGKILL + restart: same gate, 0 raw blocks, 0 raw links",
              blocks=summary(blocks), attach_ms=attach_ms, raw_links=bad[:6])

        # ---- L7: negative control, stock WirePlumber -----------------------
        ok, blocks, bad, relink = wp_restarts(s, out, mon, gate_id, 10, "ciayn-test")
        CHECK(ok and bad and len(gates(s)) == 1,
              "L7: negative control: stock WirePlumber restarts with the gate present link apps raw "
              "(the startup race; detectors see it)", raw_link_events=len(bad), blocks=blocks, relink_ms=relink)

        # ---- L7g: the same under the guarded profile -----------------------
        ok, blocks, bad, relink = wp_restarts(s, out, mon, gate_id, 10, "ciayn-test-guarded",
                                              {"CIAYN_GATE_GUARD": "1", "CIAYN_GATE_GUARD_NONCE": "l7g"})
        CHECK(ok and not bad and blocks["raw"] == 0 and len(gates(s)) == 1,
              "L7g: 10 x guarded WirePlumber restart (TERM/KILL): same gate, 0 raw blocks, 0 raw links",
              blocks=blocks, relink_ms=relink, raw_links=bad[:6])

        # ---- L10: latency of the gate hop (reported) ----------------------
        r = s.run(["pw-link", "-t"])
        lat = [ln.strip() for ln in r.stdout.splitlines() if GATE in ln or engine_nodes()[0] in ln][:12]
        CHECK(True, "L10: port latencies (report)", latency=lat)

        player.close()
        mon.close()
        out.close()
        s.stop(engine, signal.SIGKILL)

        # ---- L11 (engine mode): explicit remove, then ensure again --------
        if args.engine:
            r = s.run([args.engine, "--gate", "remove"], timeout=20)
            CHECK(r.returncode == 0 and not gates(s), "L11: --gate remove removes the gate", out=r.stdout)
            r = s.run([args.engine, "--gate", "ensure"], timeout=20)
            out1 = json.loads(r.stdout)
            r2 = s.run([args.engine, "--gate", "ensure"], timeout=20)
            out2 = json.loads(r2.stdout)
            CHECK(out1["ok"] and out1["created"] and out2["ok"] and not out2["created"]
                  and out1["id"] == out2["id"] and len(gates(s)) == 1,
                  "L11: ensure creates one gate, a second ensure reuses it", first=out1, second=out2)
            r = s.run([args.engine, "--gate", "ensure", "--smart-target", '{ "node.name": "x" }'], timeout=20)
            out3 = json.loads(r.stdout)
            CHECK(out3["ok"] and out3["created"] and out1["id"] in out3["destroyed"] and len(gates(s)) == 1,
                  "L11: a different smart target replaces the gate", out=out3)

        # ---- L12 (engine mode): gate start while PipeWire is not ready ------
        if args.engine:
            l12(s, os.path.abspath(args.engine), args.hooks_engine and os.path.abspath(args.hooks_engine))

    print(json.dumps({"pass": CHECK.ok, "results": CHECK.results}, indent=1, default=str))
    return 0 if CHECK.ok else 1


def run_ensure(s, binary, env_extra=None, timeout=30):
    """Starts `--gate ensure` as a child on the private session; returns (process, start time)."""
    env = dict(s.env, **(env_extra or {}))
    t0 = time.monotonic()
    p = subprocess.Popen([binary, "--gate", "ensure"], env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                         text=True)
    return p, t0


def finish_ensure(p, t0, timeout=30):
    try:
        out, err = p.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        p.kill()
        out, err = p.communicate()
    dt = time.monotonic() - t0
    try:
        j = json.loads(out.strip().splitlines()[-1])
    except (ValueError, IndexError):
        j = {"_raw": out}
    return p.returncode, j, err, dt


def l12(s, engine, hooks_engine):
    s.stop_wireplumber()
    s.stop_pipewire(signal.SIGKILL)
    CHECK(not os.path.exists(s.socket), "L12: private PipeWire stopped (no socket)")

    # a: PipeWire comes up 1.5 s after ensure started.
    p, t0 = run_ensure(s, engine)
    time.sleep(1.5)
    early = p.poll()
    s.start_pipewire()
    rc, j, err, dt = finish_ensure(p, t0)
    retries = err.count("PipeWire not ready")
    # As in production (the gate unit runs Before= WirePlumber), WirePlumber
    # starts once the gate exists; it configures the gate's ports.
    s.start_wireplumber()
    wait_for(lambda: identity_valid(gate_identity(s)), 5)
    g = gates(s)
    ident = gate_identity(s)
    CHECK(early is None and rc == 0 and j.get("ok") and j.get("created") and j.get("attempts", 0) > 1
          and retries >= 1 and len(g) == 1 and identity_valid(ident) and ident["id"] == j.get("id"),
          "L12a: ensure started 1.5 s before PipeWire waited (bounded retry, logged) and then created exactly "
          "one valid gate", rc=rc, attempts=j.get("attempts"), retries_logged=retries, seconds=round(dt, 2),
          gates=len(g), ensure=j, identity=ident)

    # b: PipeWire never comes up: bounded failure.
    s.stop_wireplumber()
    s.stop_pipewire(signal.SIGKILL)
    p, t0 = run_ensure(s, engine)
    rc, j, err, dt = finish_ensure(p, t0)
    CHECK(rc == 1 and not j.get("ok") and "not available after" in j.get("error", "")
          and 1 < j.get("attempts", 0) <= 20 and 8.0 <= dt <= 13.0,
          "L12b: PipeWire never starts: ensure fails with exit 1 within its ~10 s budget, bounded attempts "
          "(no indefinite retry)", rc=rc, attempts=j.get("attempts"), seconds=round(dt, 2), error=j.get("error"))
    s.start_pipewire()
    CHECK(not gates(s), "L12b: no gate exists after the failed ensure (nothing routed into a missing gate)")

    # c: a genuine failure is reported at once.
    if hooks_engine:
        p, t0 = run_ensure(s, hooks_engine, {"CIAYN_TEST_FAULT": "gate-create-fail"})
        rc, j, err, dt = finish_ensure(p, t0)
        CHECK(rc == 1 and not j.get("ok") and j.get("attempts") == 1 and dt < 1.5 and "not ready" not in err
              and not gates(s),
              "L12c: a genuine failure (gate creation refused) is not retried: exit 1 after one attempt",
              rc=rc, attempts=j.get("attempts"), seconds=round(dt, 2), error=j.get("error"))
    else:
        CHECK(True, "L12c: NOT RUN (needs --hooks-engine, a CIAYN_TEST_HOOKS build)")


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--root", help="session directory (default: a new temporary one)")
    ap.add_argument("--engine", help="real engine binary (ciayn-audio) instead of the stand-in")
    ap.add_argument("--presets", help="ciayn-presets binary (with --engine)")
    ap.add_argument("--hooks-engine", help="ciayn-audio built with -DCIAYN_TEST_HOOKS=ON (L12c)")
    return run(ap.parse_args())


if __name__ == "__main__":
    sys.exit(main())
