#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""M20 read-only preflight of the REAL audio session.

Run before every real-device session (and at the end, with --compare, to
prove that nothing changed). It never changes anything: it only runs
`--version`, pw-dump, systemctl --user show / list-units, journalctl
--show-cursor, bluetoothctl (devices / info), tools/ciayn-doctor --json, and
reads files under /proc, /sys, /etc and HOME. No PipeWire object is
created, no metadata is written, no unit is started or stopped.

Usage: preflight.py [--out DIR] [--compare BASELINE.json] [--json]

Exit status: 0 no blocker, 1 a blocker (see "blockers"), 2 tool error.
Blockers: an unsupported WirePlumber version, the real PipeWire /
WirePlumber not active, a CiAYN node / unit / drop-in / runtime file left
behind, a CiAYN node as the default output, leftover ciayn-test-* units.
With --compare: any change of the real services, default output or data
trees against the baseline is reported as a blocker as well.
"""

import argparse
import glob
import json
import os
import re
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import m20_common as mc  # noqa: E402
from m20_common import wp_state  # noqa: E402

CONFLICT_TOOLS = ("qpwgraph", "helvum", "easyeffects", "carla", "pavucontrol", "pwvucontrol", "coppwr",
                  "jamesdsp", "pulseeffects", "noisetorch")
CONFIG_DIRS = ("~/.config/pipewire", "~/.config/wireplumber", "~/.config/pulse", "~/.config/rncbc.org",
               "~/.config/easyeffects", "/etc/pipewire", "/etc/wireplumber")
SERVICES = ("pipewire.service", "pipewire-pulse.service", "wireplumber.service", "pipewire.socket",
            "pipewire-pulse.socket")


def which(name):
    for d in os.environ.get("PATH", "").split(os.pathsep):
        p = os.path.join(d, name)
        if os.access(p, os.X_OK) and not os.path.isdir(p):
            return p
    return None


def first_line(argv, env=None):
    r = mc.run(argv, env=env)
    return (r.stdout or r.stderr).strip().splitlines()[0] if (r.stdout or r.stderr).strip() else None


def version_of(text):
    m = re.search(r"(\d+\.\d+\.\d+)", text or "")
    return m.group(1) if m else None


def sctl_show(unit):
    r = mc.run(["systemctl", "--user", "show", unit, "-p",
                "MainPID,ActiveState,SubState,UnitFileState,NRestarts,ActiveEnterTimestampMonotonic"],
               env=mc.real_env())
    return dict(line.split("=", 1) for line in r.stdout.splitlines() if "=" in line)


def codec_rates():
    """/proc/asound/card*/codec#*: rates of each Audio Output widget."""
    out = []
    for path in sorted(glob.glob("/proc/asound/card*/codec#*")):
        try:
            text = open(path, errors="replace").read()
        except OSError:
            continue
        codec = (re.search(r"^Codec: (.*)$", text, re.M) or [None, "?"])[1]
        for m in re.finditer(r"^Node (0x[0-9a-f]+) \[Audio Output\] wcaps \S+: (.*)$((?:\n  .*)*)", text, re.M):
            rates = re.search(r"rates \[[^]]*\]: ([\d ]+)", m.group(3))
            out.append({"card_codec": path, "codec": codec, "node": m.group(1), "caps": m.group(2).strip(),
                        "digital": "Digital" in m.group(2),
                        "rates": [int(x) for x in rates.group(1).split()] if rates else []})
    return out


def bluetooth():
    out = {"bluetoothctl": which("bluetoothctl") is not None, "devices": []}
    if not out["bluetoothctl"]:
        return out
    r = mc.run(["bluetoothctl", "devices", "Paired"], timeout=8)
    for line in r.stdout.splitlines():
        m = re.match(r"Device ([0-9A-F:]{17}) (.*)", line.strip())
        if not m:
            continue
        info = mc.run(["bluetoothctl", "info", m.group(1)], timeout=8).stdout
        get = lambda k: (re.search(rf"^\s*{k}: (.*)$", info, re.M) or [None, None])[1]  # noqa: E731
        uuids = re.findall(r"UUID: ([^(]+)\(", info)
        out["devices"].append({"address": m.group(1), "name": m.group(2), "connected": get("Connected"),
                               "paired": get("Paired"), "trusted": get("Trusted"), "rssi": get("RSSI"),
                               "battery": get("Battery Percentage"),
                               "profiles": [u.strip() for u in uuids]})
    return out


