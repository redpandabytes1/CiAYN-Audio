# SPDX-License-Identifier: GPL-3.0-or-later
"""Shared helpers for the M20 real-device tools (standard library only).

Nothing here changes anything: it reads the PipeWire graph (pw-dump), the
settings metadata, files and /proc, and it holds the rules every M20 tool
obeys before it may touch the real session:

* APPROVAL: a real-session action runs only when the tool was started with
  --real and --approved A<n> naming the step the action belongs to
  (require_step). Without --real every tool works on a private stack.
* SINK ALLOW-LIST: test audio goes only to sinks named on the command line
  that are ALSA or Bluetooth (bluez) outputs; AirPlay / RAOP, network,
  virtual and CiAYN nodes are refused (check_sink).
* RATE RULE: a graph rate is forced only when the device's EnumFormat
  offers it (rate_decision). clock.force-rate is NOT limited by
  clock.allowed-rates (measured on a private stack, M20 P0), so this check
  is the only thing that keeps an unsupported rate away from the device.
"""

import datetime
import hashlib
import json
import os
import re
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(ROOT, "tests", "live"))
import wp_state  # noqa: E402,F401  (semantic WirePlumber state comparison, shared with measure_rig)
SUPPORTED_WIREPLUMBER = ("0.5.19",)
PW_CLIENT_ENV = ("PIPEWIRE_RUNTIME_DIR", "PIPEWIRE_REMOTE", "PIPEWIRE_CORE", "PULSE_SERVER")
REAL_RUNTIME = os.environ.get("XDG_RUNTIME_DIR", f"/run/user/{os.getuid()}")

# Data trees whose every change must be on a phase's approved list.
DATA_TREES = ("~/.config/CiAYN", "~/.config/wireplumber", "~/.local/state/wireplumber",
              "~/.config/systemd/user", "~/.local/share/applications", "~/.local/share/wireplumber",
              "~/.local/lib/ciayn", "~/.local/share/ciayn-audio")
LAUNCHERS = ("ciayn-audio-gui", "ciayn-routing", "ciayn-ctl", "ciayn-doctor", "ciayn-presets", "ciayn-install")
GUARD_DROPIN = "50-ciayn-gate-guard.conf"

STEPS = {
    "A1": "real installation (ciayn-install install)",
    "A2": "gate guard installation (ciayn-routing guard install)",
    "A3": "session-mode enable / bypass / restart / disable cycles with the dead-man timer",
    "A4": "audible test signals and listening sessions on approved sinks",
    "A5": "Bluetooth tests and temporary default-output switches",
    "A6": "graph-rate change to 44100 Hz (only if the rate rule holds)",
    "A7": "soak windows with routing on",
    "A8": "install lifecycle: upgrade, rollback, uninstall, reinstall",
    "A9": "version bump, release documents and M20 commits",
    "A10": "local v1.0.0 tag and release tarball",
}


class NotApproved(RuntimeError):
    pass


def parse_approved(values):
    """--approved A3,A4 (repeatable) -> {"A3", "A4"}; unknown ids refused."""
    out = set()
    for v in values or ():
        for x in str(v).split(","):
            x = x.strip().upper()
            if not x:
                continue
            if x not in STEPS:
                raise ValueError(f"unknown approval step {x!r} (known: {', '.join(STEPS)})")
            out.add(x)
    return out


def require_step(real, approved, step, action):
    """Raises NotApproved unless this is a private run, or a real run whose
    --approved list names `step`. Returns a log line for the evidence."""
    if not real:
        return f"[private] {action}"
    if step not in approved:
        raise NotApproved(f"refusing a real-session action without approval {step} "
                          f"({STEPS.get(step, '?')}): {action}")
    return f"[real {step}] {action}"


# ---------------------------------------------------------------- environment

def real_env():
    """The environment of the user's real session for PipeWire clients."""
    e = dict(os.environ)
    for k in PW_CLIENT_ENV:
        e.pop(k, None)
    e["XDG_RUNTIME_DIR"] = REAL_RUNTIME
    return e


def run(argv, env=None, timeout=15, **kw):
    try:
        return subprocess.run(argv, env=env, capture_output=True, text=True, timeout=timeout, **kw)
    except (OSError, subprocess.TimeoutExpired) as e:
        return subprocess.CompletedProcess(argv, 127, "", repr(e))


def pw_dump(env):
    r = run(["pw-dump", "-N"], env=env, timeout=20)
    try:
        return json.loads(r.stdout or "[]")
    except ValueError:
        return []


def is_type(o, kind):
    return str(o.get("type", "")).endswith(":" + kind)


