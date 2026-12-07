#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""M20 tool rules without PipeWire (standard library only):
approval gate, sink allow-list, rate rule and EnumFormat parsing, data-tree
diffs, preflight blockers and baseline comparison.

Usage: m20_tools_test.py <tests/real directory>
"""

import copy
import os
import sys
import tempfile

sys.path.insert(0, os.path.abspath(sys.argv[1]))
import m20_common as mc  # noqa: E402
import preflight  # noqa: E402

FAILS = []


def check(cond, label):
    print(("PASS " if cond else "FAIL ") + label)
    if not cond:
        FAILS.append(label)


def refused(fn):
    try:
        fn()
    except mc.NotApproved:
        return True
    return False


# approval gate
check(mc.parse_approved(["A3,a4", "A6"]) == {"A3", "A4", "A6"}, "approvals parsed (comma list, case)")
try:
    mc.parse_approved(["A11"])
    check(False, "unknown approval step refused")
except ValueError:
    check(True, "unknown approval step refused")
check(mc.require_step(False, set(), "A3", "x").startswith("[private]"), "private runs need no approval")
check(refused(lambda: mc.require_step(True, set(), "A3", "x")), "real action without approval refused")
check(refused(lambda: mc.require_step(True, {"A3"}, "A6", "x")), "A3 does not imply A6")
check(mc.require_step(True, {"A6"}, "A6", "x").startswith("[real A6]"), "an approved step is allowed and logged")

# sinks
def node(i, name, **p):
    return {"id": i, "type": "PipeWire:Interface:Node",
            "info": {"props": dict({"node.name": name, "media.class": "Audio/Sink"}, **p)}}


dump = [node(1, "alsa_output.pci-0000_00_1f.3.analog-stereo", **{"device.api": "alsa"}),
        node(2, "bluez_output.00_11_22_33_44_55.1", **{"device.api": "bluez5"}),
        node(3, "raop_sink.Someones-MacBook-Air.local.ipv4", **{"node.description": "AirPlay"}),
        node(4, "ciayn-audio-sink", **{"node.virtual": "true"}),
        node(5, "alsa_output.x", **{"node.description": "x", "node.virtual": "true"})]
kinds = {mc.props(n)["node.name"]: mc.classify_sink(n) for n in dump}
check(list(kinds.values()) == ["alsa", "bluetooth", "refused", "refused", "refused"], f"sink classes {kinds}")
allow = {n["info"]["props"]["node.name"] for n in dump}
check(mc.check_sink(dump, "alsa_output.pci-0000_00_1f.3.analog-stereo", allow) == "alsa", "listed ALSA sink allowed")
check(refused(lambda: mc.check_sink(dump, "raop_sink.Someones-MacBook-Air.local.ipv4", allow)),
      "AirPlay refused even when listed")
check(refused(lambda: mc.check_sink(dump, "bluez_output.00_11_22_33_44_55.1", set())), "unlisted sink refused")
check(refused(lambda: mc.check_sink(dump, "alsa_output.gone", {"alsa_output.gone"})), "absent sink refused")

# rates (the real speakers' EnumFormat, from the M20 preflight)
spk = [{"rate": {"default": 48000, "min": 44100, "max": 48000}}]
check(mc.supports_rate(spk, 44100) and mc.supports_rate(spk, 48000) and not mc.supports_rate(spk, 96000),
      "speaker range 44100-48000: 96000 unsupported")
check(mc.supports_rate([{"rate": {"default": 48000, "alt1": 44100, "alt2": 48000, "min": 44100, "max": 48000}}], 44100),
      "enum with alternatives")
check(not mc.supports_rate([{"rate": 48000}], 44100) and mc.supports_rate([{"rate": [44100, 48000]}], 44100),
      "fixed rate / list")
check(mc.rate_decision(spk, 44100, True, True) == (True, []), "44100: allowed with rehearsal + A6")
check(not mc.rate_decision(spk, 44100, False, True)[0] and not mc.rate_decision(spk, 44100, True, False)[0],
      "44100: refused without rehearsal or without A6")
check(not mc.rate_decision(spk, 96000, True, True)[0], "96000: refused")
check(not mc.rate_decision([{"rate": 48000}], 44100, True, True)[0], "44100 on a 48000-only device: refused")
neg = [{"id": 9, "type": "PipeWire:Interface:Node",
        "info": {"props": {"node.name": "d"}, "params": {"Format": [{"rate": 48000}]}}}]
check(mc.negotiated_rate(neg, "d") == 48000 and mc.negotiated_rate(neg, "x") is None, "negotiated rate = Format")

# default sink metadata
md = [{"id": 30, "type": "PipeWire:Interface:Metadata", "props": {"metadata.name": "default"},
       "metadata": [{"subject": 0, "key": "default.audio.sink", "value": {"name": "alsa_output.a"}},
                    {"subject": 0, "key": "default.configured.audio.sink", "value": '{"name":"bluez_output.b"}'}]}]
check(mc.default_sink(md) == ("alsa_output.a", "bluez_output.b"), "default sink: effective and configured")

# data trees
with tempfile.TemporaryDirectory() as home:
    os.makedirs(os.path.join(home, ".config", "CiAYN", "presets"))
    with open(os.path.join(home, ".config", "CiAYN", "presets", "a.json"), "w") as f:
        f.write("{}")
    a = mc.data_snapshot(home)
    with open(os.path.join(home, ".config", "CiAYN", "presets", "a.json"), "w") as f:
        f.write('{"x": 1}')
    os.makedirs(os.path.join(home, ".local", "lib", "ciayn"))
    b = mc.data_snapshot(home)
    d = mc.diff_snapshots(a, b)
    check(("~/.config/CiAYN", "presets/a.json") in [(x[0], x[1]) for x in d], "a changed preset is a difference")
    check(any(x[0] == "~/.local/lib/ciayn" for x in d), "a new install tree is a difference")
    un = mc.unexpected_changes(d, [r"^~/\.local/lib/ciayn/"])
    check([x[0] for x in un] == ["~/.config/CiAYN"], "only approved patterns are excused (presets are not)")

# preflight: blockers and baseline comparison
base = {"versions": {"wireplumber": "0.5.19", "wireplumber_supported": True},
        "services": {u: {"ActiveState": "active", "MainPID": str(i)} for i, u in
                     enumerate(("pipewire.service", "wireplumber.service", "pipewire-pulse.service"), 10)},
        "graph": {"ciayn_nodes": [], "default_sink": "alsa_output.a", "configured_default_sink": None,
                  "settings": {"clock.rate": "48000", "clock.allowed-rates": "[ 48000 ]", "clock.force-rate": "0"}},
        "ciayn": {"test_units": [], "dropins": [], "runtime_files": [], "installed_tree": False, "launchers": [],
                  "guard_files": [], "unit_files": []},
        "data_trees": {"~/.config/CiAYN": None}}
check(preflight.blockers(base) == [], "clean session: no blocker")
bad = copy.deepcopy(base)
bad["versions"].update(wireplumber="0.5.20", wireplumber_supported=False)
bad["graph"]["default_sink"] = "ciayn-audio-sink"
bad["ciayn"]["dropins"] = ["/run/user/1000/systemd/user/wireplumber.service.d/50-ciayn-gate-guard.conf"]
bl = preflight.blockers(bad)
check(len(bl) == 3 and "0.5.20" in bl[0], f"blockers: version, CiAYN default, drop-in ({len(bl)})")
after = copy.deepcopy(base)
after["services"]["wireplumber.service"]["MainPID"] = "99"
after["graph"]["settings"]["clock.force-rate"] = "44100"
after["graph"]["configured_default_sink"] = "bluez_output.b"
after["data_trees"]["~/.config/CiAYN"] = {"presets": "dir"}
ch = preflight.compare(base, after)
want = ("wireplumber.service MainPID 11 -> 99", "settings clock.force-rate: 0 -> 44100",
        "configured_default_sink: None -> bluez_output.b", "data tree ~/.config/CiAYN/.: absent -> present",
        "data tree ~/.config/CiAYN/presets: None -> dir")
check(sorted(ch) == sorted(want), f"compare: WirePlumber PID, force-rate, configured default, presets tree {ch}")
check(preflight.compare(base, copy.deepcopy(base)) == [], "compare: identical -> no change")

# WirePlumber state: semantic comparison (tests/live/wp_state.py)
ws = mc.wp_state
SP0 = """[stream-properties]
Output/Audio:application.name:Brave={"channelMap":["FL", "FR"], "volume":1.000000, "mute":false, "channelVolumes":[1.000000, 1.000000]}
Output/Audio:media.name:ciayn-old-m15={"volume":1.0, "mute":false}
"""
DR0 = """[default-routes]
bluez_card.AA:output:headset-output={"mute":false, "latencyOffsetNsec":0, "channelMap":["FL", "FR"], "channelVolumes":[0.18, 0.18]}
bluez_card.AA:profile:a2dp-sink=["headset-output"]
"""


def wp_snap(files):
    with tempfile.TemporaryDirectory() as d:
        for n, t in files.items():
            with open(os.path.join(d, n), "w") as f:
                f.write(t)
        return ws.snapshot(d)


base_ws = wp_snap({"stream-properties": SP0, "default-routes": DR0})
reorder = SP0.replace('"volume":1.000000, "mute":false, "channelVolumes":[1.000000, 1.000000]',
                      '"mute":false, "channelVolumes":[1.000000, 1.000000], "volume":1.000000')
check(ws.classify(base_ws, wp_snap({"stream-properties": reorder, "default-routes": DR0}), []) == ([], []),
      "wp_state: JSON key order only -> equal")
un, ac = ws.classify(base_ws, wp_snap({"stream-properties": SP0, "default-routes": DR0.replace("0.18, 0.18", "0.09, 0.09")}),
                     ["bluez_card.AA"])
check(un == [] and len(ac) == 1 and "channelVolumes" in ac[0], f"wp_state: earbud volume change -> accounted {ac}")
un, ac = ws.classify(base_ws, wp_snap({"stream-properties": SP0, "default-routes": DR0 +
                                       'bluez_card.AA:input:headset-input={"mute":false}\n'}), ["bluez_card.AA"])
check(un == [] and len(ac) == 1, "wp_state: new route of a connected card -> accounted")
un, ac = ws.classify(base_ws, wp_snap({"stream-properties": SP0, "default-routes": DR0 +
                                       'bluez_card.BB:input:headset-input={"mute":false}\n'}), ["bluez_card.AA"])
check(len(un) == 1 and ac == [], "wp_state: new route of a card that is not present -> unexpected")
for label, sp in (("new pw-play stream entry", SP0 + 'Output/Audio:application.name:pw-play={"volume":1.0}\n'),
                  ("new entry of a user app", SP0 + 'Output/Audio:application.name:Firefox={"volume":1.0}\n'),
                  ("historical ciayn entry's volume changed", SP0.replace('ciayn-old-m15={"volume":1.0', 'ciayn-old-m15={"volume":0.5')),
                  ("removed entry", SP0.split("Output/Audio:media.name")[0]),
                  ("non-volume field changed", SP0.replace('["FL", "FR"]', '["FL", "FR", "LFE"]', 1)),
                  ("garbled file", SP0 + "this is not a key file line\n")):
    un, ac = ws.classify(base_ws, wp_snap({"stream-properties": sp, "default-routes": DR0}), ["bluez_card.AA"])
    check(len(un) >= 1 and ac == [], f"wp_state: {label} -> unexpected {un}")
un, _ = ws.classify(base_ws, wp_snap({"stream-properties": SP0, "default-routes": DR0, "default-nodes": "[default-nodes]\n"}), [])
check(un == ["default-nodes: file created"], f"wp_state: new default-nodes file -> unexpected {un}")
check(ws.classify(None, base_ws, [])[0] == ["state directory created"], "wp_state: directory created -> unexpected")
check(ws.classify_default("alsa_output.a", "bluez_output.b", None, None)[0] == [], "default: BT connect, configured none -> accounted")
check(ws.classify_default("alsa_output.a", "ciayn-test-out", None, None)[0] != [], "default: -> a test node -> unexpected")
check(ws.classify_default("alsa_output.a", "raop_sink.x", None, None)[0] != [], "default: -> AirPlay -> unexpected")
check(ws.classify_default("alsa_output.a", "alsa_output.a", None, "bluez_output.b")[0] != [],
      "default: configured default changed -> unexpected")
# preflight compare: semantic WirePlumber state, accounted default change
b2 = copy.deepcopy(base)
b2["wp_state"], b2["cards"] = base_ws, ["bluez_card.AA"]
a2 = copy.deepcopy(b2)
a2["wp_state"] = wp_snap({"stream-properties": reorder, "default-routes": DR0.replace("0.18, 0.18", "0.33, 0.33")})
a2["graph"]["default_sink"] = "bluez_output.AA.1"
a2["data_trees"]["~/.local/state/wireplumber"] = {"stream-properties": "x"}
a3 = copy.deepcopy(b2)
a3["cards"] = []   # the earbuds left: their profile changed on the way out
a3["wp_state"]["default-routes"]["default-routes"]["bluez_card.AA:profile:a2dp-sink"] = []
acc = []
check(preflight.compare(b2, a3, acc) == [] and len(acc) == 1, f"compare: profile of a card that left -> accounted {acc}")
acc = []
check(preflight.compare(b2, a2, acc) == [] and len(acc) == 2, f"compare: user volume + BT default -> accounted only {acc}")
a2["wp_state"]["stream-properties"]["stream-properties"]["Output/Audio:application.name:pw-cat"] = {"volume": 1.0}
check(len(preflight.compare(b2, a2, [])) == 1, "compare: a test stream entry -> unexpected")

print(f"\n{len(FAILS)} failure(s)")
sys.exit(1 if FAILS else 0)
