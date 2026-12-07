#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Runtime validation of the ciayn-audio PipeWire filter (Milestone 12).

Safe by construction:
  * Nothing is played to speakers: pw-play and pw-record are created with
    node.autoconnect=false and linked only to ciayn-audio / each other with
    pw-link. The default sink and WirePlumber configuration are not touched.
  * Every link and process created here is removed on exit.
  * The graph rate is not changed (the run uses whatever the server runs,
    normally 48 kHz).

Usage: pipewire_validation.py <ciayn-audio binary> <work dir>
Exit status 0 when every check passes.

Test signal (float32 WAV, stereo, graph rate):
  1.0 s silence | 2.0 s noise L/R independent (|x| <= 0.2) | 1.0 s hot
  noise (|x| <= 1.0, 0 dBFS) -- the file ends abruptly on the hot noise so the
  disconnect at end-of-playback is observable.

Runs (each records 2 channels: ch0 = dry reference, ch1 = ciayn output):
  A  neutral, ch0 = play FL, ch1 = ciayn output_FL
  B  neutral, ch0 = play FR, ch1 = ciayn output_FR
  C  demo,    ch0 = play FL, ch1 = ciayn output_FL
"""

import json
import os
import re
import signal
import struct
import subprocess
import sys
import time

import numpy as np

CEILING = 10.0 ** (-1.0 / 20.0)  # -1 dBFS sample peak (both presets)
EXPECTED_LATENCY_48K = 751
RESULTS = []


def check(ok, name):
    RESULTS.append((bool(ok), name))
    print(("[PASS] " if ok else "[FAIL] ") + name, flush=True)


# ---------------------------------------------------------------- WAV I/O

def write_wav_f32(path, data, rate):
    data = np.ascontiguousarray(data, dtype="<f4")
    frames, channels = data.shape
    payload = data.tobytes()
    fmt = struct.pack("<HHIIHH", 3, channels, rate, rate * channels * 4, channels * 4, 32)
    with open(path, "wb") as f:
        f.write(b"RIFF" + struct.pack("<I", 4 + 8 + len(fmt) + 12 + 8 + len(payload)) + b"WAVE")
        f.write(b"fmt " + struct.pack("<I", len(fmt)) + fmt)
        f.write(b"fact" + struct.pack("<II", 4, frames))
        f.write(b"data" + struct.pack("<I", len(payload)) + payload)


def read_wav_f32(path):
    with open(path, "rb") as f:
        blob = f.read()
    if blob[:4] != b"RIFF" or blob[8:12] != b"WAVE":
        raise ValueError("not a WAV file")
    pos, channels, fmt_tag, data = 12, None, None, None
    while pos + 8 <= len(blob):
        cid, size = blob[pos:pos + 4], struct.unpack("<I", blob[pos + 4:pos + 8])[0]
        body = blob[pos + 8:pos + 8 + size]
        if cid == b"fmt ":
            fmt_tag, channels = struct.unpack("<HH", body[:4])
            if fmt_tag == 0xFFFE:  # WAVE_FORMAT_EXTENSIBLE: subformat GUID
                fmt_tag = struct.unpack("<H", body[24:26])[0]
        elif cid == b"data":
            data = body if size != 0xFFFFFFFF else blob[pos + 8:]
            break
        pos += 8 + size + (size & 1)
    if fmt_tag != 3 or data is None:
        raise ValueError("expected IEEE float WAV")
    usable = len(data) - len(data) % (4 * channels)
    return np.frombuffer(data[:usable], dtype="<f4").reshape(-1, channels).astype(np.float64)


# ---------------------------------------------------------------- PipeWire helpers

def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, timeout=10, **kw)


def graph_rate():
    out = run(["pw-metadata", "-n", "settings", "0", "clock.rate"]).stdout
    m = re.search(r"value:'(\d+)'", out)
    return int(m.group(1)) if m else 48000


def ports():
    return set(run(["pw-link", "-o"]).stdout.split()) | set(run(["pw-link", "-i"]).stdout.split())


def wait_for_ports(names, timeout=5.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if set(names) <= ports():
            return True
        time.sleep(0.02)
    return False


def node_info(name):
    for obj in json.loads(run(["pw-dump"]).stdout or "[]"):
        if obj.get("type", "").endswith(":Node") and \
                obj.get("info", {}).get("props", {}).get("node.name") == name:
            return obj
    return None


def link(a, b):
    r = run(["pw-link", a, b])
    return r.returncode == 0


def unlink_all(pairs):
    for a, b in pairs:
        run(["pw-link", "-d", a, b])


def stop(proc, sig=signal.SIGINT, timeout=5.0):
    if proc is None or proc.poll() is not None:
        return proc.returncode if proc else None
    proc.send_signal(sig)
    try:
        return proc.wait(timeout=timeout)
    except subprocess.TimeoutExpired:
        proc.kill()
        return proc.wait()


# ---------------------------------------------------------------- analysis

def find_lag(ref, out, max_lag=8192):
    """Lag (samples) maximising correlation of out against ref."""
    n = len(ref) + len(out)
    size = 1 << (n - 1).bit_length()
    corr = np.fft.irfft(np.fft.rfft(out, size) * np.conj(np.fft.rfft(ref, size)), size)
    lags = corr[:max_lag]
    lag = int(np.argmax(lags))
    norm = np.sqrt(np.dot(ref, ref) * np.dot(out, out))
    return lag, float(lags[lag] / norm) if norm > 0 else 0.0


def analyse(rec, rate, label, neutral, quantum):
    """ch0 = dry reference, ch1 = ciayn output.

    The measured end-to-end delay of ch1 against ch0 is
        DSP latency (751 at 48 kHz) + k * quantum
    where k counts the extra asynchronous graph hops on the processed path:
    pw-play / pw-record are node.async clients, so every link to them is
    link.async and adds one cycle. The dry path has one async hop
    (play -> rec), the processed path two (play -> ciayn -> rec), so k = 1
    is expected here; k = 0 would be a fully synchronous graph.
    """
    ref, out = rec[:, 0], rec[:, 1]
    nz = np.flatnonzero(ref)
    if len(nz) == 0:
        check(False, f"{label}: dry reference was recorded")
        return
    start, end = int(nz[0]), int(nz[-1]) + 1   # actual first/last delivered input frames
    dsp = EXPECTED_LATENCY_48K * rate // 48000
    quiet = int(2.0 * rate) - int(0.05 * rate)        # quiet segment, before limiter look-ahead
    lag, rho = find_lag(ref[start:start + quiet], out[start:start + quiet + 3 * 8192],
                        max_lag=3 * 8192)
    hops = (lag - dsp) / quantum if quantum else float("nan")
    peak = float(np.max(np.abs(out)))
    print(f"    {label}: measured end-to-end delay {lag} samples ({lag / rate * 1e3:.3f} ms) "
          f"= DSP {dsp} + {lag - dsp} graph ({hops:g} x quantum {quantum}); "
          f"correlation {rho:.6f}; output peak {peak:.6f} (ceiling {CEILING:.6f}); "
          f"input peak {float(np.max(np.abs(ref))):.6f}")

    if neutral:
        err = float(np.max(np.abs(out[start + lag:start + lag + quiet] - ref[start:start + quiet])))
        check(lag - dsp in (0, quantum) and err == 0.0,
              f"{label}: output is the exact input delayed by DSP {dsp} + graph {lag - dsp} "
              f"samples (max error {err:g})")
    else:
        d = lag
        err = float(np.max(np.abs(out[start + d:start + d + quiet] - ref[start:start + quiet])))
        check(err > 1e-3, f"{label}: demo output differs from the delayed input (max diff {err:.4f})")
        check(min(abs(lag - dsp), abs(lag - dsp - quantum)) <= 64 and rho > 0.3,
              f"{label}: processed signal correlates with the input near DSP {dsp} (+ graph "
              f"quantum) (lag {lag}, rho {rho:.3f})")

    check(peak <= CEILING * (1.0 + 1e-6), f"{label}: output peak {peak:.6f} <= ceiling {CEILING:.6f}")
    check(np.all(np.isfinite(out)), f"{label}: output is finite")

    # Disconnection: playback ends abruptly on hot noise and pw-play exits,
    # removing its links. With no input the filter must not repeat stale
    # buffers: neutral decays to exact silence, demo (reverb tail) decays.
    after = end + lag + quantum
    tail = out[after:]
    before = out[start + lag:end + lag]
    if neutral:
        check(len(tail) > rate // 10 and np.all(tail == 0.0) and np.any(before != 0.0),
              f"{label}: after the player disconnects the output is exact silence "
              f"({len(tail)} frames checked)")
    else:
        # Fixed windows (independent of when the recording stops):
        # energy 400-500 ms after the last input vs. 0-100 ms after it.
        w = rate // 10
        t0 = end + lag
        e0 = float(np.mean(out[t0:t0 + w] ** 2))
        seg = out[t0 + 4 * w:t0 + 5 * w]
        e1 = float(np.mean(seg ** 2)) if len(seg) == w else float("inf")
        drop = 10 * np.log10(e1 + 1e-30) - 10 * np.log10(e0 + 1e-30)
        check(len(seg) == w and drop < -12.0,
              f"{label}: after the player disconnects the reverb tail decays "
              f"({drop:.1f} dB from 0-100 ms to 400-500 ms; demo decay 1.2 s)")


# ---------------------------------------------------------------- one run

def one_run(binary, work, rate, preset, channel, label, wav):
    rec_path = os.path.join(work, f"rec_{label}.wav")
    log_path = os.path.join(work, f"ciayn_{label}.log")
    procs, links = [], []
    log = open(log_path, "w")
    try:
        ciayn = subprocess.Popen([binary, "--preset", preset], stdout=log, stderr=subprocess.STDOUT)
        procs.append(ciayn)
        rec = subprocess.Popen(
            ["pw-record", "--rate", str(rate), "--channels", "2", "--format", "f32",
             "-P", "{ node.name = ciayn-validation-rec node.autoconnect = false }", rec_path],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        procs.append(rec)
        if not wait_for_ports(["ciayn-audio:input_FL", "ciayn-audio:output_FR",
                               "ciayn-validation-rec:input_FL", "ciayn-validation-rec:input_FR"]):
            check(False, f"{label}: ciayn-audio and recorder ports appeared")
            return None

        # Play the file with the player paused at birth is not possible with
        # pw-play, so the file starts with 1 s of silence; link immediately.
        play = subprocess.Popen(
            ["pw-play", "-P", "{ node.name = ciayn-validation-play node.autoconnect = false }", wav],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        procs.append(play)
        if not wait_for_ports(["ciayn-validation-play:output_FL", "ciayn-validation-play:output_FR"]):
            check(False, f"{label}: player ports appeared")
            return None

        links = [
            ("ciayn-validation-play:output_FL", "ciayn-audio:input_FL"),
            ("ciayn-validation-play:output_FR", "ciayn-audio:input_FR"),
            (f"ciayn-validation-play:output_{channel}", "ciayn-validation-rec:input_FL"),
            (f"ciayn-audio:output_{channel}", "ciayn-validation-rec:input_FR"),
        ]
        ok = all(link(a, b) for a, b in links)
        check(ok, f"{label}: manual links created (play -> ciayn, play {channel} -> rec FL, "
                  f"ciayn {channel} -> rec FR)")

        # pw-top sample while audio flows (xruns, busy time).
        top = run(["pw-top", "-b", "-n", "3"]).stdout if ok else ""
        time.sleep(0.3)
        info = node_info("ciayn-audio")
        latency = info["info"]["params"].get("ProcessLatency", []) if info else []

        play.wait(timeout=30)                      # player ends; its links disappear
        time.sleep(1.0)                            # keep recording the filter's tail
        stop(rec)
        unlink_all(links)
        rc = stop(ciayn)
        time.sleep(0.2)
        gone = node_info("ciayn-audio") is None
        log.flush()
        text = open(log_path).read()

        check(rc == 0 and gone and "Shutdown complete" in text,
              f"{label}: SIGINT shutdown exit 0, node removed from the graph")
        return {"rec": rec_path, "log": text, "top": top, "latency": latency}
    finally:
        unlink_all(links)
        for p in reversed(procs):
            stop(p)
        log.close()


def parse_top(top):
    rows = []
    for line in top.splitlines():
        parts = line.split()
        if len(parts) >= 10 and parts[0] in ("R", "S", "I", "C") and parts[1].isdigit():
            rows.append(parts)
    return rows


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        return 2
    binary, work = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    os.makedirs(work, exist_ok=True)

    rate = graph_rate()
    print(f"Graph rate {rate} Hz (not modified by this test)")

    rng = np.random.default_rng(1234)
    silence = np.zeros((rate, 2))
    quiet = rng.uniform(-0.2, 0.2, size=(2 * rate, 2))
    hot = rng.uniform(-1.0, 1.0, size=(rate, 2))
    sig = np.vstack([silence, quiet, hot])
    wav = os.path.join(work, "test_signal.wav")
    write_wav_f32(wav, sig, rate)

    runs = [("neutral", "FL", "A_neutral_FL"), ("neutral", "FR", "B_neutral_FR"),
            ("demo", "FL", "C_demo_FL")]
    for preset, channel, label in runs:
        print(f"\n== Run {label}: preset {preset}, channel {channel}")
        res = one_run(binary, work, rate, preset, channel, label, wav)
        if res is None:
            continue
        rec = read_wav_f32(res["rec"])
        q = re.search(r"largest cycle (\d+) frames", res["log"])
        analyse(rec, rate, label, preset == "neutral", int(q.group(1)) if q else 0)

        lat = res["latency"]
        reported = lat[0].get("rate") if lat else None
        expected = EXPECTED_LATENCY_48K if rate == 48000 else None
        check(reported is not None and (expected is None or reported == expected),
              f"{label}: node ProcessLatency param reports {reported} samples "
              f"({(reported or 0) / rate * 1e3:.3f} ms)")

        m = re.search(r"Cycles: (\d+) total, (\d+) processed, (\d+) silent \(not ready\), "
                      r"(\d+) silent \(rate mismatch\), (\d+) invalid", res["log"])
        if m:
            total, processed, not_ready, mismatch, invalid = map(int, m.groups())
            print(f"    counters: {m.group(0)}")
            b = re.search(r"Buffers: .*", res["log"])
            if b:
                print(f"    {b.group(0)}")
            check(processed > 0 and mismatch == 0 and invalid == 0,
                  f"{label}: cycles processed ({processed}/{total}), "
                  f"no rate mismatch, no invalid cycles")
        else:
            check(False, f"{label}: counters printed at shutdown")

        rows = [r for r in parse_top(res["top"]) if r[-1] in ("ciayn-audio",) or "Dummy" in r[-1]
                or r[-1].startswith("ciayn-validation")]
        for r in rows:
            print("    pw-top: " + " ".join(r))
        errs = [int(r[8]) for r in rows if r[-1] == "ciayn-audio" and r[8].isdigit()]
        check(len(errs) > 0 and max(errs) == 0, f"{label}: pw-top reports 0 xruns/errors for "
                                                 f"ciayn-audio (ERR samples {errs})")

    passed = sum(1 for ok, _ in RESULTS if ok)
    print(f"\n{passed}/{len(RESULTS)} runtime checks passed")
    return 0 if passed == len(RESULTS) else 1


if __name__ == "__main__":
    sys.exit(main())