def props(o):
    return (o.get("info") or {}).get("props") or {}


def params(o, key):
    return ((o.get("info") or {}).get("params") or {}).get(key) or []


def nodes(dump):
    return [o for o in dump if is_type(o, "Node")]


def node_by_name(dump, name):
    for o in nodes(dump):
        if props(o).get("node.name") == name:
            return o
    return None


def metadata(dump, name):
    """{key: value} of subject 0 of the named metadata object (values parsed)."""
    for o in dump:
        if is_type(o, "Metadata") and (o.get("props") or {}).get("metadata.name") == name:
            out = {}
            for item in o.get("metadata") or []:
                if item.get("subject", 0) == 0:
                    out[item.get("key")] = item.get("value")
            return out
    return None


def default_sink(dump):
    """(effective default sink name, configured default sink name or None)."""
    md = metadata(dump, "default") or {}

    def name(v):
        if isinstance(v, dict):
            return v.get("name")
        if isinstance(v, str):
            try:
                return (json.loads(v) or {}).get("name")
            except ValueError:
                return v
        return None
    return name(md.get("default.audio.sink")), name(md.get("default.configured.audio.sink"))


# ---------------------------------------------------------------- rates

def rate_values(fmt_rate):
    """EnumFormat / Format 'rate' -> (set of discrete rates or None, (min, max) or None)."""
    if isinstance(fmt_rate, int):
        return {fmt_rate}, (fmt_rate, fmt_rate)
    if isinstance(fmt_rate, dict):
        if "min" in fmt_rate and "max" in fmt_rate:
            vals = {v for k, v in fmt_rate.items() if k.startswith("alt") and isinstance(v, int)}
            if vals:
                vals.add(fmt_rate.get("default"))
                return {v for v in vals if isinstance(v, int)}, (fmt_rate["min"], fmt_rate["max"])
            return None, (fmt_rate["min"], fmt_rate["max"])
        vals = {v for v in fmt_rate.values() if isinstance(v, int)}
        return vals, (min(vals), max(vals)) if vals else None
    if isinstance(fmt_rate, list):
        vals = {v for v in fmt_rate if isinstance(v, int)}
        return vals, (min(vals), max(vals)) if vals else None
    return None, None


def supports_rate(enum_formats, rate):
    """True if any EnumFormat entry offers `rate`. A plain range offers every
    rate in [min, max] (the ALSA hardware parameter is an interval)."""
    for f in enum_formats or ():
        vals, rng = rate_values(f.get("rate"))
        if vals is not None and rate in vals:
            return True
        if vals is None and rng and rng[0] <= rate <= rng[1]:
            return True
    return False


def device_rates(node):
    """Summary of a device node's rate capability and current format."""
    enum = params(node, "EnumFormat")
    cur = [f.get("rate") for f in params(node, "Format")]
    return {"enum": [f.get("rate") for f in enum], "format_rate": cur[0] if cur else None,
            "supports": {r: supports_rate(enum, r) for r in (44100, 48000, 88200, 96000, 192000)}}


def rate_decision(enum_formats, target, rehearsal_passed, approved):
    """The P0 rule for a real graph-rate change (A6): every condition must
    hold. Returns (allowed, reasons-not-allowed)."""
    why = []
    if target not in (44100,):
        why.append(f"{target} Hz is outside the M20 plan (44100 only)")
    if not supports_rate(enum_formats, target):
        why.append(f"{target} Hz is not in the device's EnumFormat")
    if not rehearsal_passed:
        why.append("the private rate rehearsal has not passed")
    if not approved:
        why.append("A6 is not approved")
    return not why, why


def negotiated_rate(dump, device_name):
    """The device node's current Format rate (what the hardware runs at), not
    the graph rate: a device that cannot do the graph rate keeps its own
    rate and PipeWire resamples (measured, M20 P0)."""
    n = node_by_name(dump, device_name)
    if n is None:
        return None
    f = params(n, "Format")
    return f[0].get("rate") if f else None


# ---------------------------------------------------------------- sinks

_REFUSED_SINK = re.compile(r"(raop|airplay|tunnel|rtp|roc|snapcast|zeroconf|ciayn|combine|loopback|null)", re.I)


def classify_sink(node):
    p = props(node)
    name, api = str(p.get("node.name", "")), str(p.get("device.api", ""))
    factory = str(p.get("factory.name", "")) + " " + str(p.get("api.alsa.pcm.card", ""))
    if p.get("media.class") != "Audio/Sink":
        return "not-a-sink"
    if _REFUSED_SINK.search(name) or _REFUSED_SINK.search(str(p.get("node.description", ""))) \
            or p.get("node.virtual") in (True, "true") or "raop" in factory.lower():
        return "refused"
    if name.startswith("alsa_output.") or api == "alsa":
        return "alsa"
    if name.startswith("bluez_output.") or api == "bluez5":
        return "bluetooth"
    return "refused"