def graph(dump):
    sinks, bt_devices, refused, streams, ciayn = [], [], [], [], []
    for n in mc.nodes(dump):
        p = mc.props(n)
        name, cls = str(p.get("node.name", "")), p.get("media.class")
        if name.startswith("ciayn") or p.get("ciayn.gate"):
            ciayn.append(name)
        if cls == "Audio/Sink":
            kind = mc.classify_sink(n)
            entry = {"id": n["id"], "name": name, "description": p.get("node.description"), "kind": kind,
                     "rates": mc.device_rates(n), "codec": p.get("api.bluez5.codec"),
                     "profile": p.get("api.bluez5.profile"), "device.api": p.get("device.api")}
            (sinks if kind in ("alsa", "bluetooth") else refused).append(entry)
        if cls in ("Stream/Output/Audio", "Stream/Input/Audio"):
            streams.append({"id": n["id"], "class": cls, "name": name, "app": p.get("application.name"),
                            "target": p.get("target.object") or p.get("node.target")})
    for o in dump:
        if mc.is_type(o, "Device") and mc.props(o).get("device.api") == "bluez5":
            prof = [x.get("name") for x in mc.params(o, "Profile")]
            bt_devices.append({"name": mc.props(o).get("device.description"),
                               "profile": prof[0] if prof else None,
                               "profiles": [x.get("name") for x in mc.params(o, "EnumProfile")]})
    eff, conf = mc.default_sink(dump)
    md_ciayn = [(o.get("props") or {}).get("metadata.name") for o in dump if mc.is_type(o, "Metadata")
                and str((o.get("props") or {}).get("metadata.name", "")).startswith("ciayn")]
    core = next((mc.props(o) for o in dump if o.get("type") == "PipeWire:Interface:Core"), {})
    return {"sinks": sinks, "refused_sinks": refused, "bluetooth_devices": bt_devices, "streams": streams,
            "ciayn_nodes": ciayn, "ciayn_metadata": md_ciayn,
            "default_sink": eff, "configured_default_sink": conf,
            "settings": mc.metadata(dump, "settings"),
            "server": {"version": (next((o for o in dump if o.get("type") == "PipeWire:Interface:Core"), {})
                                   .get("info") or {}).get("version"),
                       "pid": core.get("application.process.id")}}


def ciayn_state():
    home = os.path.expanduser("~")
    unit_dirs = [os.path.join(mc.REAL_RUNTIME, "systemd", "user"), os.path.join(home, ".config/systemd/user")]
    units, dropins = [], []
    for d in unit_dirs:
        if os.path.isdir(d):
            units += [os.path.join(d, f) for f in sorted(os.listdir(d)) if f.startswith("ciayn")]
        dropins += glob.glob(os.path.join(d, "*.service.d", mc.GUARD_DROPIN))
    r = mc.run(["systemctl", "--user", "list-units", "--all", "--plain", "--no-legend", "ciayn*"], env=mc.real_env())
    loaded = [line.split()[0] for line in r.stdout.splitlines() if line.strip()]
    return {
        "installed_tree": os.path.isdir(os.path.join(home, ".local/lib/ciayn")),
        "current": os.path.realpath(os.path.join(home, ".local/lib/ciayn/current"))
        if os.path.lexists(os.path.join(home, ".local/lib/ciayn/current")) else None,
        "launchers": [n for n in mc.LAUNCHERS if os.path.lexists(os.path.join(home, ".local/bin", n))],
        "guard_files": [p for p in (os.path.join(home, ".local/share/wireplumber/scripts/ciayn/gate-guard.lua"),
                                    os.path.join(home, ".config/wireplumber/wireplumber.conf.d/90-ciayn-gate-guard.conf"))
                        if os.path.lexists(p)],
        "unit_files": units, "dropins": dropins, "loaded_units": loaded,
        "test_units": [u for u in loaded if u.startswith("ciayn-test-")],
        "runtime_files": sorted(f for f in os.listdir(mc.REAL_RUNTIME) if f.startswith("ciayn")),
        "user_presets_dir": os.path.isdir(os.path.join(home, ".config/CiAYN")),
    }


