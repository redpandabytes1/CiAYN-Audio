#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Live validation of the runtime control API (Milestone 15).

Usage: control_validation.py <ciayn-audio binary> <tools/ciayn-ctl> <work dir>
Needs numpy (analysis). Exit status 0 when every check passes.

M19: run it through tests/live/run_private.py, which points every PipeWire
client of this script at a private PipeWire + WirePlumber and verifies the
real session is unchanged afterwards:
  tests/live/run_private.py --engine build/bin/ciayn-audio \
      --presets build/bin/ciayn-presets -- tools/control_validation.py \
      build/bin/ciayn-audio tools/ciayn-ctl <work dir>
Phase M (smart mode creates CiAYN's lingering gate) runs only there; run
directly, it is reported as NOT RUN (a failed check).

Safe by construction (same rules as the M12/M13 validations):
  * The manual filter (no media.class, no autoconnect) is used for the
    measurements; pw-play / pw-record are created with node.autoconnect =
    false and state.restore-* = false and linked only with pw-link. No test
    audio reaches a real device; nothing is persisted.
  * The smart-mode check uses a temporary null sink ciayn-test-ctl (owned by
    a pw-cli child) as --smart-target, so no other stream is affected, and a
    private XDG_RUNTIME_DIR (PIPEWIRE_RUNTIME_DIR keeps the real server), so
    the default control socket directory is created only under the work dir.
  * The default output is recorded before and verified after; the graph rate
    and quantum are not changed. Every child dies with this script.

Phases
  L  live parameters on a playing signal (one 69 s file):
       sine 440 Hz: EQ +6 dB crossfade and limiter ceiling ramp, click metric;
       noise bursts: transfer function flat -> EQ bell within 0.3 dB, width 0
       -> L == R, reverb wet -> tail in the gaps, wet 0 -> gaps silent again;
       continuous noise: reconfigure limiter.lookahead_ms (gap vs reported
       duration, ProcessLatency, delay +240 samples, same PID), then 8 clients
       hammering set_parameters for 20 s: 0 xruns, 0 invalid / silent cycles,
       and the audio thread's syscall set and context switches per cycle
       unchanged (sampled from /proc; strace is not required).
  S  suspended graph: a set is pending while nothing plays and applied on the
     first cycle after playback resumes.
  R  robustness: malformed requests, 9th client, modes 0700/0600, SIGTERM
     (socket removed, lock kept), SIGKILL (stale socket replaced on restart),
     insecure / in-use --control-socket paths exit 2 / 3 before any node.
  M  smart mode (targeted at ciayn-test-ctl) with the default socket path.
"""

import json
import os
import re
import signal
import socket
import stat
import subprocess
import sys
import threading
import time

import importlib.machinery
import importlib.util

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))


def _load(name, path):
    loader = importlib.machinery.SourceFileLoader(name, path)
    spec = importlib.util.spec_from_loader(name, loader)
    module = importlib.util.module_from_spec(spec)
    loader.exec_module(module)
    return module


rv = _load("routing_validation", os.path.join(HERE, "routing_validation.py"))
pv = rv.pv
NOSTATE = rv.NOSTATE
RESULTS = []
MEASURED = {}


def check(ok, name):
    RESULTS.append((bool(ok), name))
    print(("[PASS] " if ok else "[FAIL] ") + name, flush=True)
    return ok


# ---------------------------------------------------------------- control client

class Conn:
    def __init__(self, path, timeout=10.0):
        self.s = socket.socket(socket.AF_UNIX)
        self.s.settimeout(timeout)
        self.s.connect(path)
        self.buf = b""
        self.n = 0

    def line(self):
        while b"\n" not in self.buf:
            c = self.s.recv(65536)
            if not c:
                return None
            self.buf += c
        line, self.buf = self.buf.split(b"\n", 1)
        return json.loads(line)

    def req(self, cmd, **kw):
        self.n += 1
        o = {"v": 1, "id": self.n, "cmd": cmd}
        o.update(kw)
        self.s.sendall((json.dumps(o) + "\n").encode())
        return self.line()

    def set(self, allow=False, **params):
        changes = [{"param": k.replace("__", "."), "value": v} for k, v in params.items()]
        return self.req("set_parameters", changes=changes, allow_reconfigure=allow)

    def status(self):
        return self.req("get_status")["result"]

    def wait(self, ticket, timeout=5.0):
        end = time.monotonic() + timeout
        while True:
            t = self.req("get_ticket", ticket=ticket)["result"]
            if t["state"] != "pending" or time.monotonic() > end:
                return t
            time.sleep(0.02)

    def close(self):
        self.s.close()


def settle(c, r, timeout=5.0):
    """The terminal ticket of a set/load response (waits past 250 ms)."""
    if not r or not r.get("ok"):
        return r
    t = r["result"]
    return t if t["state"] != "pending" else c.wait(t["ticket"], timeout)


def wait_socket(path, proc, timeout=8.0):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if proc.poll() is not None:
            return False
        if os.path.exists(path):
            try:
                Conn(path, 2).close()
                return True
            except OSError:
                pass
        time.sleep(0.05)
    return False


# ---------------------------------------------------------------- signal + analysis

RATE = 48000
SINE_AT, SINE_END, BURST_END, END = 1.0, 9.0, 29.0, 69.0


def make_signal(path):
    rng = np.random.default_rng(15)
    n = int(END * RATE)
    x = np.zeros((n, 2))
    t = np.arange(n) / RATE
    a, b = int(SINE_AT * RATE), int(SINE_END * RATE)
    x[a:b, 0] = x[a:b, 1] = 0.3 * np.sin(2 * np.pi * 440.0 * (t[a:b] - SINE_AT))
    c = int(BURST_END * RATE)
    noise = rng.uniform(-0.1, 0.1, size=(n - b, 2))
    x[b:] = noise
    gate = ((t[b:c] - SINE_END) % 1.0) < 0.5
    x[b:c] *= gate[:, None]
    pv.write_wav_f32(path, x, RATE)
    return x


def bell_db(f, bands):
    db = 0.0
    for fc, g, bw in bands:
        sigma = bw / (2.0 * np.sqrt(2.0 * np.log(2.0)))   # FWHM in octaves
        db += g * np.exp(-0.5 * (np.log2(f / fc) / sigma) ** 2)
    return db


def transfer_db(x, y, freqs, nfft=8192):
    """|H| in dB at freqs from Welch cross / auto spectra (y already aligned)."""
    win = np.hanning(nfft)
    sxx = np.zeros(nfft // 2 + 1)
    sxy = np.zeros(nfft // 2 + 1, dtype=complex)
    for s in range(0, len(x) - nfft, nfft // 2):
        X = np.fft.rfft(x[s:s + nfft] * win)
        Y = np.fft.rfft(y[s:s + nfft] * win)
        sxx += np.abs(X) ** 2
        sxy += Y * np.conj(X)
    f = np.fft.rfftfreq(nfft, 1.0 / RATE)
    out = []
    for fc in freqs:
        sel = (f > fc * 2 ** (-1 / 24)) & (f < fc * 2 ** (1 / 24)) & (sxx > 0)
        out.append(20 * np.log10(np.abs(np.mean(sxy[sel] / sxx[sel]))))
    return out


def d2peak(x):
    return float(np.max(np.abs(x[2:] - 2 * x[1:-1] + x[:-2]))) if len(x) > 3 else 0.0


# ---------------------------------------------------------------- RT thread audit

def data_thread(pid):
    for tid in os.listdir(f"/proc/{pid}/task"):
        try:
            comm = open(f"/proc/{pid}/task/{tid}/comm").read().strip()
        except OSError:
            continue
        if comm.startswith("data-loop"):
            return int(tid)
    return None


def sample_rt(pid, tid, seconds):
    """Syscall numbers seen while the audio thread waits, voluntary context
    switches and the number of processed cycles over `seconds`."""
    seen = {}
    def vcs():
        for line in open(f"/proc/{pid}/task/{tid}/status"):
            if line.startswith("voluntary_ctxt_switches"):
                return int(line.split()[1])
        return 0
    v0 = vcs()
    end = time.monotonic() + seconds
    samples = 0
    while time.monotonic() < end:
        try:
            first = open(f"/proc/{pid}/task/{tid}/syscall").read().split()[0]
        except (OSError, IndexError):
            first = "?"
        seen[first] = seen.get(first, 0) + 1
        samples += 1
        time.sleep(0.0005)
    return seen, vcs() - v0, samples


SYSCALLS = {"0": "read", "1": "write", "7": "poll", "202": "futex", "232": "epoll_wait",
            "281": "epoll_pwait", "271": "ppoll", "441": "epoll_pwait2", "running": "(running)"}


# ---------------------------------------------------------------- phase L + S + R

def manual_ciayn(procs, binary, sock, log, preset="neutral"):
    p = procs.start([binary, "--preset", preset, "--control-socket", sock], log)
    ok = pv.wait_for_ports(["ciayn-audio:input_FL", "ciayn-audio:output_FR"]) and wait_socket(sock, p)
    return p, ok


def player(procs, name, wav):
    p = procs.start(["pw-play", "-P", f"{{ node.name = {name} node.autoconnect = false {NOSTATE} }}", wav])
    pv.wait_for_ports([f"{name}:output_FL", f"{name}:output_FR"])
    return p


def phase_l(binary, tool, work):
    print("\n== Phase L: live parameters on a playing signal ==", flush=True)
    sockdir = os.path.join(work, "ctl")
    os.makedirs(sockdir, mode=0o700, exist_ok=True)
    os.chmod(sockdir, 0o700)
    sock = os.path.join(sockdir, "control.sock")
    wav = os.path.join(work, "control_signal.wav")
    rec_path = os.path.join(work, "control_rec.wav")
    sig = make_signal(wav)
    procs = rv.Procs()
    try:
        cia, ok = manual_ciayn(procs, binary, sock, os.path.join(work, "ciayn_L.log"))
        if not check(ok, "ciayn-audio (manual filter) started with --control-socket"):
            return
        pid = cia.pid
        st_sock, st_dir = os.stat(sock), os.stat(sockdir)
        check(stat.S_ISSOCK(st_sock.st_mode) and stat.S_IMODE(st_sock.st_mode) == 0o600
              and stat.S_IMODE(st_dir.st_mode) == 0o700 and stat.S_IMODE(os.stat(sock + ".lock").st_mode) == 0o600,
              "socket 0600, lock 0600, directory 0700")
        c = Conn(sock)
        h = c.req("hello")["result"]
        check(h["mode"] == "manual" and h["capabilities"]["eq_live"], "hello: mode manual, live EQ available")

        # Not linked yet: no cycles. A set is pending, then applied once audio flows.
        early = c.set(limiter__ceiling_db=0.0)["result"]
        check(early["state"] == "pending", "before any audio cycle: set_parameters answers pending")

        procs.start(["pw-record", "--channels", "3", "--channel-map", "AUX0,AUX1,AUX2", "--format", "f32",
                     "-P", f"{{ node.name = ciayn-val-ctlrec node.autoconnect = false {NOSTATE} }}", rec_path])
        pv.wait_for_ports([f"ciayn-val-ctlrec:input_AUX{i}" for i in range(3)])
        play = player(procs, "ciayn-val-ctlplay", wav)
        links_ok = procs.link("ciayn-val-ctlplay:output_FL", "ciayn-val-ctlrec:input_AUX0")
        links_ok &= procs.link("ciayn-audio:output_FL", "ciayn-val-ctlrec:input_AUX1")
        links_ok &= procs.link("ciayn-audio:output_FR", "ciayn-val-ctlrec:input_AUX2")
        links_ok &= procs.link("ciayn-val-ctlplay:output_FL", "ciayn-audio:input_FL")
        links_ok &= procs.link("ciayn-val-ctlplay:output_FR", "ciayn-audio:input_FR")
        t0 = time.monotonic()
        check(links_ok, "manual links: player -> ciayn-audio -> recorder (no device involved)")
        t = c.wait(early["ticket"], 5)
        check(t["state"] == "applied", "first cycles: the early request is applied")

        def at(sec):
            d = t0 + sec - time.monotonic()
            if d > 0:
                time.sleep(d)

        events = {}

        def do(name, sec, **kw):
            at(sec)
            events[name] = time.monotonic() - t0
            allow = kw.pop("allow", False)
            r = c.set(allow, **kw)
            return settle(c, r)

        ok_states = []
        ok_states.append(do("eq440", 3.0, equalizer__bands=[{"frequency_hz": 440, "gain_db": 6, "bandwidth_octaves": 1}]))
        ok_states.append(do("ceiling", 6.0, limiter__ceiling_db=-10.0))
        ok_states.append(do("eqflat", 8.6, equalizer__bands=[]))
        ok_states.append(do("ceil0", 8.7, limiter__ceiling_db=0.0))
        ok_states.append(do("eq1k", 13.0, equalizer__bands=[{"frequency_hz": 1000, "gain_db": 6, "bandwidth_octaves": 1}]))
        ok_states.append(do("width0", 17.0, surround__width=0.0))
        ok_states.append(do("width1", 20.4, surround__width=1.0))
        ok_states.append(do("wet", 20.5, reverb__wet=0.3))
        ok_states.append(do("wet0", 26.0, reverb__wet=0.0))
        check(all(s and s.get("state") == "applied" for s in ok_states),
              "every live change applied (sine, EQ, ceiling, width, reverb wet): "
              + ", ".join(str((s or {}).get("state") or (s or {}).get("error", {}).get("code")) for s in ok_states))

        # Reconfigure (latency change) on continuous noise.
        lat_before = c.status()["latency_samples"]
        at(30.0)
        events["reconf"] = time.monotonic() - t0
        r = c.set(True, limiter__lookahead_ms=10.0)
        rt = settle(c, r)
        time.sleep(0.2)   # the next timer tick publishes the new ProcessLatency
        st = c.status()
        MEASURED["quantum"] = st["max_cycle_frames"]
        info = pv.node_info("ciayn-audio")
        pl = info["info"]["params"].get("ProcessLatency", []) if info else []
        check(rt and rt["state"] == "applied" and rt["latency_samples"] == lat_before + 240
              and st["latency_samples"] == lat_before + 240,
              f"reconfigure lookahead 5 -> 10 ms: applied, latency {lat_before} -> {st['latency_samples']} samples")
        check(any(p.get("rate") == lat_before + 240 for p in pl), "new ProcessLatency published on the node")
        check(cia.poll() is None and cia.pid == pid, "same process (PID unchanged) through the reconfiguration")
        MEASURED["reconfigure_ms"] = st["reconfigure"].get("last_ms")

        # RT thread baseline (no control traffic), then the hammer.
        tid = data_thread(pid)
        at(31.5)
        base = sample_rt(pid, tid, 3.0) if tid else ({}, 0, 0)
        st0 = c.status()
        cb0 = st0["counters"]["processed"]
        top_before = rv.top_rows()

        stop_hammer = threading.Event()
        counts = {"ok": 0, "err": 0, "states": {}}
        lock = threading.Lock()

        def hammer(k):
            cc = Conn(sock)
            i = 0
            while not stop_hammer.is_set():
                i += 1
                v = [("surround.width", 0.8 + 0.4 * ((i * 7 + k) % 10) / 10),
                     ("limiter.release_ms", 50 + (i % 20) * 10),
                     ("clarity.attack_ms", 2 + (i % 10))][i % 3]
                r = cc.req("set_parameters", changes=[{"param": v[0], "value": v[1]}])
                with lock:
                    if r and r.get("ok"):
                        counts["ok"] += 1
                        s = r["result"]["state"]
                        counts["states"][s] = counts["states"].get(s, 0) + 1
                    else:
                        counts["err"] += 1
            cc.close()

        at(34.0)
        cb_h0 = c.status()["counters"]["processed"]
        th = [threading.Thread(target=hammer, args=(k,)) for k in range(7)]   # + c = 8 clients
        h_start = time.monotonic()
        for x in th:
            x.start()
        time.sleep(6.0)
        during = sample_rt(pid, tid, 3.0) if tid else ({}, 0, 0)
        time.sleep(max(0.0, 20.0 - (time.monotonic() - h_start)))
        stop_hammer.set()
        for x in th:
            x.join()
        h_secs = time.monotonic() - h_start
        st1 = c.status()
        top_after = rv.top_rows()
        n_h = counts["ok"] + counts["err"]
        MEASURED["hammer_rate"] = n_h / h_secs
        cyc = st1["counters"]["processed"] - cb_h0
        MEASURED["hammer_per_cycle"] = n_h / max(1, cyc)
        check(counts["err"] == 0 and counts["ok"] > 0,
              f"hammer: {n_h} set_parameters in {h_secs:.1f} s from 7 clients ({n_h / h_secs:.0f}/s, "
              f"{n_h / max(1, cyc):.1f} per cycle), all accepted; states {counts['states']}")
        cdiff = {k: st1["counters"][k] - st0["counters"][k] for k in st0["counters"]}
        check(cdiff["invalid_duration"] == 0 and cdiff["not_ready"] == 0 and cdiff["rate_mismatch"] == 0
              and cdiff["processed"] == cdiff["callbacks"],
              f"hammer: every cycle processed (0 invalid, 0 silent); {cdiff['processed']} cycles")
        errs = [int(r[8]) for r in top_after if r[-1] == "ciayn-audio" and r[8].isdigit()]
        errs0 = [int(r[8]) for r in top_before if r[-1] == "ciayn-audio" and r[8].isdigit()]
        for r_ in top_after:
            print("    pw-top: " + " ".join(r_))
        check(errs and errs0 and errs[0] - errs0[0] == 0, "hammer: pw-top reports no new xruns/errors on ciayn-audio")
        if tid:
            bs, bv, bn = base
            ds, dv, dn = during
            name = lambda d: sorted(SYSCALLS.get(k, k) for k in d)
            cyc_b = 3.0 * RATE / 1024
            print(f"    audio thread {tid}: idle-set {name(bs)} ({bn} samples), hammer-set {name(ds)} ({dn} samples)")
            print(f"    voluntary context switches: {bv} / 3 s idle, {dv} / 3 s hammer (~{cyc_b:.0f} cycles)")
            check(set(ds) <= set(bs) | {"running"},
                  "audio thread syscall set unchanged by control traffic (sampled /proc/<tid>/syscall)")
            check(abs(dv - bv) <= max(5, 0.1 * bv),
                  "audio thread voluntary context switches per cycle unchanged by control traffic")
        else:
            check(False, "audio data thread found for the syscall audit")

        play.wait(timeout=60)
        time.sleep(1.0)
        for a, b in list(procs.links):
            rv.run(["pw-link", "-d", a, b])
        procs.links = []
        # Stop the recorder (SIGINT) to finalise the file.
        for p in procs.items:
            if p is not cia and p.poll() is None:
                p.send_signal(signal.SIGINT)
                p.wait(timeout=5)

        analyse_l(work, rec_path, sig, events)
        phase_s(c, procs, cia, work)
        c.close()
        phase_r_shutdown(cia, sock)
    finally:
        procs.cleanup()


def analyse_l(work, rec_path, sig, events):
    rec = pv.read_wav_f32(rec_path)
    dry, outl, outr = rec[:, 0], rec[:, 1], rec[:, 2]
    onset = int(np.argmax(np.abs(dry) > 0.005))
    off = onset - int(SINE_AT * RATE) - 1     # rec index = file index + off
    ref = sig[:, 0]
    lag, rho = pv.find_lag(ref[int(9.5 * RATE):int(12.5 * RATE)], outl[int(9.5 * RATE) + off:int(12.5 * RATE) + off + 8192])
    MEASURED["lag_before"] = lag
    R = lambda s: int(s * RATE) + off
    print(f"    recording: {len(rec) / RATE:.1f} s, file offset {off} samples, output lag {lag} samples", flush=True)

    def seg(x, a, b):
        """Output segment for file times [a, b): shifted by the output delay."""
        return x[max(0, R(a) + lag):max(0, R(b) + lag)]

    # Sine: EQ +6 dB at 440 Hz, then ceiling -16 dB.
    e = events["eq440"]
    amp0, amp1 = np.max(np.abs(seg(outl, e - 1.2, e - 0.3))), np.max(np.abs(seg(outl, e + 0.5, e + 2.0)))
    gain = 20 * np.log10(amp1 / amp0)
    check(abs(gain - 6.0) < 0.3, f"EQ +6 dB at 440 Hz on a sine: measured {gain:+.2f} dB")
    click = d2peak(seg(outl, e - 0.2, e + 0.4)) / max(d2peak(seg(outl, e - 1.0, e - 0.3)), d2peak(seg(outl, e + 0.5, e + 1.2)))
    check(click <= 1.5, f"EQ crossfade on a sine: no click (transition {click:.2f}x steady second difference)")
    e = events["ceiling"]
    pk = np.max(np.abs(seg(outl, e + 0.3, events["eqflat"] - 0.2)))
    check(pk <= 10 ** (-10 / 20) + 1e-6, f"ceiling -10 dB: output peak {20 * np.log10(pk):.2f} dBFS after the 50 ms ramp")
    click = d2peak(seg(outl, e - 0.2, e + 0.4)) / max(d2peak(seg(outl, e - 1.0, e - 0.3)), d2peak(seg(outl, e + 0.5, e + 1.2)))
    check(click <= 1.5, f"ceiling ramp on a sine: no click ({click:.2f}x steady)")

    # Noise bursts: transfer function, width, reverb tail.
    x = ref
    ylag = np.roll(outl, -(lag + off))[:len(x)]
    fr = [250.0, 1000.0, 4000.0]
    base = transfer_db(x[int(9.5 * RATE):int(12.6 * RATE)], ylag[int(9.5 * RATE):int(12.6 * RATE)], fr)
    check(max(abs(v) for v in base) < 0.3, "baseline transfer function flat (250 Hz / 1 kHz / 4 kHz: "
          + ", ".join(f"{v:+.2f}" for v in base) + " dB)")
    e = events["eq1k"]
    eq = transfer_db(x[int((e + 0.6) * RATE):int(16.9 * RATE)], ylag[int((e + 0.6) * RATE):int(16.9 * RATE)], fr)
    want = [bell_db(f, [(1000, 6, 1)]) for f in fr]
    check(all(abs(a - b) < 0.3 for a, b in zip(eq, want)),
          "EQ 1 kHz +6 dB / 1 oct: " + ", ".join(f"{a:+.2f} (req {b:+.2f})" for a, b in zip(eq, want)) + " dB")
    MEASURED["eq_error_db"] = max(abs(a - b) for a, b in zip(eq, want))
    corr = lambda a, b: float(np.corrcoef(a, b)[0, 1])
    c0 = corr(seg(outl, 9.5, 12.5), seg(outr, 9.5, 12.5))
    # (the transfer function above uses the dry reference aligned by `lag`)
    e = events["width0"]
    c1 = corr(seg(outl, e + 0.5, events["width1"] - 0.2), seg(outr, e + 0.5, events["width1"] - 0.2))
    check(abs(c0) < 0.1 and c1 > 0.999, f"surround.width 0: L/R correlation {c0:+.3f} -> {c1:+.4f} (mono)")

    def gap_rms(a, b):
        vals = []
        k0 = int(np.ceil(a - SINE_END))
        for k in range(k0, int(b - SINE_END)):
            s = SINE_END + k + 0.55
            if s + 0.4 > b:
                break
            vals.append(np.sqrt(np.mean(seg(outl, s, s + 0.4) ** 2)))
        return max(vals) if vals else 0.0, min(vals) if vals else 0.0
    g0 = gap_rms(9.5, 12.5)[0]
    gw = gap_rms(events["wet"] + 0.6, events["wet0"] - 0.1)[1]
    gz = gap_rms(events["wet0"] + 0.5, BURST_END)[0]
    check(g0 < 1e-6 and gw > 1e-3 and gz < 1e-6,
          f"reverb: gaps silent ({g0:.1e}), wet 0.3 -> tail in every gap (min RMS {gw:.1e}), wet 0 -> silent ({gz:.1e})")

    # Reconfigure: silent gap and delay.
    e = events["reconf"]
    zr = rv.longest_zero_run(seg(outl, e - 0.5, e + 0.8))
    ms = MEASURED.get("reconfigure_ms") or 0.0
    q = MEASURED.get("quantum") or 1024
    cycles = int(np.ceil(ms / (q / RATE * 1000)))
    # Silent cycles while the chain is re-prepared, plus the refill of the
    # new processing delay (the chain restarts from zero state).
    bound = cycles * q + 991
    MEASURED["reconfigure_gap"] = zr
    check(0 < zr <= bound, f"reconfigure gap {zr} samples ({zr / RATE * 1000:.1f} ms) <= {cycles} silent "
          f"cycle(s) of {q} for the reported {ms:.1f} ms + 991 samples of new latency refill")
    lag2, _ = pv.find_lag(ref[int(31 * RATE):int(33 * RATE)], outl[R(31):R(33) + 8192])
    check(lag2 - lag == 240, f"output delay grew by exactly 240 samples ({lag} -> {lag2})")


def phase_s(c, procs, cia, work):
    print("\n== Phase S: suspended graph ==", flush=True)
    time.sleep(0.6)
    st = c.status()
    check(st["state"] == "suspended", f"nothing linked: status '{st['state']}'")
    a = c.set(limiter__ceiling_db=-3.0)["result"]
    time.sleep(1.5)
    t = c.req("get_ticket", ticket=a["ticket"])["result"]
    seq = c.status()["applied_seq"]
    check(a["state"] == "pending" and t["state"] == "pending", "suspended: response pending, still pending after 1.5 s")
    wav = os.path.join(work, "short_noise.wav")
    pv.write_wav_f32(wav, np.random.default_rng(3).uniform(-0.1, 0.1, size=(RATE * 2, 2)), RATE)
    play = player(procs, "ciayn-val-ctlplay2", wav)
    rec = os.path.join(work, "short_rec.wav")
    rv.recorder_aux(procs, "ciayn-val-ctlrec2", rec, ["ciayn-audio:output_FL", "ciayn-audio:output_FR"])
    procs.link("ciayn-val-ctlplay2:output_FL", "ciayn-audio:input_FL")
    procs.link("ciayn-val-ctlplay2:output_FR", "ciayn-audio:input_FR")
    t = c.wait(a["ticket"], 3.0)
    check(t["state"] == "applied" and c.status()["applied_seq"] > seq,
          "playback resumed: applied on the first cycles (applied_seq advanced only now)")
    play.wait(timeout=10)


def phase_r_shutdown(cia, sock):
    print("\n== Phase R: shutdown of the live instance ==", flush=True)
    ino = os.stat(sock + ".lock").st_ino
    cia.send_signal(signal.SIGTERM)
    rc = cia.wait(timeout=10)
    check(rc == 0 and not os.path.exists(sock) and os.path.exists(sock + ".lock")
          and os.stat(sock + ".lock").st_ino == ino and pv.node_info("ciayn-audio") is None,
          "SIGTERM: exit 0, node gone, socket removed, lock file kept (same inode)")


def phase_r(binary, tool, work):
    print("\n== Phase R: robustness ==", flush=True)
    sockdir = os.path.join(work, "ctl")
    sock = os.path.join(sockdir, "control.sock")
    procs = rv.Procs()
    try:
        cia, ok = manual_ciayn(procs, binary, sock, os.path.join(work, "ciayn_R.log"))
        check(ok, "restart with the same socket path (lock file reused)")
        c = Conn(sock)
        r = c.s.sendall(b"{nope\n") or c.line()
        check(r and r["error"]["code"] == "bad_request", "malformed request: bad_request, connection kept")
        check(c.req("hello")["ok"], "connection usable after a malformed request")
        others = [Conn(sock) for _ in range(7)]
        for o in others:
            o.req("hello")
        ninth = Conn(sock)
        r = ninth.line()
        check(r is not None and r["error"]["code"] == "busy", "9th client refused (busy)")
        for o in others + [ninth]:
            o.close()
        r = subprocess.run([sys.executable, "-I", tool, "--socket", sock, "status"], capture_output=True, text=True,
                           timeout=10)
        check(r.returncode == 0 and "state:" in r.stdout, "tools/ciayn-ctl status against the live engine")
        r = subprocess.run([binary, "--control-socket", sock], capture_output=True, text=True, timeout=10)
        check(r.returncode == 3 and "in use" in r.stderr.lower(), "second instance, same socket: exit 3 before any node")
        c.close()
        cia.kill()
        cia.wait()
        rv.wait_for(lambda g: g.id("ciayn-audio") is None, 5)
        check(os.path.exists(sock), "SIGKILL leaves a stale socket")
        r = subprocess.run([sys.executable, "-I", tool, "--socket", sock, "status"], capture_output=True, text=True,
                           timeout=10)
        check(r.returncode == 3, "ciayn-ctl against the stale socket: exit 3 (engine not running)")
        cia2, ok = manual_ciayn(procs, binary, sock, os.path.join(work, "ciayn_R2.log"))
        check(ok and Conn(sock).req("hello")["ok"], "restart after SIGKILL: stale socket replaced, serving")
        cia2.send_signal(signal.SIGTERM)
        cia2.wait(timeout=10)
        wide = os.path.join(work, "wide")
        os.makedirs(wide, exist_ok=True)
        os.chmod(wide, 0o777)
        r = subprocess.run([binary, "--control-socket", os.path.join(wide, "c.sock")], capture_output=True, text=True,
                           timeout=10)
        check(r.returncode == 2 and pv.node_info("ciayn-audio") is None and not os.path.exists(os.path.join(wide, "c.sock")),
              "world-writable socket directory: exit 2, no node, nothing created")
        r = subprocess.run([binary, "--control-socket", "relative.sock"], capture_output=True, text=True, timeout=10)
        check(r.returncode == 2, "relative --control-socket path: exit 2")
    finally:
        procs.cleanup()


def phase_m(binary, work):
    print("\n== Phase M: smart mode, default socket path (private XDG_RUNTIME_DIR) ==", flush=True)
    # M19: `ciayn-audio --smart` creates CiAYN's lingering gate (a smart
    # filter sink that outlives the engine by design), which must never be
    # left on the real session. This phase therefore runs only on a private
    # PipeWire + WirePlumber: tests/live/run_private.py runs this whole
    # script there and sets CIAYN_VALIDATION_PRIVATE_PIPEWIRE=1 (with
    # PIPEWIRE_RUNTIME_DIR pointing at the private server).
    if os.environ.get("CIAYN_VALIDATION_PRIVATE_PIPEWIRE") != "1":
        check(False, "smart-mode phase NOT RUN: it needs a private PipeWire - run this script through "
              "tests/live/run_private.py")
        return
    if not rv.startup_guard():
        check(False, "no leftovers before the smart-mode phase")
        return
    xdg = os.path.join(work, "xdg")
    os.makedirs(xdg, mode=0o700, exist_ok=True)
    os.chmod(xdg, 0o700)
    real = os.environ.get("XDG_RUNTIME_DIR", f"/run/user/{os.getuid()}")
    env = dict(os.environ, XDG_RUNTIME_DIR=xdg, PIPEWIRE_RUNTIME_DIR=os.environ.get("PIPEWIRE_RUNTIME_DIR", real))
    sock = os.path.join(xdg, "ciayn-audio", "control.sock")
    sink = rv.TestSink("ciayn-test-ctl", 1)
    procs = rv.Procs()
    try:
        log = os.path.join(work, "ciayn_M.log")
        out = open(log, "w")
        p = subprocess.Popen([binary, "--smart", "--preset", "neutral", "--smart-target",
                              json.dumps({"node.name": "ciayn-test-ctl"})], env=env, stdout=out,
                             stderr=subprocess.STDOUT, preexec_fn=rv.child_setup())
        procs.items.append(p)
        ok = wait_socket(sock, p)
        mode = stat.S_IMODE(os.stat(os.path.dirname(sock)).st_mode) if ok else None
        check(ok and mode == 0o700, "smart mode: default socket created in $XDG_RUNTIME_DIR/ciayn-audio (0700)")
        if not ok:
            return
        c = Conn(sock)
        check(c.req("hello")["result"]["mode"] == "smart", "hello: mode smart")
        wav = os.path.join(work, "smart_noise.wav")
        pv.write_wav_f32(wav, np.random.default_rng(5).uniform(-0.1, 0.1, size=(RATE * 4, 2)), RATE)
        rv.player(procs, "ciayn-val-ctlsmart", wav, target="ciayn-test-ctl")
        time.sleep(0.5)
        t = settle(c, c.set(surround__width=1.2))
        check(t and t["state"] == "applied", "smart mode: live set applied while a stream plays through the filter")
        t = settle(c, c.set(True, reverb__pre_delay_ms=20.0))
        check(t and t["state"] == "applied", "smart mode: reconfigure applied")
        c.close()
        p.send_signal(signal.SIGTERM)
        rc = p.wait(timeout=10)
        check(rc == 0 and not os.path.exists(sock) and os.path.exists(sock + ".lock"),
              "smart mode SIGTERM: exit 0, socket removed, lock kept")
    finally:
        procs.cleanup()
        sink.destroy()


def main():
    if len(sys.argv) != 4:
        print(__doc__)
        return 2
    binary, tool, work = (os.path.abspath(a) for a in sys.argv[1:4])
    os.makedirs(work, exist_ok=True)
    signal.signal(signal.SIGTERM, rv._terminate)
    signal.signal(signal.SIGHUP, rv._terminate)
    global RATE
    RATE = pv.graph_rate()
    if not rv.startup_guard():
        return 1
    default_before = rv.Graph().default_sink()
    meta_before = rv.default_metadata()
    print(f"graph rate {RATE} Hz; default output: {default_before}")
    try:
        phase_l(binary, tool, work)
        phase_r(binary, tool, work)
        phase_m(binary, work)
    finally:
        after = rv.Graph().default_sink()
        check(after == default_before and rv.default_metadata() == meta_before,
              f"default output unchanged ({after})")
    print("\nMeasured: " + json.dumps(MEASURED))
    failed = [n for ok, n in RESULTS if not ok]
    print(f"\n{len(RESULTS) - len(failed)}/{len(RESULTS)} checks passed.")
    return 0 if not failed else 1


if __name__ == "__main__":
    sys.exit(main())
