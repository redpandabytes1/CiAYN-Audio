#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Routing validation phases A, M, B and C of tools/routing_validation.py
(Milestone 13), ported to a PRIVATE PipeWire + WirePlumber in the M19
follow-up. Manual, not CTest. Needs numpy.

Usage: validation_private.py <ciayn-audio> <ciayn-presets> <work dir> [--phases=AMBCD]

Until M18 these phases ran on the real session. Since M19 `ciayn-audio
--smart` creates CiAYN's lingering gate and routing is enabled through
systemd units with a WirePlumber restart, so they run here on a private
stack (tests/live/measure_rig.py: ciayn-test-<id> user units, private HOME /
XDG). Every PipeWire client of this script reaches only the private server
(checked before anything runs); the real session is checked unchanged at the
end.

The phase code is the original code of tools/routing_validation.py with the
helpers imported from it (signals, recorders, exact delay analysis, fit_lr,
thresholds). Every change is marked "M19 port" and states the original
assertion. Where M19 deliberately changed the behaviour, the assertion is
inverted to the stricter fail-closed one, never dropped:
  - CiAYN stopped / killed: M13 linked the player DIRECTLY to the output; M19
    keeps it in the gate and silent (no direct link, no audio) until the
    engine is back.
  - Clean shutdown: M13 removed CiAYN's only node; M19 removes the engine's
    nodes and keeps the lingering gate (exactly one) until it is removed.
  - Phase C: the M13 transient unit + --target-sink is now `ciayn-routing
    enable` on the private stack, whose default output is the test sink.

  A  targeted filter (--smart-target): auto insertion, bit-exact neutral,
     demo, ceiling, ProcessLatency, pw-top, second instance, bypass P/D/P,
     no gap, target removed / re-added.
  M  mono and 5.1 outputs (fit_lr).
  B  targetless filter following the default output: default switch, device
     removed / returned, stop, restart, crash, bypass, continuity, overlap.
  C  ciayn-routing CLI: status, single instance, engine crash -> systemd
     restart, bypass, disable.
  D  lost PipeWire server: ciayn-audio --smart connected to the private
     server, the server SIGKILLed -> the engine exits with status 1 (so
     systemd's Restart= applies). Until M19 this ran from routing_validation.py
     on a minimal throw-away daemon with the REAL XDG_RUNTIME_DIR (locks and
     socket left in it); since M19 the engine first needs its gate, which that
     daemon cannot provide.
"""

import json
import os
import signal
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import measure_rig  # noqa: E402

rv = measure_rig.load_rv()
pv, cr, np = rv.pv, rv.cr, rv.np
check = rv.check
Graph, wait_for, sink_targets, Procs, TestSink = rv.Graph, rv.wait_for, rv.sink_targets, rv.Procs, rv.TestSink
player, recorder, recorder_aux, ciayn = rv.player, rv.recorder, rv.recorder_aux, rv.ciayn
signal_file, exact_delay, longest_zero_run, fit_lr = rv.signal_file, rv.exact_delay, rv.longest_zero_run, rv.fit_lr
second_instance, filters_entries, default_metadata, run = rv.second_instance, rv.filters_entries, \
    rv.default_metadata, rv.run
DSP, CEILING, RATE, MEASURED = rv.DSP, rv.CEILING, rv.RATE, rv.MEASURED
GATE = "ciayn-audio-sink"
# M19 port: a stand-in for the real output device of the original runs
# (device-like priority 1000; present during every phase), so "the default
# output is unchanged" keeps its meaning and phase B's sink A (2000)
# outranks it as it outranked the real device.
DEVICE = "ciayn-test-device"
ENGINE_NODES = ("ciayn-audio-capture", "ciayn-audio-output")
RIG = None


def gates(g):
    return [i for i, p in g.nodes.items() if p.get("node.name") == GATE]


def engine_gone(g):
    return all(g.id(n) is None for n in ENGINE_NODES)


def gate_remove(binary):
    """M19: the lingering gate is removed explicitly (what `ciayn-routing
    disable` does)."""
    r = subprocess.run([binary, "--gate", "remove"], capture_output=True, text=True, timeout=20)
    wait_for(lambda g: not gates(g), 5)
    return r.returncode


def diag(label, **kv):
    print(f"    [diag {label}] " + "; ".join(f"{k}={v}" for k, v in kv.items()), flush=True)


def record_top(label):
    """rv.record_top with the M19 engine capture node added (until M18
    ciayn-audio-sink was the engine's capture node; now it is the gate)."""
    rows = rv.top_rows()
    names = ("ciayn-audio-sink", "ciayn-audio-capture", "ciayn-audio-output", "ciayn-test-A", "ciayn-test-B")
    ours = [r for r in rows if r[-1] in names]
    for r in rows:
        print("    pw-top: " + " ".join(r))
    errs = [int(r[8]) for r in ours if r[8].isdigit()]
    check(len(errs) > 0 and max(errs) == 0, f"{label}: pw-top reports 0 xruns/errors on CiAYN and test sinks")


# ---------------------------------------------------------------- phase A

def phase_a(binary, work, quantum_hint):
    print("\n== Phase A: targeted smart filter (default output untouched)")
    default_before = Graph().default_sink()
    procs = Procs()
    sink_a = sink_b = None
    try:
        sink_a = TestSink("ciayn-test-A", 1)
        sink_b = TestSink("ciayn-test-B", 1)
        time.sleep(0.5)
        g = Graph()
        check(g.default_sink() == default_before,
              f"A: creating low-priority test sinks leaves the default output unchanged ({default_before})")

        for preset in ("neutral", "demo"):
            label = f"A_{preset}"
            proc, log = ciayn(procs, binary, work, label, preset, "ciayn-test-A")
            wav = signal_file(work, "a_signal.wav", 2.0, 1.0, 7)
            rec1 = os.path.join(work, f"rec_{label}_FL.wav")
            rec2 = os.path.join(work, f"rec_{label}_FR.wav")
            play = player(procs, "ciayn-val-play", wav, "ciayn-test-A")
            ok = recorder(procs, "ciayn-val-rec1", rec1, ["ciayn-val-play:output_FL", "ciayn-test-A:monitor_FL"]) \
                and recorder(procs, "ciayn-val-rec2", rec2, ["ciayn-val-play:output_FR", "ciayn-test-A:monitor_FR"])
            check(ok, f"{label}: recorders linked (dry + test-sink monitor, per channel)")

            g, t = wait_for(lambda g: g.targets("ciayn-val-play") >= {"ciayn-audio-sink"}
                            and sink_targets(g, "ciayn-audio-output") == {"ciayn-test-A"}, 5)
            check(t is not None and "ciayn-test-A" not in g.targets("ciayn-val-play")
                  and g.report["healthy"],
                  f"{label}: WirePlumber inserted CiAYN automatically: player -> ciayn-audio-sink -> "
                  f"ciayn-audio-output -> ciayn-test-A; no direct player -> sink link; graph healthy "
                  f"(issues: {g.report['issues']})")
            out_id = g.id("ciayn-audio-output")
            pl = next((o["info"].get("params", {}).get("ProcessLatency") for o in g.d
                       if o.get("id") == out_id), None)
            if preset == "neutral":
                record_top(label)
            play.wait(timeout=30)
            time.sleep(0.5)
            procs.cleanup()
            m, text = rv.ciayn_log_value(log, r"largest cycle (\d+) frames")
            q = int(m.group(1)) if m else quantum_hint
            m2 = rv.re.search(r"Reported ProcessLatency: (\d+) samples", text)
            check(m2 is not None and int(m2.group(1)) == DSP,
                  f"{label}: ProcessLatency published = {m2.group(1) if m2 else None} samples "
                  f"(param on node: {pl})")

            for ch, path in (("FL", rec1), ("FR", rec2)):
                r = pv.read_wav_f32(path)
                ref, out = r[:, 0], r[:, 1]
                nz = np.flatnonzero(ref)
                if len(nz) == 0:
                    check(False, f"{label} {ch}: dry signal recorded")
                    continue
                s = int(nz[0])
                lag, err, rho = exact_delay(ref, out, (s, int(1.9 * RATE)))
                graph = lag - DSP
                peak = float(np.max(np.abs(out)))
                print(f"    {label} {ch}: delay {lag} = DSP {DSP} + graph {graph} "
                      f"({graph / q:g} x quantum {q}); max error {err:g}; rho {rho:.3f}; "
                      f"output peak {peak:.6f}; input peak {float(np.max(np.abs(ref))):.6f}")
                if preset == "neutral":
                    MEASURED[f"delay_{ch}"] = (lag, graph, q)
                    check(err == 0.0 and graph >= 0 and graph % q == 0,
                          f"{label} {ch}: test sink receives the exact {ch} input delayed by DSP 751 + "
                          f"{graph // q if q else '?'} graph cycle(s) (correct channel, full chain)")
                else:
                    check(err > 1e-3 and rho > 0.2,
                          f"{label} {ch}: demo output is processed (differs) yet correlated (rho {rho:.2f})")
                check(peak <= CEILING * (1 + 1e-6),
                      f"{label} {ch}: output peak {peak:.6f} <= -1 dBFS ceiling with 0 dBFS input")
            if proc.poll() is None:
                proc.send_signal(signal.SIGINT)
                proc.wait(timeout=5)
            # M19 port: was `ciayn-audio-sink is None` ("filter nodes removed").
            # The engine's nodes go; the lingering gate stays (exactly one).
            g, t = wait_for(engine_gone, 5)
            check(t is not None and proc.returncode == 0 and len(gates(g)) == 1,
                  f"{label}: clean shutdown, engine nodes removed, the lingering gate kept (exactly one) "
                  f"(exit {proc.returncode})")

        # Runtime bypass via filters metadata.
        label = "A_bypass"
        proc, log = ciayn(procs, binary, work, label, "neutral", "ciayn-test-A")
        wav = signal_file(work, "a_long.wav", 6.0, 0, 11)
        rec = os.path.join(work, "rec_A_bypass.wav")
        play = player(procs, "ciayn-val-play", wav, "ciayn-test-A")
        recorder(procs, "ciayn-val-rec1", rec, ["ciayn-val-play:output_FL", "ciayn-test-A:monitor_FL"])
        wait_for(lambda g: "ciayn-audio-sink" in g.targets("ciayn-val-play"), 5)
        rc2, count = second_instance(binary)
        check(rc2 == 3 and count == 1,
              f"A: a second `ciayn-audio --smart` is refused (exit {rc2}, expected 3); "
              f"still exactly {count} CiAYN sink")
        time.sleep(1.5)
        rc_on = cr.set_bypass(True, quiet=True)
        g, t_on = wait_for(lambda g: g.targets("ciayn-val-play") & {"ciayn-test-A"}
                           and "ciayn-audio-sink" not in g.targets("ciayn-val-play"), 5)
        check(rc_on == 0 and t_on is not None and g.report["bypassed"] and g.report["healthy"],
              f"{label}: `bypass on` -> player linked directly to the sink in "
              f"{(t_on or 0) * 1e3:.0f} ms, CiAYN unlinked, no duplicate path")
        time.sleep(2.0)
        rc_off = cr.set_bypass(False, quiet=True)
        g, t_off = wait_for(lambda g: "ciayn-audio-sink" in g.targets("ciayn-val-play")
                            and "ciayn-test-A" not in g.targets("ciayn-val-play"), 5)
        check(rc_off == 0 and t_off is not None and not g.report["bypassed"] and g.report["healthy"],
              f"{label}: `bypass off` -> player routed through CiAYN again in {(t_off or 0) * 1e3:.0f} ms")
        play.wait(timeout=30)
        old_main = Graph().id("ciayn-audio-sink")
        cr.set_bypass(True, quiet=True)
        had_entry = bool(filters_entries(old_main))
        time.sleep(0.3)
        procs.cleanup()
        # M19 port: was "CiAYN stopped -> PipeWire dropped the bypass metadata".
        # The gate (the bypass metadata's subject) now outlives the engine;
        # removing it - as `ciayn-routing disable` does - must drop the entry.
        gate_remove(binary)
        _, t = wait_for(lambda g: not filters_entries(old_main), 3)
        check(had_entry and t is not None,
              f"A: bypass set, then CiAYN stopped and its gate removed -> PipeWire dropped the bypass "
              f"metadata of node {old_main} (no stale entry)")

        r = pv.read_wav_f32(rec)
        ref, out = r[:, 0], r[:, 1]
        s = int(np.flatnonzero(ref)[0])
        w = int(0.5 * RATE)
        lags = []
        for k in range(int((len(ref) - s) / w) - 2):
            seg = (s + k * w, w)
            if seg[0] + w + 4 * 8192 > len(out):
                break
            lag, err, _ = exact_delay(ref, out, seg)
            lags.append((lag, err))
        kinds = []
        for lag, err in lags:
            if err != 0.0:
                kinds.append("x")
            elif lag >= DSP and (lag - DSP) % 1024 == 0:
                kinds.append("P")
            elif lag % 1024 == 0:
                kinds.append("D")
            else:
                kinds.append("?")
        seq = "".join(kinds)
        collapsed = "".join(c for i, c in enumerate(seq) if c != "x" and (i == 0 or c != seq[i - 1]))
        print(f"    {label}: per-0.5 s window lags {[l for l, e in lags]} -> {seq} "
              f"(P processed, D direct, x switch window)")
        check("?" not in seq and collapsed.replace("x", "") in ("PDP",),
              f"{label}: recording is exact processed (751 + graph) -> exact direct (graph only) -> "
              f"exact processed again")
        gap = longest_zero_run(out[s + int(0.2 * RATE):s + int(5.8 * RATE)])
        MEASURED["bypass_gap_ms"] = gap / RATE * 1e3
        print(f"    {label}: longest run of exact zeros across both switches: {gap} samples "
              f"({gap / RATE * 1e3:.1f} ms)")
        check(gap < int(0.1 * RATE), f"{label}: no gap >= 100 ms across bypass switches")

        label = "A_relink"
        proc, log = ciayn(procs, binary, work, label, "neutral", "ciayn-test-B")
        g, t = wait_for(lambda g: sink_targets(g, "ciayn-audio-output") == {"ciayn-test-B"}, 5)
        ids = (g.id("ciayn-audio-sink"), g.id("ciayn-audio-output"))
        sink_b.destroy()
        g, t1 = wait_for(lambda g: "ciayn-test-B" not in sink_targets(g, "ciayn-audio-output"), 5)
        time.sleep(1.5)
        alive = proc.poll() is None
        sink_b = TestSink("ciayn-test-B", 1)
        g, t2 = wait_for(lambda g: sink_targets(g, "ciayn-audio-output") == {"ciayn-test-B"}, 5)
        same = (g.id("ciayn-audio-sink"), g.id("ciayn-audio-output")) == ids
        text = open(log).read()
        check(t is not None and t1 is not None and alive and t2 is not None and same
              and proc.poll() is None and "Lost the connection" not in text,
              f"{label}: target sink removed -> CiAYN output unlinked, process stays alive; "
              f"sink back -> relinked in {(t2 or 0) * 1e3:.0f} ms, same nodes {ids}")
        procs.cleanup()
        check(proc.returncode == 0, f"{label}: clean exit afterwards (exit {proc.returncode})")
    finally:
        procs.cleanup()
        gate_remove(binary)          # M19 port: the lingering gate
        for s_ in (sink_a, sink_b):
            if s_:
                s_.destroy()
    g, _ = wait_for(lambda g: g.id("ciayn-test-A") is None and not gates(g), 5)
    # M19 port: "and CiAYN's gate removed" added (the gate lingers since M19).
    check(g.default_sink() == default_before and g.id("ciayn-test-A") is None and not gates(g),
          f"A: test sinks and CiAYN's gate removed; default output still {g.default_sink()}")


# ---------------------------------------------------------------- phase M

def phase_m(binary, work):
    print("\n== Phase M: mono and 5.1 test outputs (targeted; default output untouched)")
    default_before = Graph().default_sink()
    layouts = {"ciayn-test-mono": ["MONO"], "ciayn-test-51": ["FL", "FR", "FC", "LFE", "RL", "RR"]}
    rng = np.random.default_rng(31)
    sig = np.zeros((int(3.5 * RATE), 2))
    sig[RATE // 2:, 0] = rng.uniform(-0.2, 0.2, len(sig) - RATE // 2)
    sig[RATE // 2:, 1] = rng.uniform(-0.2, 0.2, len(sig) - RATE // 2)
    wav = os.path.join(work, "m_lr.wav")
    pv.write_wav_f32(wav, sig, RATE)
    results = {}
    for name, chans in layouts.items():
        procs = Procs()
        sink = None
        try:
            sink = TestSink(name, 1, " ".join(chans))
            ciayn(procs, binary, work, f"M_{name}", "neutral", name)
            play = player(procs, "ciayn-val-play", wav, name)
            rec = os.path.join(work, f"rec_M_{name}.wav")
            ok = recorder_aux(procs, "ciayn-val-rec", rec,
                              ["ciayn-val-play:output_FL", "ciayn-val-play:output_FR"]
                              + [f"{name}:monitor_{c}" for c in chans])
            g, t = wait_for(lambda g: "ciayn-audio-sink" in g.targets("ciayn-val-play")
                            and sink_targets(g, "ciayn-audio-output") == {name}, 5)
            links = sorted(
                (o["info"].get("output-port-id"), o["info"].get("input-port-id")) for o in g.d
                if o.get("type", "").endswith(":Link") and o.get("info")
                and o["info"].get("output-node-id") == g.id("ciayn-audio-output"))
            ports = {o["id"]: o["info"]["props"].get("port.name") for o in g.d
                     if o.get("type", "").endswith(":Port") and o.get("info")}
            port_links = [f"{ports.get(a)}->{ports.get(b)}" for a, b in links]
            print(f"    {name}: CiAYN output port links: {port_links}")
            check(ok and t is not None and g.report["healthy"],
                  f"M {name}: player -> CiAYN -> {name} ({' '.join(chans)}); graph healthy")
            play.wait(timeout=30)
            time.sleep(0.3)
            procs.cleanup()
            r = pv.read_wav_f32(rec)
            dl, dr = r[:, 0], r[:, 1]
            s0 = int(np.flatnonzero(dl)[0])
            n = int(2.0 * RATE)
            per = {}
            for k, c in enumerate(chans):
                mon = r[:, 2 + k]
                if not np.any(mon):
                    per[c] = (0.0, 0.0, 0.0)
                    continue
                lag, _ = pv.find_lag(dl[s0:s0 + n] + dr[s0:s0 + n], mon[s0:s0 + n + 4 * 8192],
                                     max_lag=4 * 8192)
                per[c] = fit_lr(dl, dr, mon, lag, s0, n)
            results[name] = per
            print(f"    {name}: per channel a*L + b*R (max residual): " + ", ".join(
                f"{c}={a:+.3f}L{b:+.3f}R (res {e:.1e})" for c, (a, b, e) in per.items()))
        finally:
            procs.cleanup()
            gate_remove(binary)      # M19 port: the lingering gate
            if sink:
                sink.destroy()
            wait_for(lambda g: g.id(name) is None, 5)
    MEASURED["nonstereo"] = {k: {c: [round(x, 4) for x in v] for c, v in d.items()}
                             for k, d in results.items()}
    mono = results.get("ciayn-test-mono", {}).get("MONO", (0, 0, 1))
    check(mono[0] > 0.2 and mono[1] > 0.2 and mono[2] < 1e-3,
          f"M: mono output carries a mix of BOTH channels ({mono[0]:.3f} L + {mono[1]:.3f} R)")
    s51 = results.get("ciayn-test-51", {})
    fl, fr = s51.get("FL", (0, 0, 1)), s51.get("FR", (0, 0, 1))
    check(abs(fl[0] - 1) < 1e-3 and abs(fl[1]) < 1e-3 and abs(fr[1] - 1) < 1e-3 and abs(fr[0]) < 1e-3,
          f"M: 5.1 output: front L/R carry the processed L/R unchanged "
          f"(FL={fl[0]:.3f}L{fl[1]:+.3f}R, FR={fr[0]:.3f}L{fr[1]:+.3f}R)")
    # M19 port: "no gate left" added (the gate lingers since M19).
    check(Graph().default_sink() == default_before and not gates(Graph()),
          f"M: default output unchanged ({default_before}); no gate left")


# ---------------------------------------------------------------- phase B

def phase_b(binary, work):
    print("\n== Phase B: targetless smart filter following the default output")
    procs = Procs()
    sinks = {}
    timings = {}
    mon = measure_rig.link_monitor(RIG)
    try:
        sinks["A"] = TestSink("ciayn-test-A", 2000)
        sinks["B"] = TestSink("ciayn-test-B", 1)
        g, t = wait_for(lambda g: g.default_sink() == "ciayn-test-A", 5)
        check(t is not None, f"B: high-priority test sink A became the default (outranks {DEVICE})")

        proc, log = ciayn(procs, binary, work, "B1")
        wav = signal_file(work, "b_long.wav", 16.0, 0, 23)
        play = player(procs, "ciayn-val-play", wav)
        rec = os.path.join(work, "rec_B_AB.wav")
        recorder(procs, "ciayn-val-rec", rec, ["ciayn-test-A:monitor_FL", "ciayn-test-A:monitor_FR",
                                               "ciayn-test-B:monitor_FL", "ciayn-test-B:monitor_FR"])
        t0 = time.monotonic()
        events = []

        def mark(name):
            events.append((name, time.monotonic() - t0))

        g, t = wait_for(lambda g: g.targets("ciayn-val-play") == {"ciayn-audio-sink"}
                        and sink_targets(g, "ciayn-audio-output") == {"ciayn-test-A"}, 5)
        check(t is not None and g.report["healthy"] and g.default_sink() == "ciayn-test-A",
              "B: untargeted player -> CiAYN -> default output (A); CiAYN is not the default")
        b_ids = (g.id("ciayn-audio-sink"), g.id("ciayn-audio-output"))
        record_top("B")
        time.sleep(1.5)

        mark("default -> B")
        run(["pw-metadata", "0", "default.configured.audio.sink", '{"name":"ciayn-test-B"}', "Spa:String:JSON"])
        g, t = wait_for(lambda g: g.default_sink() == "ciayn-test-B"
                        and sink_targets(g, "ciayn-audio-output") == {"ciayn-test-B"}
                        and g.targets("ciayn-val-play") == {"ciayn-audio-sink"}, 5)
        timings["follow default"] = t
        check(t is not None and g.report["healthy"],
              f"B: default changed to B -> CiAYN output followed in {(t or 0) * 1e3:.0f} ms; "
              f"player still through CiAYN; no duplicate path")
        time.sleep(1.5)

        mark("B disconnected")
        sinks["B"].destroy()
        g, t = wait_for(lambda g: sink_targets(g, "ciayn-audio-output") == {"ciayn-test-A"}
                        and g.targets("ciayn-val-play") == {"ciayn-audio-sink"}, 5)
        timings["device removed"] = t
        check(t is not None and g.report["healthy"] and g.default_sink() == "ciayn-test-A",
              f"B: output B disconnected -> CiAYN moved to the fallback output A in "
              f"{(t or 0) * 1e3:.0f} ms; player kept its path")
        time.sleep(1.5)

        mark("B reconnected")
        sinks["B"] = TestSink("ciayn-test-B", 1)
        g, t = wait_for(lambda g: sink_targets(g, "ciayn-audio-output") == {"ciayn-test-B"}
                        and g.default_sink() == "ciayn-test-B", 5)
        timings["device returned"] = t
        pv.wait_for_ports(["ciayn-test-B:monitor_FL"])
        procs.link("ciayn-test-B:monitor_FL", "ciayn-val-rec:input_RL")
        procs.link("ciayn-test-B:monitor_FR", "ciayn-val-rec:input_RR")
        check(t is not None and g.report["healthy"],
              f"B: output B reconnected -> it is the default again and CiAYN followed in "
              f"{(t or 0) * 1e3:.0f} ms")
        time.sleep(1.5)

        g = Graph()
        check(proc.poll() is None and (g.id("ciayn-audio-sink"), g.id("ciayn-audio-output")) == b_ids
              and "Lost the connection" not in open(log).read(),
              f"B: the same CiAYN process and nodes {b_ids} survived the default switch, device "
              f"removal and reconnection (stream relinking is not treated as a lost server)")

        # M19 port (inverted, fail-closed): was "CiAYN stopped while playing ->
        # player linked directly to the output (no dead virtual sink)". Now the
        # engine's nodes go, the gate stays and the player stays in it, silent.
        mark("CiAYN SIGINT")
        t_stop = time.monotonic()
        proc.send_signal(signal.SIGINT)
        g, t = wait_for(lambda g: engine_gone(g) and len(gates(g)) == 1
                        and g.targets("ciayn-val-play") == {"ciayn-audio-sink"}, 5)
        timings["clean stop"] = t
        proc.wait(timeout=5)
        time.sleep(1.0)
        g = Graph()
        check(t is not None and proc.returncode == 0 and g.targets("ciayn-val-play") == {"ciayn-audio-sink"},
              f"B: CiAYN stopped while playing -> engine nodes gone in {(t or 0) * 1e3:.0f} ms, the player "
              f"stays in CiAYN's gate (muted, not linked to the output)")

        mark("CiAYN restart")
        proc, log2 = ciayn(procs, binary, work, "B2")
        g, t = wait_for(lambda g: g.targets("ciayn-val-play") == {"ciayn-audio-sink"}
                        and sink_targets(g, "ciayn-audio-output") == {"ciayn-test-B"}, 5)
        timings["restart"] = t
        t_back1 = time.monotonic()
        check(t is not None and g.report["healthy"],
              f"B: restart -> playing stream re-routed through CiAYN in {(t or 0) * 1e3:.0f} ms")
        time.sleep(1.5)

        # M19 port (inverted, fail-closed): was "CiAYN killed -> player linked
        # directly to the output". Now: muted in the gate.
        mark("CiAYN SIGKILL")
        t_kill = time.monotonic()
        proc.kill()
        g, t = wait_for(lambda g: engine_gone(g) and len(gates(g)) == 1
                        and g.targets("ciayn-val-play") == {"ciayn-audio-sink"}, 5)
        timings["crash"] = t
        proc.wait(timeout=5)
        time.sleep(1.0)
        g = Graph()
        check(t is not None and g.targets("ciayn-val-play") == {"ciayn-audio-sink"},
              f"B: CiAYN killed (SIGKILL) -> engine nodes gone in {(t or 0) * 1e3:.0f} ms, the player "
              f"stays in CiAYN's gate (muted, not linked to the output)")

        mark("restart after crash")
        proc, log3 = ciayn(procs, binary, work, "B3")
        g, t = wait_for(lambda g: g.targets("ciayn-val-play") == {"ciayn-audio-sink"}
                        and sink_targets(g, "ciayn-audio-output") == {"ciayn-test-B"}, 5)
        timings["restart after crash"] = t
        t_back2 = time.monotonic()
        check(t is not None and g.report["healthy"],
              f"B: restart after crash -> routed through CiAYN again in {(t or 0) * 1e3:.0f} ms")
        direct = measure_rig.direct_links(mon, "ciayn-val-play", t_from=t_stop, t_to=t_back2)
        check(not direct and measure_rig.gate_links(mon, "ciayn-val-play"),
              f"B (M19): from the stop to the restart after the crash the player was never linked to an "
              f"output ({direct[:4]})")
        time.sleep(1.0)
        mark("bypass on")
        cr.set_bypass(True, quiet=True)
        g, t = wait_for(lambda g: g.targets("ciayn-val-play") == {"ciayn-test-B"}, 5)
        check(t is not None and g.report["healthy"] and g.report["bypassed"],
              f"B: bypass on -> direct to the current output in {(t or 0) * 1e3:.0f} ms")
        time.sleep(1.0)
        mark("bypass off")
        cr.set_bypass(False, quiet=True)
        # Wait (same 5 s deadline) for the whole path to be restored, not only
        # the player -> gate link: the engine's output must be relinked to the
        # current output and the graph healthy. Waiting on the first link
        # alone could sample the graph while the output link was still being
        # restored (a false failure in an RC3 rerun). A restoration that does
        # not complete within the deadline still fails, with its issues shown.
        g, t = wait_for(lambda g: g.targets("ciayn-val-play") == {"ciayn-audio-sink"}
                        and sink_targets(g, "ciayn-audio-output") == {"ciayn-test-B"}
                        and g.report["healthy"], 5)
        if t is None:
            diag("B bypass off", targets=g.targets("ciayn-val-play"),
                 out_to=sink_targets(g, "ciayn-audio-output"), healthy=g.report["healthy"],
                 bypassed=g.report["bypassed"], issues=g.report["issues"])
        check(t is not None and g.report["healthy"],
              f"B: bypass off -> through CiAYN again in {(t or 0) * 1e3:.0f} ms")

        play.wait(timeout=40)
        mark("playback end")
        time.sleep(0.3)
        procs.cleanup()

        r4 = pv.read_wav_f32(rec)
        a, b = r4[:, 0:2], r4[:, 2:4]
        both = np.abs(a).sum(axis=1) + np.abs(b).sum(axis=1)
        ev = dict(events)
        # M19 port: the stop -> restart and crash -> restart windows are muted
        # by design (were: audio played directly). They are cut out of the
        # continuity check - which keeps its 250 ms limit everywhere else,
        # including the time from the routing being complete to the first
        # processed audio - and must be silent instead.
        muted = [(ev["CiAYN SIGINT"], ev["CiAYN restart"] + (timings["restart"] or 0)),
                 (ev["CiAYN SIGKILL"], ev["restart after crash"] + (timings["restart after crash"] or 0))]
        nz = np.flatnonzero(both)
        lo, hi = (int(nz[0]), int(nz[-1])) if len(nz) else (0, len(both))
        keep = np.ones(len(both), dtype=bool)
        keep[:lo] = keep[hi:] = False
        for m0, m1 in muted:
            keep[int(m0 * RATE):int(m1 * RATE)] = False
        gaps = []
        segs = np.split(np.arange(len(both)), np.flatnonzero(np.diff(keep.astype(int))) + 1)
        for seg in segs:
            if len(seg) and keep[seg[0]]:
                gaps.append(longest_zero_run(both[seg]))
        gap = max(gaps) if gaps else len(both)
        span_s = keep.sum() / RATE
        MEASURED["phase_b_gap_ms"] = gap / RATE * 1e3
        print("    events (s after start): " + ", ".join(f"{e} @{t:.2f}" for e, t in events))
        print(f"    longest silent gap outside the muted stop/crash windows: {gap} samples "
              f"({gap / RATE * 1e3:.1f} ms) over {span_s:.1f} s")
        check(span_s > 10 and gap < int(0.25 * RATE),
              "B: audio stayed on an output throughout, outside the muted stop / crash windows "
              "(longest gap < 250 ms)")
        loud = []
        for m0, m1 in muted:
            # 0.15 s after the event (the engine's last cycle and the
            # recorder's alignment) until the restart was requested.
            w = slice(int((m0 + 0.15) * RATE), int((m1 - (timings["restart"] or 0)) * RATE))
            loud.append(float(np.max(both[w])) if both[w].size else 0.0)
        check(all(x == 0.0 for x in loud),
              f"B (M19): while the engine was stopped / killed, both outputs were exactly silent "
              f"(peaks {loud}) - muted in the gate, never unprocessed")
        both_active = int(np.sum((np.abs(a).sum(axis=1) > 0) & (np.abs(b).sum(axis=1) > 0)))
        MEASURED["both_outputs_ms"] = both_active / RATE * 1e3
        print(f"    samples present on both test outputs at once: {both_active} "
              f"({both_active / RATE * 1e3:.1f} ms)")
        check(both_active < int(0.05 * RATE),
              "B: never audible on two outputs at once (< 50 ms overlap; no doubled playback)")
        MEASURED["timings"] = timings
    finally:
        procs.cleanup()
        gate_remove(binary)          # M19 port: the lingering gate
        # M19 port: the private WirePlumber is stateless and private: there is
        # no default-nodes state file to restore (was: restored and compared).
        # The REAL default output and ~/.local/state/wireplumber are checked
        # unchanged by measure_rig at the end of the run.
        run(["pw-metadata", "0", "-d", "default.configured.audio.sink"])
        for s_ in sinks.values():
            s_.destroy()
        g, t = wait_for(lambda g: g.default_sink() == DEVICE, 5)
        check(t is not None and default_metadata().get("default.configured.audio.sink") is None
              and not gates(g),
              f"B: RESTORED default output = {g.default_sink()} (original {DEVICE}); configured default "
              f"cleared as before; gate removed")


# ---------------------------------------------------------------- phase C

def phase_c(binary, work):
    """The real ciayn-routing CLI on the private stack (M19 port: was a
    transient unit restricted to a test sink with --target-sink; now
    `ciayn-routing enable` with ciayn-test-* units, the test sink being the
    private default output)."""
    print("\n== Phase C: ciayn-routing CLI (ciayn-test-* units on the private stack)")
    procs = Procs()
    sink = None
    mon = measure_rig.link_monitor(RIG)
    try:
        # M19 port: routing follows the default output, so the test sink is
        # the (private) default - in place of --target-sink. It outranks the
        # device stand-in (as phase B's sink A), so it stays the default
        # across the WirePlumber restart of `enable` (the private WirePlumber
        # keeps no state, so a selection made with wpctl would not survive).
        sink = TestSink("ciayn-test-A", 2000)
        wait_for(lambda g: g.default_sink() == "ciayn-test-A", 5)
        default_before = Graph().default_sink()
        rc, out = RIG.enable("neutral")
        g, t = wait_for(lambda g: g.id("ciayn-audio-sink") is not None, 8)
        check(rc == 0 and t is not None,
              f"C: `ciayn-routing enable` started the filter (engine and gate units) "
              f"({out.strip().splitlines()[-1] if out.strip() else ''})")
        # The player keeps its explicit target (the M13 test played to
        # ciayn-test-A): since M19 a target equal to CiAYN's destination is
        # resolved to the gate.
        play = player(procs, "ciayn-val-play", signal_file(work, "c.wav", 12.0, 0, 5), "ciayn-test-A")
        g, t = wait_for(lambda g: "ciayn-audio-sink" in g.targets("ciayn-val-play"), 5)
        rc, out = RIG.cli("status", "--json")
        st = json.loads(out[out.index("{"):]) if "{" in out else {}
        # M19 port: `transient == "active"` -> engine and gate units active.
        units_active = RIG.unit_state() == "active" and RIG.unit_state(RIG.st.gate) == "active"
        diag("C status", rc=rc, units=(RIG.unit_state(), RIG.unit_state(RIG.st.gate)),
             player_targets=g.targets("ciayn-val-play"), status=json.dumps(st)[:900])
        check(t is not None and rc == 0 and st.get("running") and st.get("healthy")
              and units_active and st.get("streams_into_ciayn") == ["ciayn-val-play"]
              and st.get("ciayn_output_to") == ["ciayn-test-A"] and st.get("default_sink") == default_before,
              f"C: `status --json` reports routing active, engine and gate units active, player -> CiAYN -> "
              f"ciayn-test-A, default unchanged")
        rc, out = RIG.enable("neutral")
        rc2, count = second_instance(binary)
        diag("C enable again", rc=rc, out=out.strip()[-300:])
        # M19 port: the message is "already enabled" (was "already running").
        check(rc == 0 and "already enabled" in out and rc2 == 3 and count == 1,
              f"C: `enable` again reports 'already enabled'; a direct second instance exits {rc2} "
              f"(expected 3); {count} CiAYN sink")

        def unit_props():
            r = measure_rig._sctl("show", RIG.engine_unit, "--property=MainPID,NRestarts,ActiveState").stdout
            return dict(l.split("=", 1) for l in r.splitlines() if "=" in l)
        before = unit_props()
        t_kill = time.monotonic()
        os.kill(int(before["MainPID"]), signal.SIGKILL)
        t0 = time.monotonic()
        # M19 port (inverted, fail-closed): was "direct routing in X ms". Now
        # the player stays in the gate while systemd restarts the engine.
        g, t_gone = wait_for(lambda g: g.id("ciayn-audio-output") is None, 5)
        in_gate = g.targets("ciayn-val-play") == {"ciayn-audio-sink"}
        g, t_back = wait_for(lambda g: "ciayn-audio-sink" in g.targets("ciayn-val-play")
                             and sink_targets(g, "ciayn-audio-output") == {"ciayn-test-A"}, 8)
        after = unit_props()
        # M19 port: the engine unit is Type=notify; it is "activating" until
        # the engine reports readiness. The original requirement (active
        # again) is kept, within the original 8 s budget.
        while after.get("ActiveState") != "active" and time.monotonic() - t0 < 8:
            time.sleep(0.1)
            after = unit_props()
        diag("C kill", t_gone=t_gone, in_gate=in_gate, t_back=t_back, before=before, after=after,
             healthy=g.report["healthy"], issues=g.report["issues"], targets=g.targets("ciayn-val-play"),
             out_to=sink_targets(g, "ciayn-audio-output"))
        MEASURED["service_restart_s"] = time.monotonic() - t0
        direct = measure_rig.direct_links(mon, "ciayn-val-play", t_from=t_kill, t_to=time.monotonic())
        check(t_gone is not None and in_gate and not direct and t_back is not None
              and after.get("ActiveState") == "active"
              and after.get("MainPID") not in ("0", before["MainPID"])
              and int(after.get("NRestarts", 0)) == int(before.get("NRestarts", 0)) + 1
              and g.report["healthy"],
              f"C: engine process SIGKILLed -> player muted in the gate (never linked to the output: "
              f"{direct[:2]}), systemd restarted it (NRestarts {after.get('NRestarts')}, "
              f"PID {before['MainPID']} -> {after.get('MainPID')}); routed through CiAYN again "
              f"{MEASURED['service_restart_s']:.1f} s after the crash")

        rc, _ = RIG.cli("bypass", "on")
        g, t = wait_for(lambda g: g.targets("ciayn-val-play") == {"ciayn-test-A"}, 5)
        rc2, out = RIG.cli("status")
        check(rc == 0 and t is not None and "bypassed" in out,
              "C: `bypass on` routes the player directly; status shows 'bypassed'")
        rc, _ = RIG.cli("bypass", "off")
        g, t = wait_for(lambda g: "ciayn-audio-sink" in g.targets("ciayn-val-play"), 5)
        diag("C bypass off", rc=rc, t=t, targets=g.targets("ciayn-val-play"))
        check(rc == 0 and t is not None, "C: `bypass off` routes through CiAYN again")
        RIG.cli("bypass", "on")
        old_main = Graph().id("ciayn-audio-sink")
        rc, out = RIG.cli("disable")
        g, t = wait_for(lambda g: g.id("ciayn-audio-sink") is None
                        and g.targets("ciayn-val-play") == {"ciayn-test-A"}, 8)
        check(rc == 0 and not filters_entries(old_main),
              f"C: `disable` while bypassed leaves no bypass metadata for node {old_main}")
        unit = measure_rig._sctl("show", RIG.engine_unit, "--property=ActiveState,LoadState").stdout
        check(rc == 0 and t is not None and "ActiveState=active" not in unit,
              f"C: `disable` stopped the units; player routed directly in {(t or 0) * 1e3:.0f} ms "
              f"({' '.join(unit.split())})")
        play.wait(timeout=20)
        check(Graph().default_sink() == default_before, f"C: default output unchanged ({default_before})")
    finally:
        RIG.cli("disable")
        procs.cleanup()
        if sink:
            sink.destroy()
        run(["pw-metadata", "0", "-d", "default.configured.audio.sink"])


# ---------------------------------------------------------------- phase D

def phase_d(binary, work):
    """Lost PipeWire server -> exit 1. M19 port of routing_validation.py phase
    D: the private PipeWire of the rig (a ciayn-test-* unit, private runtime
    directory) instead of a minimal daemon; WirePlumber runs, since the engine
    needs its gate."""
    print("\n== Phase D: private PipeWire server killed under ciayn-audio (real PipeWire untouched)")
    pw_unit = RIG.st.pw
    socket_path = os.path.join(RIG.s.runtime, "pipewire-0")
    server_pid = RIG.private_pw_pid()
    reached = RIG.reached_server_pid()
    # M19 port: was "private PipeWire daemon running on its own socket <name>".
    check(RIG.unit_state(pw_unit) == "active" and os.path.exists(socket_path) and server_pid
          and reached == server_pid and os.environ.get("XDG_RUNTIME_DIR") == RIG.s.runtime,
          f"D: private PipeWire server running on its own socket {socket_path} (unit {pw_unit}, pid {server_pid}; "
          f"this process reaches pid {reached}; private runtime directory)")
    log = os.path.join(work, "ciayn_D.log")
    ciayn_p = None
    try:
        # The private environment of this process: PIPEWIRE_RUNTIME_DIR and
        # XDG_RUNTIME_DIR point at the private runtime directory.
        ciayn_p = subprocess.Popen([binary, "--smart"], stdout=open(log, "w"), stderr=subprocess.STDOUT,
                                   preexec_fn=rv.child_setup())
        t0 = time.monotonic()
        connected = False
        while time.monotonic() - t0 < 5 and not connected and ciayn_p.poll() is None:
            text = open(log).read()
            # M19 wording: "Capture (gate monitor)" (was "Capture (sink)").
            connected = ("Capture (gate monitor) stream: connecting" in text
                         and "Playback (output) stream: connecting" in text
                         and "Cannot connect" not in text)
            time.sleep(0.1)
        time.sleep(1.0)
        clients = [o for o in rv.dump() if o.get("type", "").endswith(":Client")
                   and str(o.get("info", {}).get("props", {}).get("application.process.id")) == str(ciayn_p.pid)]
        real_nodes = measure_rig.RealSessionGuard.real_graph_ciayn()
        check(connected and ciayn_p.poll() is None and clients and not real_nodes,
              f"D: ciayn-audio --smart connected to the private server (core connected, streams created; its "
              f"client on the private server carries its pid {ciayn_p.pid}; no CiAYN node in the real graph: "
              f"{real_nodes}) and stays running")
        # M19 port: was daemon.kill() on the throw-away daemon; now SIGKILL to
        # the private PipeWire unit's process only.
        measure_rig._sctl("kill", "-s", "KILL", pw_unit)
        t0 = time.monotonic()
        try:
            rc = ciayn_p.wait(timeout=5)
        except subprocess.TimeoutExpired:
            rc = None
        dt = time.monotonic() - t0
        text = open(log).read()
        MEASURED["server_loss_exit_s"] = dt
        check(rc == 1 and "Lost the connection to the PipeWire server" in text,
              f"D: PipeWire server killed -> ciayn-audio exits with status {rc} after {dt * 1e3:.0f} ms "
              f"(status 1 = failure, so systemd Restart= restarts it)")
    finally:
        if ciayn_p is not None and ciayn_p.poll() is None:
            ciayn_p.kill()
            ciayn_p.wait()
        # The private PipeWire unit restarts (Restart=on-failure); wait for it
        # so the final checks query a running private server.
        t_end = time.monotonic() + 15
        while time.monotonic() < t_end:
            pid = RIG.private_pw_pid()
            if pid and pid != server_pid and os.path.exists(socket_path):
                try:
                    if RIG.reached_server_pid() == pid:
                        break
                except Exception:  # noqa: BLE001
                    pass
            time.sleep(0.2)
        wait_for(lambda g: g.id("Dummy-Driver") is not None, 10)
        gate_remove(binary)


def main():
    global RIG
    if len(sys.argv) < 4:
        print(__doc__)
        return 2
    binary, presets, work = (os.path.abspath(a) for a in sys.argv[1:4])
    os.makedirs(work, exist_ok=True)
    phases = next((a.split("=", 1)[1] for a in sys.argv if a.startswith("--phases=")), "AMBCD")
    signal.signal(signal.SIGTERM, rv._terminate)
    signal.signal(signal.SIGHUP, rv._terminate)
    RIG = measure_rig.Rig(binary, presets, sinks=())
    guardian = rv.Guardian(RIG.guardian_cmds())
    problems = ["not closed"]
    device = None
    try:
        device = TestSink(DEVICE, 1000)
        g, t = wait_for(lambda g: g.default_sink() == DEVICE, 5)
        check(t is not None, f"private stack: the device stand-in {DEVICE} (priority 1000) is the default output")
        if pv.graph_rate() != RATE:
            check(False, f"the private graph runs at {pv.graph_rate()} Hz, expected {RATE}")
            return 1
        try:
            if "A" in phases:
                phase_a(binary, work, 1024)
            if "M" in phases:
                phase_m(binary, work)
            if "B" in phases:
                phase_b(binary, work)
            if "C" in phases:
                phase_c(binary, work)
            if "D" in phases:
                phase_d(binary, work)
        except RuntimeError as e:
            check(False, f"aborted: {e}")
        device.destroy()
        device = None
        wait_for(lambda g: g.id(DEVICE) is None, 5)
        leftovers = [p.get("node.name") for p in Graph().nodes.values()
                     if str(p.get("node.name", "")).startswith(("ciayn-test", "ciayn-val", "ciayn-audio"))]
        check(not leftovers, f"no CiAYN or test nodes left in the private graph ({leftovers})")
    finally:
        if device is not None:
            device.destroy()
        problems = RIG.close()
        guardian.dismiss()
    check(not problems, "real session unchanged (wireplumber/pipewire services, default output, "
          f"~/.config/CiAYN, ~/.config/wireplumber, ~/.local/state/wireplumber); no test units left {problems}")
    print(f"\nmeasured: {json.dumps(MEASURED, default=str)}")
    passed = sum(ok for ok, _ in rv.RESULTS)
    print(f"{passed}/{len(rv.RESULTS)} routing checks passed")
    return 0 if passed == len(rv.RESULTS) else 1


if __name__ == "__main__":
    sys.exit(main())