def doctor():
    r = mc.run([sys.executable, "-I", os.path.join(mc.ROOT, "tools", "ciayn-doctor"), "--json",
                "--routing", os.path.join(mc.ROOT, "tools", "ciayn-routing")], env=mc.real_env(), timeout=60)
    try:
        return {"rc": r.returncode, "report": json.loads(r.stdout)}
    except ValueError:
        return {"rc": r.returncode, "raw": (r.stdout + r.stderr)[-2000:]}


def power():
    out = {"supplies": {}}
    for d in sorted(glob.glob("/sys/class/power_supply/*")):
        def rd(f):
            try:
                return open(os.path.join(d, f)).read().strip()
            except OSError:
                return None
        out["supplies"][os.path.basename(d)] = {"type": rd("type"), "online": rd("online"),
                                                "status": rd("status"), "capacity": rd("capacity")}
    try:
        out["governor"] = open("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor").read().strip()
    except OSError:
        out["governor"] = None
    try:
        out["platform_profile"] = open("/sys/firmware/acpi/platform_profile").read().strip()
    except OSError:
        out["platform_profile"] = None
    out["on_ac"] = any(v["type"] == "Mains" and v["online"] == "1" for v in out["supplies"].values())
    return out


def conflicts():
    procs = []
    for pid in os.listdir("/proc"):
        if pid.isdigit():
            try:
                comm = open(f"/proc/{pid}/comm").read().strip()
            except OSError:
                continue
            if comm.lower() in CONFLICT_TOOLS:
                procs.append({"pid": int(pid), "comm": comm})
    cfg = {}
    for d in CONFIG_DIRS:
        p = os.path.expanduser(d)
        cfg[d] = sorted(os.path.relpath(os.path.join(b, f), p) for b, _, fs in os.walk(p) for f in fs) \
            if os.path.isdir(p) else None
    return {"installed_tools": {t: which(t) for t in CONFLICT_TOOLS if which(t)}, "running": procs, "configs": cfg}


def collect():
    env = mc.real_env()
    dump = mc.pw_dump(env)
    pwv = version_of(" ".join(mc.run(["pipewire", "--version"]).stdout.split()))
    wpv = version_of(" ".join(mc.run(["wireplumber", "--version"]).stdout.split()))
    journal = mc.run(["journalctl", "--user", "-n", "0", "--show-cursor"], timeout=20).stdout
    cursor = (re.search(r"-- cursor: (\S+)", journal) or [None, None])[1]
    return {
        "time": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
        "host": {"kernel": os.uname().release, "product": _read("/sys/class/dmi/id/product_name"),
                 "version": _read("/sys/class/dmi/id/product_version"), "cpus": os.cpu_count(),
                 "os": _os_release()},
        "versions": {"pipewire": pwv, "pipewire_server": None, "wireplumber": wpv,
                     "wireplumber_supported": wpv in mc.SUPPORTED_WIREPLUMBER},
        "services": {u: sctl_show(u) for u in SERVICES},
        "graph": graph(dump),
        "codec_outputs": codec_rates(),
        "bluetooth": bluetooth(),
        "ciayn": ciayn_state(),
        "doctor": doctor(),
        "conflicts": conflicts(),
        "power": power(),
        "data_trees": mc.data_snapshot(),
        # Parsed WirePlumber state and the cards present: compared semantically.
        "wp_state": wp_state.snapshot(),
        "cards": sorted(str(mc.props(o).get("device.name")) for o in dump if o.get("type", "").endswith(":Device")),
        "journal_cursor": cursor,
    }


