# SPDX-License-Identifier: GPL-3.0-or-later
"""Semantic comparison of WirePlumber's state directory (M20 P0).

~/.local/state/wireplumber is written by the user's real WirePlumber during
normal use: it re-serialises entries (JSON key order changes) and stores the
volumes the user sets, routes of Bluetooth devices that connect, etc. A hash
comparison of these files therefore fails without any test leaking into the
real session. This module compares the parsed content instead and sorts
every difference into:

  accounted   - a legitimate change by the user or a device, reported but not
                a failure: a volume / mute / latency-offset field of an
                existing entry; a route or profile of a hardware card that is
                present in the real graph (a device connecting);
  unexpected  - everything else, a failure: a new or removed file, entry or
                section; any other field change; anything that names CiAYN or
                a test tool; unparseable content.

The state files are only read, never written. Stdlib only.
"""

import hashlib
import json
import os
import re

STATE_DIR = "~/.local/state/wireplumber"

# Fields of an existing entry the user (or a device) changes in normal use.
VOLUME_FIELDS = frozenset({"volume", "mute", "channelVolumes", "latencyOffsetNsec"})
# Names that only the test suites put into a stream or node: a change that
# mentions one of them means a test stream reached the real WirePlumber.
TEST_MARKERS = re.compile(r"ciayn|pw-play|pw-cat|pw-record|pw-loopback|paplay|parec|aplay|arecord|"
                          r"speaker-test|python|measure|rehearsal|m20-", re.IGNORECASE)
HARDWARE_CARD = re.compile(r"^(alsa_card|bluez_card)\.[^:]+")
_UNPARSED = "__unparsed_sha256__"


def parse_keyfile(text):
    """GKeyFile as WirePlumber writes it: [section], then key=value lines whose
    value is JSON. {section: {key: value}}; values that are not JSON stay
    strings. Raises ValueError on a line that fits neither form."""
    sections, cur = {}, None
    for n, line in enumerate(text.splitlines(), 1):
        s = line.strip()
        if not s or s.startswith("#"):
            continue
        if s.startswith("[") and s.endswith("]"):
            cur = s[1:-1]
            if cur in sections:
                raise ValueError(f"line {n}: section [{cur}] repeated")
            sections[cur] = {}
            continue
        if cur is None or "=" not in line:
            raise ValueError(f"line {n}: not a key=value line in a section")
        key, value = line.split("=", 1)
        try:
            value = json.loads(value)
        except ValueError:
            pass
        if key in sections[cur]:
            raise ValueError(f"line {n}: key {key!r} repeated")
        sections[cur][key] = value
    return sections


def snapshot(path=STATE_DIR):
    """{relative file: parsed sections | {__unparsed_sha256__: sha}}, or None
    if the directory is absent. Subdirectories and links are recorded by
    kind, so any of them appearing is a difference."""
    path = os.path.expanduser(path)
    if not os.path.isdir(path):
        return None
    out = {}
    for base, dirs, files in os.walk(path):
        for d in sorted(dirs):
            out[os.path.relpath(os.path.join(base, d), path)] = {_UNPARSED: "dir"}
        for f in sorted(files):
            p = os.path.join(base, f)
            rel = os.path.relpath(p, path)
            if os.path.islink(p):
                out[rel] = {_UNPARSED: "link:" + os.readlink(p)}
                continue
            with open(p, "rb") as fh:
                data = fh.read()
            try:
                out[rel] = parse_keyfile(data.decode("utf-8"))
            except (UnicodeDecodeError, ValueError):
                out[rel] = {_UNPARSED: hashlib.sha256(data).hexdigest()}
    return out


def _mentions_test(*items):
    return any(TEST_MARKERS.search(json.dumps(i) if not isinstance(i, str) else i) for i in items)


def _card(key):
    m = HARDWARE_CARD.match(key)
    return m.group(0) if m else None


def classify(before, after, present_cards=()):
    """(unexpected, accounted): lists of human-readable differences between two
    snapshot() results. present_cards: device.name of the cards in the real
    graph at the start or at the end (alsa_card.*, bluez_card.*): a device
    that connected or left during the run."""
    unexpected, accounted = [], []
    if before == after:
        return unexpected, accounted
    if before is None or after is None:
        unexpected.append(f"state directory {'created' if before is None else 'removed'}")
        return unexpected, accounted
    present = set(present_cards)
    for f in sorted(set(before) | set(after)):
        a, b = before.get(f), after.get(f)
        if a == b:
            continue
        if a is None or b is None:
            unexpected.append(f"{f}: file {'created' if a is None else 'removed'}")
            continue
        if _UNPARSED in a or _UNPARSED in b:
            unexpected.append(f"{f}: content changed and is not a WirePlumber state file")
            continue
        for sec in sorted(set(a) | set(b)):
            sa, sb = a.get(sec), b.get(sec)
            if sa is None or sb is None:
                unexpected.append(f"{f} [{sec}]: section {'added' if sa is None else 'removed'}")
                continue
            for key in sorted(set(sa) | set(sb)):
                if key in sa and key in sb and sa[key] == sb[key]:
                    continue
                where = f"{f} [{sec}] {key}"
                card = _card(key)
                if key not in sb:
                    unexpected.append(f"{where}: entry removed")
                    continue
                if _mentions_test(key, sb[key]):
                    unexpected.append(f"{where}: names CiAYN or a test tool: {sb[key]!r}")
                    continue
                if key not in sa:
                    if card and card in present and f == "default-routes":
                        accounted.append(f"{where}: new route/profile of the connected card {card}")
                    else:
                        unexpected.append(f"{where}: new entry {sb[key]!r}")
                    continue
                va, vb = sa[key], sb[key]
                if isinstance(va, dict) and isinstance(vb, dict) and set(va) == set(vb):
                    fields = sorted(k for k in va if va[k] != vb[k])
                    if set(fields) <= VOLUME_FIELDS:
                        accounted.append(f"{where}: user volume/mute ({', '.join(f'{k} {va[k]} -> {vb[k]}' for k in fields)})")
                        continue
                    unexpected.append(f"{where}: fields {fields} changed")
                    continue
                if card and card in present and f == "default-routes":
                    accounted.append(f"{where}: route/profile of the connected card {card}: {va!r} -> {vb!r}")
                    continue
                unexpected.append(f"{where}: {va!r} -> {vb!r}")
    return unexpected, accounted


def hardware_sink(name):
    """True for a real ALSA / Bluetooth output name (never a CiAYN, test,
    network or virtual node)."""
    n = str(name or "")
    return n.startswith(("alsa_output.", "bluez_output.")) and not _mentions_test(n) \
        and not re.search(r"raop|airplay|tunnel|null|virtual", n, re.IGNORECASE)


def classify_default(before, after, configured_before, configured_after):
    """(unexpected, accounted) for the effective default output. A change is
    accounted only if the configured default is unchanged and both ends are
    real hardware outputs: a device connecting or leaving (the stock policy
    then picks the effective default)."""
    if before == after and configured_before == configured_after:
        return [], []
    if configured_before != configured_after:
        return [f"configured default output {configured_before!r} -> {configured_after!r}"], []
    if (before is None or hardware_sink(before)) and (after is None or hardware_sink(after)) \
            and (before or after):
        return [], [f"effective default output {before} -> {after} (configured default unchanged: "
                    f"{configured_before!r}; a device connected or left)"]
    return [f"effective default output {before!r} -> {after!r}"], []
