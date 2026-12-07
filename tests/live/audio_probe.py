# SPDX-License-Identifier: GPL-3.0-or-later
"""Shared probes for the M19 private-stack tests (standard library only).

* the CiAYN gate (prototype of `ciayn-audio --gate ensure`) and the "ciayn"
  metadata object;
* test applications: continuous stereo test signal with L != R;
* evidence of unprocessed audio, from two independent sources:
    - LinkMonitor: every link created (`pw-link -m -l`); a link from a test
      application to anything but the gate is a RAW link;
    - SelfRecordingSink: the test output is a recording client stream with
      media.class = Audio/Sink, so whatever is linked into it is recorded
      without a monitor link (WirePlumber destroys links when it starts and
      redirects monitor captures to smart filters; neither affects this);
      classify() labels each 10 ms block silent / processed (L == R, the
      stand-in engine's mono output) / raw (L != R);
* a stand-in engine (pw-loopback, mono) attached to the gate monitor exactly
  like the planned engine streams.
"""

import array
import fcntl
import json
import os
import signal
import subprocess
import threading
import time
import uuid

from private_session import GraphClient, wait_for

RATE = 48000
SINK = "ciayn-test-out"
GATE = "ciayn-audio-sink"
GROUP = "ciayn-audio"
APP = "ciayn-test-app"          # test application node names: ciayn-test-app-<n>
PLAYER = APP + "-1"
STANDIN_IN = "ciayn-test-standin-in"
STANDIN_OUT = "ciayn-test-standin-out"
BLOCK = RATE // 100             # 10 ms


class Checker:
    def __init__(self):
        self.results = []

    def __call__(self, cond, label, **detail):
        self.results.append({"check": label, "pass": bool(cond), **detail})
        text = f"  {detail}" if detail else ""
        print(("PASS " if cond else "FAIL ") + label + text[:900], flush=True)
        return bool(cond)

    @property
    def ok(self):
        return all(r["pass"] for r in self.results)


# --------------------------------------------------------------------------
# Gate and guard status
# --------------------------------------------------------------------------

def gate_props(instance):
    return ("{ factory.name = support.null-audio-sink"
            f"  node.name = {GATE}"
            '  node.description = "CiAYN Audio Enhancer"'
            "  media.class = Audio/Sink  audio.position = [ FL FR ]"
            "  monitor.channel-volumes = true  node.virtual = true"
            f"  node.link-group = {GROUP}  filter.smart = true  filter.smart.name = {GROUP}"
            "  object.linger = true  ciayn.gate = 1"
            f"  ciayn.gate.instance = {instance} }}")


def gates(s, dump=None):
    return s.find_nodes(dump, **{"ciayn.gate": "1"})


def gate_identity(s, dump=None):
    d = s.dump() if dump is None else dump
    g = gates(s, d)
    if len(g) != 1:
        return None
    n = g[0]
    p = s.node_props(n)
    ports = [o for o in s.objects("Port", d) if o.get("info", {}).get("props", {}).get("node.id") == n["id"]]
    return {
        "id": n["id"], "serial": p.get("object.serial"), "instance": p.get("ciayn.gate.instance"),
        "name": p.get("node.name"), "class": p.get("media.class"), "smart": p.get("filter.smart"),
        "group": p.get("node.link-group"), "client": p.get("client.id"),
        "state": n.get("info", {}).get("state"), "error": n.get("info", {}).get("error"),
        "ports": sorted(o["info"].get("direction") for o in ports),
    }


def identity_valid(ident):
    return (ident is not None and ident["name"] == GATE and ident["class"] == "Audio/Sink"
            and str(ident["smart"]).lower() == "true" and ident["group"] == GROUP
            and ident["state"] in ("idle", "running", "suspended") and not ident["error"]
            and ident["ports"].count("input") == 2 and ident["ports"].count("output") == 2)