def _read(p):
    try:
        return open(p).read().strip()
    except OSError:
        return None


def _os_release():
    try:
        return dict(line.strip().split("=", 1) for line in open("/etc/os-release") if "=" in line).get(
            "PRETTY_NAME", "").strip('"')
    except OSError:
        return None


def blockers(rep):
    b = []
    if not rep["versions"]["wireplumber_supported"]:
        b.append(f"WirePlumber {rep['versions']['wireplumber']} is not supported by the gate guard "
                 f"(supported: {', '.join(mc.SUPPORTED_WIREPLUMBER)})")
    for u in ("pipewire.service", "wireplumber.service", "pipewire-pulse.service"):
        if rep["services"][u].get("ActiveState") != "active":
            b.append(f"{u} is {rep['services'][u].get('ActiveState')}")
    g, c = rep["graph"], rep["ciayn"]
    if g["ciayn_nodes"]:
        b.append(f"CiAYN nodes in the real graph: {g['ciayn_nodes']}")
    if g["default_sink"] and str(g["default_sink"]).startswith("ciayn"):
        b.append(f"the default output is a CiAYN node: {g['default_sink']}")
    for k in ("test_units", "dropins", "runtime_files"):
        if c[k]:
            b.append(f"CiAYN leftovers ({k}): {c[k]}")
    return b


def notes(rep):
    n = []
    g = rep["graph"]
    if g["refused_sinks"]:
        n.append("sinks that never receive test audio: " + ", ".join(
            f"{s['name']} ({s['description']})" for s in g["refused_sinks"]))
    if g["streams"]:
        n.append(f"{len(g['streams'])} application stream(s) present: close them before monitor recordings")
    if not rep["power"]["on_ac"]:
        n.append("on battery: CPU / xrun measurements and soaks need AC power")
    for s in g["sinks"]:
        sup = s["rates"]["supports"]
        n.append(f"{s['name']}: format {s['rates']['format_rate'] or '(suspended: no format)'}; EnumFormat "
                 f"{s['rates']['enum']}; supports "
                 + ", ".join(f"{r}={'yes' if v else 'no'}" for r, v in sup.items()))
    if rep["conflicts"]["installed_tools"] or rep["conflicts"]["running"]:
        n.append(f"patchbay / effect tools: {rep['conflicts']}")
    return n