def check_sink(dump, name, allow):
    """Raises unless `name` is on the allow-list and is an ALSA / Bluetooth
    output present in the graph."""
    if name not in (allow or ()):
        raise NotApproved(f"sink {name!r} is not on the approved sink list {sorted(allow or ())}")
    n = node_by_name(dump, name)
    if n is None:
        raise NotApproved(f"sink {name!r} is not present")
    kind = classify_sink(n)
    if kind not in ("alsa", "bluetooth"):
        raise NotApproved(f"sink {name!r} is {kind}: test audio is only played on ALSA or Bluetooth outputs")
    return kind


# ---------------------------------------------------------------- data trees

def tree(path):
    """{relative path: sha256 | 'dir' | 'link:<target>'} or None if absent."""
    path = os.path.expanduser(path)
    if not os.path.lexists(path):
        return None
    if os.path.isfile(path) or os.path.islink(path):
        return {".": _hash_entry(path)}
    out = {}
    for base, dirs, files in os.walk(path):
        for n in sorted(dirs + files):
            p = os.path.join(base, n)
            out[os.path.relpath(p, path)] = _hash_entry(p)
    return out


def _hash_entry(p):
    if os.path.islink(p):
        return "link:" + os.readlink(p)
    if os.path.isdir(p):
        return "dir"
    h = hashlib.sha256()
    try:
        with open(p, "rb") as f:
            for chunk in iter(lambda: f.read(1 << 16), b""):
                h.update(chunk)
    except OSError as e:
        return f"unreadable:{e.errno}"
    return h.hexdigest()


def data_snapshot(home=None, trees=DATA_TREES):
    out = {}
    for t in trees:
        p = t if home is None else t.replace("~", home, 1)
        out[t] = tree(p)
    bindir = "~/.local/bin" if home is None else os.path.join(home, ".local/bin")
    out["~/.local/bin/ciayn-*"] = {n: _hash_entry(os.path.join(os.path.expanduser(bindir), n))
                                   for n in LAUNCHERS if os.path.lexists(os.path.join(os.path.expanduser(bindir), n))}
    return out


def diff_snapshots(before, after):
    """[(tree, relpath, before, after)] for every difference."""
    out = []
    for key in sorted(set(before) | set(after)):
        a, b = before.get(key), after.get(key)
        if a == b:
            continue
        if a is None or b is None:
            out.append((key, ".", "absent" if a is None else "present", "absent" if b is None else "present"))
            for rel in sorted((a or b or {})):
                out.append((key, rel, (a or {}).get(rel), (b or {}).get(rel)))
            continue
        for rel in sorted(set(a) | set(b)):
            if a.get(rel) != b.get(rel):
                out.append((key, rel, a.get(rel), b.get(rel)))
    return out


def unexpected_changes(diff, allowed_patterns):
    """Differences whose '<tree>/<relpath>' matches none of the regexes."""
    pats = [re.compile(p) for p in allowed_patterns]
    return [d for d in diff if not any(p.search(f"{d[0]}/{d[1]}") for p in pats)]


# ---------------------------------------------------------------- evidence

def evidence_dir(name):
    d = os.path.join(ROOT, "build", "m20-evidence", datetime.date.today().isoformat(), name)
    os.makedirs(d, exist_ok=True)
    return d


def write_json(path, obj):
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    tmp = path + ".tmp"
    with open(tmp, "w") as f:
        json.dump(obj, f, indent=2, sort_keys=True, default=str)
    os.replace(tmp, path)


class Checks:
    """PASS / FAIL lines plus a JSON-able record."""

    def __init__(self):
        self.results = []

    def __call__(self, cond, label, **detail):
        self.results.append({"check": label, "pass": bool(cond), "t": time.time(), **detail})
        text = f"  {json.dumps(detail, default=str)}" if detail else ""
        print(("PASS " if cond else "FAIL ") + label + text[:700], flush=True)
        return bool(cond)

    def note(self, label, **detail):
        self.results.append({"note": label, "t": time.time(), **detail})
        print("NOTE " + label + (f"  {json.dumps(detail, default=str)[:700]}" if detail else ""), flush=True)

    @property
    def ok(self):
        return all(r.get("pass", True) for r in self.results)

    @property
    def failed(self):
        return [r["check"] for r in self.results if r.get("pass") is False]