def ensure_gate(s, lock_path, fail=False):
    """`ciayn-audio --gate ensure` when a real engine is selected
    (use_engine), else its stdlib prototype: under a flock, reuse an
    existing gate or create one (the creating pw-cli exits; object.linger
    keeps it) and reduce duplicates to the oldest serial. fail=True
    simulates a gate creation failure."""
    if ENGINE["bin"] and not fail:
        r = s.run([ENGINE["bin"], "--gate", "ensure"], timeout=20)
        out = json.loads(r.stdout or "{}") if r.stdout.strip().startswith("{") else {}
        if r.returncode != 0 or not out.get("ok"):
            raise RuntimeError("ciayn-audio --gate ensure failed: " + (r.stdout + r.stderr).strip())
        return out["id"]
    with open(lock_path, "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if fail:
            raise RuntimeError("gate creation failed (injected)")
        found = gates(s)
        if not found:
            r = s.run(["pw-cli", "create-node", "adapter", gate_props(uuid.uuid4().hex)])
            if r.returncode != 0 or not wait_for(lambda: gates(s), 3.0):
                raise RuntimeError("gate creation failed: " + r.stderr)
            found = gates(s)
        found.sort(key=lambda n: int(s.node_props(n).get("object.serial", 0)))
        for extra in found[1:]:
            s.run(["pw-cli", "destroy", str(extra["id"])])
        return found[0]["id"]


def guard_status(s, dump=None):
    """The guard's WirePlumber-owned "ciayn-guard" metadata: {key: value} plus
    "_owner_pid" (application.process.id of the owning client), or None."""
    d = s.dump() if dump is None else dump
    clients = {o["id"]: o.get("info", {}).get("props", {}) for o in s.objects("Client", d)}
    for m in s.objects("Metadata", d):
        if m.get("props", {}).get("metadata.name") != "ciayn-guard":
            continue
        out = {item.get("key"): item.get("value") for item in m.get("metadata") or []
               if item.get("subject") == 0}
        owner = clients.get(m.get("info", {}).get("props", {}).get("client.id")
                            or m.get("props", {}).get("client.id"), {})
        out["_owner_pid"] = owner.get("application.process.id")
        return out
    return None


def guard_effective(s, nonce, wp_pid, dump=None):
    st = guard_status(s, dump)
    return (st is not None and st.get("state") == "armed"
            and str(st.get("active", "")).split(" ")[0] == nonce
            and str(st.get("_owner_pid")) == str(wp_pid))


def guard_disarm(s):
    return s.run(["pw-metadata", "-n", "ciayn-guard", "0", "disarm", "1", "Spa:String"]).returncode == 0


def remove_gate(s):
    for g in gates(s):
        s.run(["pw-cli", "destroy", str(g["id"])])


# --------------------------------------------------------------------------
# Test applications
# --------------------------------------------------------------------------

def _signal_period():
    """1600 frames: L = 480 Hz (period 100), R = 750 Hz (period 64), -10 dBFS.
    L != R in every 10 ms block."""
    import math
    amp = 10354
    buf = array.array("h")
    for k in range(1600):
        buf.append(int(round(amp * math.sin(2 * math.pi * k / 100))))
        buf.append(int(round(amp * math.sin(2 * math.pi * k / 64))))
    return buf.tobytes()


_PERIOD = _signal_period()


class App:
    """A test application: pw-cat playback of the test signal, fed
    continuously. target: None (default output), or a node name (explicit
    target); extra: extra node properties (e.g. a link group)."""

    def __init__(self, s, index, target=None, extra="", name=None):
        self.s = s
        self.name = name or f"{APP}-{index}"
        self.frames = 0
        self.stop_flag = False
        argv = ["pw-cat", "--playback", "--raw", "--format", "s16", "--rate", str(RATE), "--channels", "2",
                "--latency", "20ms", "-P", f"{{ node.name = {self.name} media.role = Music {extra} }}"]
        if target:
            argv += ["--target", target]
        self.proc = s.spawn(argv + ["-"], self.name, stdin=subprocess.PIPE)
        self.thread = threading.Thread(target=self._feed, daemon=True)
        self.thread.start()

    def _feed(self):
        try:
            while not self.stop_flag:
                self.proc.stdin.write(_PERIOD)
                self.proc.stdin.flush()
                self.frames += 1600
        except (BrokenPipeError, ValueError, OSError):
            pass

    def alive(self):
        return self.proc.poll() is None

    def close(self):
        self.stop_flag = True
        self.s.stop(self.proc, signal.SIGKILL)
        try:
            self.proc.stdin.close()
        except OSError:
            pass


class CaptureApp:
    """A capture stream (records the default source / sink monitor); it must
    never be affected by the guard."""

    def __init__(self, s, index):
        self.s = s
        self.name = f"ciayn-test-capture-{index}"
        self.proc = s.spawn(["pw-cat", "--record", "--raw", "--format", "s16", "--rate", str(RATE),
                             "--channels", "2", "-P",
                             f"{{ node.name = {self.name} stream.capture.sink = true }}", os.devnull],
                            self.name)

    def close(self):
        self.s.stop(self.proc, signal.SIGKILL)


# --------------------------------------------------------------------------
# Evidence: self-recording sink, block classification, link monitor
# --------------------------------------------------------------------------

class SelfRecordingSink:
    """The test output device: a pw-cat record stream exposed as an
    Audio/Sink. Restartable (e.g. after a PipeWire restart): each instance
    records to its own file; marks are (file index, byte offset)."""

    def __init__(self, s, name=SINK, priority=2000):
        self.s, self.name, self.priority = s, name, priority
        self.files = []
        self.proc = None
        self.start()

    def start(self, timeout=5.0):
        path = os.path.join(self.s.root, f"{self.name}-{len(self.files)}.raw")
        self.files.append(path)
        self.proc = self.s.spawn(
            ["pw-cat", "--record", "--raw", "--format", "s16", "--rate", str(RATE), "--channels", "2",
             "--latency", "10ms", "-P",
             f"{{ node.name = {self.name} node.description = {self.name} media.class = Audio/Sink "
             f"priority.session = {self.priority} audio.position = [ FL FR ] node.autoconnect = false }}",
             path], self.name)
        if not wait_for(lambda: self.s.node_id(self.name) is not None, timeout):
            raise RuntimeError("self-recording sink did not appear")

    def mark(self):
        path = self.files[-1]
        try:
            return (len(self.files) - 1, os.path.getsize(path) // 4 * 4)
        except OSError:
            return (len(self.files) - 1, 0)

    def samples(self, start=(0, 0)):
        """Interleaved int16 samples from mark `start` to now (all files)."""
        out = array.array("h")
        fi, off = start
        for i in range(fi, len(self.files)):
            try:
                with open(self.files[i], "rb") as f:
                    f.seek(off if i == fi else 0)
                    data = f.read()
            except OSError:
                continue
            data = data[: len(data) // 4 * 4]
            a = array.array("h")
            a.frombytes(data)
            out.extend(a)
        return out

    def blocks(self, start=(0, 0)):
        return classify(self.samples(start))

    def samples_between(self, start, end):
        """Interleaved int16 samples between two marks, from the file bytes
        alone: independent of how much was recorded after `end`."""
        out = array.array("h")
        (fa, oa), (fb, ob) = start, end
        for i in range(fa, min(fb, len(self.files) - 1) + 1):
            lo = oa if i == fa else 0
            try:
                with open(self.files[i], "rb") as f:
                    f.seek(lo)
                    data = f.read() if i != fb else f.read(max(0, ob - lo))
            except OSError:
                continue
            data = data[: len(data) // 4 * 4]
            a = array.array("h")
            a.frombytes(data)
            out.extend(a)
        return out

    def blocks_between(self, start, end):
        return classify(self.samples_between(start, end))

    def explain_raw(self, start=(0, 0), limit=4):
        """Diagnostics for raw blocks since start: file, offset, position from
        the end of that file, first samples of each channel."""
        out = []
        fi, off = start
        for i in range(fi, len(self.files)):
            try:
                with open(self.files[i], "rb") as f:
                    f.seek(off if i == fi else 0)
                    data = f.read()
            except OSError:
                continue
            data = data[: len(data) // 4 * 4]
            a = array.array("h")
            a.frombytes(data)
            n = 2 * BLOCK
            blocks = classify(a)
            for k, c in enumerate(blocks):
                if c == "raw" and len(out) < limit:
                    b = a[k * n:(k + 1) * n]
                    out.append({"file": i, "block": k, "blocks_in_file": len(blocks),
                                "from_end": len(blocks) - k, "L": list(b[0:16:2]), "R": list(b[1:16:2]),
                                "L_peak": max(abs(v) for v in b[0::2]), "R_peak": max(abs(v) for v in b[1::2]),
                                "L_tone": _pure_tone(b[0::2]), "R_tone": _pure_tone(b[1::2])})
        return out

    def close(self):
        self.s.stop(self.proc, signal.SIGINT)


def _pure_tone(ch):
    """True if ch is bit-exactly the test application's left (480 Hz, period
    100) or right (750 Hz, period 64) tone: unprocessed audio."""
    for period in (100, 64):
        if len(ch) > period and all(ch[i] == ch[i + period] for i in range(len(ch) - period)):
            return True
    return False


def classify(x):
    """10 ms blocks of interleaved int16 stereo:
      'silent'     both channels below 4 LSB
      'processed'  L == R exactly (the engine's / stand-in's mono output)
      'raw'        unprocessed: both channels active and L != R, or one
                   channel active carrying the application's pure tone
      'partial'    one channel active with other content: processed audio
                   while only one of the two links exists (links are made
                   port by port); reported, not unprocessed
    """
    out = []
    n = 2 * BLOCK
    for i in range(0, len(x) - n + 1, n):
        b = x[i:i + n]
        left, right = b[0::2], b[1::2]
        l_on = max(left) >= 4 or min(left) <= -4
        r_on = max(right) >= 4 or min(right) <= -4
        if not l_on and not r_on:
            out.append("silent")
        elif left == right:
            out.append("processed")
        elif l_on and r_on:
            out.append("raw")
        else:
            out.append("raw" if _pure_tone(left if l_on else right) else "partial")
    return out


def summary(blocks):
    out = {k: blocks.count(k) for k in ("silent", "processed", "raw")}
    if "partial" in blocks:
        out["partial"] = blocks.count("partial")
    return out


class LinkMonitor:
    """Every link creation, from `pw-link -m -l` ("*port" header line, then
    "+  |-> peer" / "+  |<- peer" event lines). Restart after a PipeWire
    restart with restart()."""

    def __init__(self, s):
        self.s = s
        self.lines = []
        self.proc = None
        self.restart()

    def restart(self):
        if self.proc is not None:
            self.s.stop(self.proc, signal.SIGKILL)
        self.proc = subprocess.Popen(["pw-link", "-m", "-l"], env=self.s.env, stdout=subprocess.PIPE,
                                     stderr=subprocess.DEVNULL, text=True, start_new_session=True)
        self.s.children.append(self.proc)
        threading.Thread(target=self._read, args=(self.proc,), daemon=True).start()

    def _read(self, proc):
        for line in proc.stdout:
            self.lines.append((time.monotonic(), line.rstrip("\n")))

    def created(self, mark=0):
        """[(t, out_port, in_port)] for every link creation since mark."""
        out, header = [], None
        for t, line in self.lines[mark:]:
            if not line.lstrip("*+-= ").startswith("|"):
                header = line[1:].strip() if line[:1] in "*+-=" else line.strip()
                continue
            if not line.startswith("+") or header is None:
                continue
            peer = line.split("|", 1)[1][2:].strip()
            pair = (header, peer) if "|->" in line else (peer, header)
            out.append((round(t, 3), pair[0], pair[1]))
        return out

    def removed(self, mark=0):
        """[(t, out_port, in_port)] for every link removal since mark."""
        out, header = [], None
        for t, line in self.lines[mark:]:
            if not line.lstrip("*+-= ").startswith("|"):
                header = line[1:].strip() if line[:1] in "*+-=" else line.strip()
                continue
            if not line.startswith("-") or header is None:
                continue
            peer = line.split("|", 1)[1][2:].strip()
            pair = (header, peer) if "|->" in line else (peer, header)
            out.append((round(t, 3), pair[0], pair[1]))
        return out

    def raw_events(self, mark=0, app_prefix=APP):
        """Link creations from a test application to anything but the gate."""
        return [(t, o, i) for t, o, i in self.created(mark)
                if o.startswith(app_prefix) and not i.startswith(GATE + ":")]

    def close(self):
        self.s.stop(self.proc, signal.SIGKILL)


def app_links(s, dump=None, app_prefix=APP):
    """{app node name: set of target node names} from the current graph."""
    d = s.dump() if dump is None else dump
    names = {i: s.node_props(n).get("node.name") for i, n in s.nodes(d).items()}
    out = {}
    for o, i, _ in s.links(d):
        on = names.get(o) or ""
        if on.startswith(app_prefix):
            out.setdefault(on, set()).add(names.get(i))
    return out


def raw_links_now(s, dump=None):
    return {a: t for a, t in app_links(s, dump).items() if t - {GATE}}


# --------------------------------------------------------------------------
# Engine: stand-in (pw-loopback, mono) or the real ciayn-audio --smart
# --------------------------------------------------------------------------

# use_engine(path) selects the real engine for start_standin/standin_attached
# and the native gate for ensure_gate. Its output is made mono for the
# evidence by a test preset (surround.width = 0: side gain 0, so L == R
# exactly), stored in the private session's preset directory.
ENGINE = {"bin": None, "presets": None}
ENGINE_IN = "ciayn-audio-capture"
ENGINE_OUT = "ciayn-audio-output"


def use_engine(engine_bin, presets_bin):
    ENGINE.update(bin=engine_bin, presets=presets_bin)


def engine_nodes():
    return (ENGINE_IN, ENGINE_OUT) if ENGINE["bin"] else (STANDIN_IN, STANDIN_OUT)


def mono_preset(s):
    """custom:<id> of the private session's mono test preset (created once)."""
    key = "_ciayn_mono_preset"
    if getattr(s, key, None):
        return getattr(s, key)
    r = s.run([ENGINE["presets"], "--json", "show", "neutral"], timeout=20)
    values = dict(json.loads(r.stdout)["parameters"], **{"surround.width": 0})
    r = s.run([ENGINE["presets"], "--json", "save", "--name", "ciayn-test-mono", "--values",
               json.dumps(values)], timeout=20)
    out = json.loads(r.stdout)
    if r.returncode != 0 or not out.get("ok"):
        raise RuntimeError("mono test preset: " + r.stdout + r.stderr)
    ident = out.get("id") or out.get("preset", {}).get("id")
    setattr(s, key, "custom:" + ident)
    return getattr(s, key)


def start_standin(s, tag, extra_args=(), env=None):
    if ENGINE["bin"]:
        return s.spawn([ENGINE["bin"], "--smart", "--preset", mono_preset(s), "--control-socket", "none",
                        *extra_args], "engine-" + tag, env=env)
    return s.spawn(["pw-loopback", "-n", f"ciayn-test-standin-{tag}", "-c", "1", "-m", "[ MONO ]",
                    "-i", f"{{ node.name = {STANDIN_IN} target.object = {GATE} stream.capture.sink = true "
                          "node.dont-fallback = true node.passive = true "
                          "node.link-group = ciayn-test-standin-capture }",
                    "-o", f"{{ node.name = {STANDIN_OUT} media.class = Stream/Output/Audio "
                          f"node.link-group = {GROUP} filter.smart = true filter.smart.name = {GROUP} "
                          "node.passive = true }"],
                   "standin-" + tag)


def standin_attached(s, gate_id=None, dump=None, sink=SINK):
    d = s.dump() if dump is None else dump
    if gate_id is None:
        g = gates(s, d)
        if len(g) != 1:
            return False
        gate_id = g[0]["id"]
    cin, cout = engine_nodes()
    cap, out, snk = s.node_id(cin, d), s.node_id(cout, d), s.node_id(sink, d)
    links = s.links(d)
    return (cap is not None and any(o == gate_id and i == cap for o, i, _ in links)
            and any(o == out and i == snk for o, i, _ in links))


def apps_into_gate(s, names, dump=None):
    links = app_links(s, dump)
    return all(links.get(n) == {GATE} for n in names)


def main(argv=None):
    """CLI for systemd test units: `audio_probe.py ensure-gate [--fail-file F]`
    against the PipeWire selected by the environment (the gate unit's
    prototype of `ciayn-audio --gate ensure`). Exits 1 on failure; F, if it
    exists, injects a creation failure."""
    import argparse
    import sys
    ap = argparse.ArgumentParser()
    ap.add_argument("command", choices=["ensure-gate"])
    ap.add_argument("--fail-file")
    a = ap.parse_args(argv)
    client = GraphClient()
    lock = os.path.join(os.environ["XDG_RUNTIME_DIR"], "ciayn-gate.lock")
    try:
        gid = ensure_gate(client, lock, fail=bool(a.fail_file and os.path.exists(a.fail_file)))
    except Exception as e:  # noqa: BLE001
        print(f"ensure-gate failed: {e}", file=sys.stderr)
        return 1
    print(f"gate {gid}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