def compare(base, rep, accounted=None):
    """Unexpected real-session changes against a baseline preflight. The
    accounted ones (the user's volumes, a device connecting or leaving; see
    tests/live/wp_state.py) are appended to `accounted` when given."""
    out = []
    acc = accounted if accounted is not None else []
    for u in ("pipewire.service", "wireplumber.service", "pipewire-pulse.service"):
        a, b = base["services"][u].get("MainPID"), rep["services"][u].get("MainPID")
        if a != b:
            out.append(f"{u} MainPID {a} -> {b}")
    un, ac = wp_state.classify_default(base["graph"]["default_sink"], rep["graph"]["default_sink"],
                                       base["graph"]["configured_default_sink"],
                                       rep["graph"]["configured_default_sink"])
    if base["graph"]["configured_default_sink"] != rep["graph"]["configured_default_sink"]:
        un = [f"configured_default_sink: {base['graph']['configured_default_sink']} -> "
              f"{rep['graph']['configured_default_sink']}"]
    elif un:
        un = [f"default_sink: {base['graph']['default_sink']} -> {rep['graph']['default_sink']}"]
    out += un
    acc += ac
    for k in ("clock.rate", "clock.allowed-rates", "clock.force-rate", "clock.quantum", "clock.force-quantum"):
        a, b = (base["graph"]["settings"] or {}).get(k), (rep["graph"]["settings"] or {}).get(k)
        if a != b:
            out.append(f"settings {k}: {a} -> {b}")
    semantic = "wp_state" in base and "wp_state" in rep
    for d in mc.diff_snapshots(base["data_trees"], rep["data_trees"]):
        if semantic and d[0] == wp_state.STATE_DIR:
            continue
        out.append(f"data tree {d[0]}/{d[1]}: {d[2]} -> {d[3]}")
    if semantic:
        un, ac = wp_state.classify(base["wp_state"], rep["wp_state"],
                                   set(base.get("cards", [])) | set(rep.get("cards", [])))
        out += [f"{wp_state.STATE_DIR}: {u}" for u in un]
        acc += [f"{wp_state.STATE_DIR}: {a}" for a in ac]
    for k in ("installed_tree", "launchers", "guard_files", "unit_files", "dropins", "runtime_files"):
        if base["ciayn"][k] != rep["ciayn"][k]:
            out.append(f"ciayn {k}: {base['ciayn'][k]} -> {rep['ciayn'][k]}")
    return out


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--out")
    ap.add_argument("--compare")
    ap.add_argument("--json", action="store_true")
    args = ap.parse_args(argv)
    try:
        rep = collect()
    except Exception as e:  # noqa: BLE001
        print(f"preflight failed: {e!r}", file=sys.stderr)
        return 2
    rep["blockers"], rep["notes"] = blockers(rep), notes(rep)
    if args.compare:
        with open(args.compare) as f:
            rep["accounted_since_baseline"] = []
            rep["changes_since_baseline"] = compare(json.load(f), rep, rep["accounted_since_baseline"])
        rep["blockers"] += [f"changed since baseline: {c}" for c in rep["changes_since_baseline"]]
    out = args.out or os.path.join(mc.evidence_dir("preflight"), f"preflight-{time.strftime('%H%M%S')}.json")
    mc.write_json(out, rep)
    if args.json:
        print(json.dumps(rep, indent=2, default=str))
    else:
        v, s, g = rep["versions"], rep["services"], rep["graph"]
        print(f"PipeWire {v['pipewire']} / WirePlumber {v['wireplumber']} "
              f"({'supported' if v['wireplumber_supported'] else 'NOT supported'})")
        print("services: " + ", ".join(f"{u.split('.')[0]}={s[u].get('ActiveState')}/{s[u].get('MainPID')}"
                                       for u in ("pipewire.service", "wireplumber.service", "pipewire-pulse.service")))
        st = g["settings"] or {}
        print(f"graph: rate {st.get('clock.rate')} allowed {st.get('clock.allowed-rates')} "
              f"force-rate {st.get('clock.force-rate')} quantum {st.get('clock.quantum')}")
        print(f"default output: {g['default_sink']} (configured: {g['configured_default_sink']})")
        for c in rep["codec_outputs"]:
            print(f"codec {c['codec']} {c['node']} {'digital' if c['digital'] else 'analog'}: {c['rates']}")
        for d in rep["bluetooth"]["devices"]:
            print(f"bluetooth: {d['name']} connected={d['connected']} battery={d['battery']}")
        c = rep["ciayn"]
        print(f"CiAYN: installed={c['installed_tree']} guard={bool(c['guard_files'])} units={c['unit_files']} "
              f"dropins={c['dropins']} runtime={c['runtime_files']} presets_dir={c['user_presets_dir']}")
        print(f"doctor: rc={rep['doctor']['rc']}; power: AC={rep['power']['on_ac']} "
              f"governor={rep['power']['governor']} profile={rep['power']['platform_profile']}")
        for n in rep["notes"]:
            print("note: " + n)
        if args.compare:
            print(f"changes since baseline: {rep['changes_since_baseline'] or 'none'}")
            for a in rep.get("accounted_since_baseline", []):
                print(f"accounted (not a blocker): {a}")
        for b in rep["blockers"]:
            print("BLOCKER: " + b)
        print(f"evidence: {out}")
    return 1 if rep["blockers"] else 0


if __name__ == "__main__":
    sys.exit(main())
