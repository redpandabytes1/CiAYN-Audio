#!/usr/bin/env python3
"""Deterministic tests for tools/ciayn-routing (no PipeWire, no systemctl).

Install/uninstall run in a temporary fake HOME; graph analysis runs on
synthetic pw-dump JSON. Usage: ciayn_routing_test.py <path to ciayn-routing>
"""

import contextlib
import importlib.machinery
import importlib.util
import io
import json
import os
import sys
import tempfile

FAILURES = []


def check(ok, name):
    print(("[PASS] " if ok else "[FAIL] ") + name)
    if not ok:
        FAILURES.append(name)


def load(path):
    loader = importlib.machinery.SourceFileLoader("ciayn_routing", path)
    spec = importlib.util.spec_from_loader("ciayn_routing", loader)
    module = importlib.util.module_from_spec(spec)
    loader.exec_module(module)
    return module


def quiet(fn, *args, **kw):
    lines = []
    result = fn(*args, log=lines.append, **kw)
    return result, lines


def make_binary(directory, content=b"#!/bin/sh\necho ciayn\n"):
    path = os.path.join(directory, "ciayn-audio")
    with open(path, "wb") as f:
        f.write(content)
    os.chmod(path, 0o755)
    return path


def snapshot(root):
    files = {}
    for base, _, names in os.walk(root):
        for n in names:
            p = os.path.join(base, n)
            with open(p, "rb") as f:
                files[os.path.relpath(p, root)] = f.read()
    return files


def test_install_uninstall(cr):
    with tempfile.TemporaryDirectory() as tmp:
        home = os.path.join(tmp, "home")
        src = os.path.join(tmp, "src")
        os.makedirs(src)
        binary = make_binary(src)

        # Unrelated user configuration that must never be touched.
        unrelated = {
            ".config/systemd/user/other.service": b"[Service]\nExecStart=/bin/true\n",
            ".config/wireplumber/wireplumber.conf.d/user.conf": b"# mine\n",
            ".config/pipewire/pipewire.conf.d/mine.conf": b"# mine\n",
        }
        for rel, data in unrelated.items():
            p = os.path.join(home, rel)
            os.makedirs(os.path.dirname(p), exist_ok=True)
            with open(p, "wb") as f:
                f.write(data)
        before = snapshot(home)

        paths = cr.Paths(home)
        check(paths.unit == os.path.join(home, ".config/systemd/user/ciayn-audio.service")
              and paths.binary == os.path.join(home, ".local/lib/ciayn-audio/ciayn-audio")
              and paths.manifest == os.path.join(home, ".local/share/ciayn-audio/manifest.json"),
              "Isolated --home paths ignore XDG variables and stay inside the fake HOME")

        manifest, _ = quiet(cr.install, paths, binary, "demo")
        unit = open(paths.unit).read()
        check(os.access(paths.binary, os.X_OK) and open(paths.binary, "rb").read() == open(binary, "rb").read(),
              "install copies the binary (executable)")
        check(f"ExecStart={paths.binary} --smart --preset demo --preset-dir {paths.presets}" in unit
              and "Restart=on-failure" in unit and "PartOf=pipewire.service" in unit
              and "WantedBy=pipewire.service" in unit,
              "unit file runs --smart with the preset, restarts on failure, follows PipeWire")
        check(set(manifest["files"]) == {paths.binary, paths.unit}
              and all(e["backup"] is None for e in manifest["files"].values()),
              "manifest lists exactly the two installed files, no backups needed")
        after = snapshot(home)
        check(all(after[k] == v for k, v in before.items()),
              "install leaves unrelated systemd/WirePlumber/PipeWire files untouched")
        check(not any("wireplumber" in k or "pipewire" in k for k in set(after) - set(before)),
              "install writes no WirePlumber or PipeWire configuration")

        # Idempotent re-install: no backups of our own files.
        manifest2, _ = quiet(cr.install, paths, binary, "neutral")
        check(not any(".ciayn-backup-" in n for n in os.listdir(os.path.dirname(paths.unit)))
              and "--preset neutral" in open(paths.unit).read(),
              "re-install overwrites its own files without creating backups")

        removed, _ = quiet(cr.uninstall, paths)
        final = snapshot(home)
        check(removed and final == before,
              "uninstall removes everything it installed; HOME is byte-identical to before")
        again, _ = quiet(cr.uninstall, paths)
        check(not again, "second uninstall is a harmless no-op")


def test_backup_and_restore(cr):
    with tempfile.TemporaryDirectory() as tmp:
        home = os.path.join(tmp, "home")
        binary = make_binary(tmp)
        paths = cr.Paths(home)
        os.makedirs(os.path.dirname(paths.unit))
        foreign = b"[Unit]\nDescription=someone else's unit with our name\n"
        with open(paths.unit, "wb") as f:
            f.write(foreign)

        manifest, lines = quiet(cr.install, paths, binary)
        backup = manifest["files"][paths.unit]["backup"]
        check(backup is not None and open(backup, "rb").read() == foreign
              and any("backed up" in l for l in lines),
              "a pre-existing foreign file is backed up, never overwritten")
        quiet(cr.install, paths, binary)
        m2 = cr.load_manifest(paths)
        check(m2["files"][paths.unit]["backup"] == backup and open(backup, "rb").read() == foreign,
              "re-install keeps the original backup reference")
        quiet(cr.uninstall, paths)
        check(open(paths.unit, "rb").read() == foreign and not os.path.exists(backup),
              "uninstall restores the original file from its backup")


def test_modified_file_kept(cr):
    with tempfile.TemporaryDirectory() as tmp:
        home = os.path.join(tmp, "home")
        paths = cr.Paths(home)
        quiet(cr.install, paths, make_binary(tmp))
        with open(paths.unit, "a") as f:
            f.write("# user edit\n")
        _, lines = quiet(cr.uninstall, paths)
        check(os.path.exists(paths.unit + ".ciayn-modified") and not os.path.exists(paths.binary)
              and any("modified" in l for l in lines),
              "a file edited after installation is kept (renamed), not deleted")


def test_install_rejects_missing_binary(cr):
    with tempfile.TemporaryDirectory() as tmp:
        paths = cr.Paths(os.path.join(tmp, "home"))
        try:
            cr.install(paths, os.path.join(tmp, "missing"), log=lambda _: None)
            ok = False
        except RuntimeError:
            ok = True
        check(ok and not os.path.exists(paths.unit), "install refuses a missing binary and writes nothing")


def test_reinstall_keeps_earliest_backup(cr):
    with tempfile.TemporaryDirectory() as tmp:
        home = os.path.join(tmp, "home")
        binary = make_binary(tmp)
        paths = cr.Paths(home)
        os.makedirs(os.path.dirname(paths.unit))
        foreign = b"[Unit]\nDescription=the user's original unit\n"
        with open(paths.unit, "wb") as f:
            f.write(foreign)
        m1, _ = quiet(cr.install, paths, binary)
        first_backup = m1["files"][paths.unit]["backup"]
        with open(paths.unit, "a") as f:
            f.write("# user edit of the CiAYN unit\n")
        m2, lines = quiet(cr.install, paths, binary)
        check(m2["files"][paths.unit]["backup"] == first_backup
              and open(first_backup, "rb").read() == foreign
              and os.path.exists(paths.unit + ".ciayn-modified")
              and any("modified" in l for l in lines),
              "re-install over an edited CiAYN file keeps the EARLIEST foreign backup; "
              "the edit is set aside as .ciayn-modified")
        quiet(cr.uninstall, paths)
        check(open(paths.unit, "rb").read() == foreign and not os.path.exists(first_backup),
              "uninstall then restores the user's original file, not the edited CiAYN file")


def test_failed_install_is_recoverable(cr):
    with tempfile.TemporaryDirectory() as tmp:
        home = os.path.join(tmp, "home")
        binary = make_binary(tmp)
        paths = cr.Paths(home)
        os.makedirs(os.path.dirname(paths.unit))
        foreign = b"[Unit]\nDescription=foreign\n"
        with open(paths.unit, "wb") as f:
            f.write(foreign)
        before = snapshot(home)
        # Fault injection: writing the unit fails after the foreign file was moved.
        os.mkdir(paths.unit + ".ciayn-tmp")
        try:
            quiet(cr.install, paths, binary)
            failed = False
        except OSError:
            failed = True
        os.rmdir(paths.unit + ".ciayn-tmp")
        m = cr.load_manifest(paths)
        backup = m and m["files"].get(paths.unit, {}).get("backup")
        check(failed and m is not None and not m.get("complete") and backup
              and open(backup, "rb").read() == foreign,
              "an install that fails midway has already recorded the backup in the manifest")
        removed, _ = quiet(cr.uninstall, paths)
        check(removed and snapshot(home) == before,
              "uninstall after a failed install restores HOME byte-for-byte")


def test_lost_manifest(cr):
    with tempfile.TemporaryDirectory() as tmp:
        home = os.path.join(tmp, "home")
        binary = make_binary(tmp)
        paths = cr.Paths(home)
        quiet(cr.install, paths, binary, "demo")
        os.remove(paths.manifest)
        _, lines = quiet(cr.install, paths, binary, "neutral")
        backups = [n for d in (os.path.dirname(paths.unit), paths.lib_dir)
                   for n in os.listdir(d) if ".ciayn-backup-" in n]
        check(not backups and any("earlier install" in l for l in lines),
              "with a lost manifest, CiAYN's own files are recognised (no backups of our own files)")
        quiet(cr.uninstall, paths)
        check(not os.path.exists(paths.unit) and not os.path.exists(paths.binary),
              "uninstall then removes them completely")


def test_wants_link_and_unit_hardening(cr):
    with tempfile.TemporaryDirectory() as tmp:
        home = os.path.join(tmp, "home")
        paths = cr.Paths(home)
        quiet(cr.install, paths, make_binary(tmp))
        unit = open(paths.unit).read()
        check("RestartPreventExitStatus=3" in unit and "StartLimitBurst=5" in unit
              and "StartLimitIntervalSec=60" in unit and unit.startswith(cr.UNIT_HEADER),
              "unit: no restart loop on an instance conflict (exit 3), bounded start limit, header")
        link = cr.wants_link(paths)
        os.makedirs(os.path.dirname(link))
        os.symlink(paths.unit, link)
        _, lines = quiet(cr.uninstall, paths)
        check(not os.path.lexists(link) and not os.path.exists(os.path.dirname(link)),
              "uninstall removes a leftover pipewire.service.wants autostart link to our unit")


def test_enable_single_instance(cr):
    import argparse
    with tempfile.TemporaryDirectory() as tmp:
        paths = cr.Paths(os.path.join(tmp, "home"))
        args = argparse.Namespace(persistent=False, target_sink=None, binary=make_binary(tmp),
                                  preset="neutral")
        calls = []
        saved = (cr.active, cr.pw_dump, cr.run)
        try:
            cr.run = lambda cmd, check=False: calls.append(cmd) or \
                type("R", (), {"returncode": 0, "stdout": "", "stderr": ""})()
            cr.active = lambda unit: unit == cr.UNIT_NAME
            cr.pw_dump = lambda: base_graph()
            with contextlib.redirect_stderr(io.StringIO()):
                rc1 = cr.cmd_enable(args, paths)
            cr.active = lambda unit: False
            with contextlib.redirect_stderr(io.StringIO()):
                rc2 = cr.cmd_enable(args, paths)
            cr.pw_dump = lambda: [n for n in base_graph() if n["id"] not in (20, 21)]
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                rc3 = cr.cmd_enable(args, paths)
        finally:
            cr.active, cr.pw_dump, cr.run = saved
        starts = [c for c in calls if c and c[0] == "systemd-run"]
        check(rc1 == 1 and rc2 == 1 and rc3 == 0 and len(starts) == 1
              and "--property=RestartPreventExitStatus=3" in starts[0],
              "enable refuses while another CiAYN unit or a CiAYN node is running; "
              "otherwise starts exactly one transient unit (no restart on exit 3)")


# ---------------------------------------------------------------- graph analysis

def node(i, name, media_class, group=None):
    props = {"node.name": name, "media.class": media_class}
    if group:
        props["node.link-group"] = group
    return {"id": i, "type": "PipeWire:Interface:Node", "info": {"props": props}}


def link(i, out_node, in_node):
    return {"id": i, "type": "PipeWire:Interface:Link",
            "info": {"output-node-id": out_node, "input-node-id": in_node}}


def meta(name, items):
    return {"id": 900 + len(name), "type": "PipeWire:Interface:Metadata",
            "props": {"metadata.name": name}, "metadata": items}


def base_graph(default="alsa_out"):
    return [
        node(10, "alsa_out", "Audio/Sink"),
        node(11, "other_sink", "Audio/Sink"),
        node(20, "ciayn-audio-sink", "Audio/Sink", "ciayn-audio"),
        node(21, "ciayn-audio-output", "Stream/Output/Audio", "ciayn-audio"),
        node(30, "firefox", "Stream/Output/Audio"),
        node(31, "recorder", "Stream/Input/Audio"),
        meta("default", [{"subject": 0, "key": "default.audio.sink", "type": "Spa:String:JSON",
                          "value": {"name": default}}]),
    ]


def test_graph_analysis(cr):
    healthy = base_graph() + [link(1, 30, 20), link(2, 30, 20), link(3, 21, 10), link(4, 21, 10),
                              link(5, 30, 31)]   # a recorder tapping the app is not a duplicate
    r = cr.analyse_graph(healthy)
    check(r["healthy"] and r["running"] and r["main_node_id"] == 20 and r["stream_node_id"] == 21
          and r["streams_into_ciayn"] == ["firefox"] and r["ciayn_output_to"] == ["alsa_out"]
          and r["default_sink"] == "alsa_out" and not r["bypassed"],
          "healthy graph: app -> CiAYN -> default sink, recorder tap allowed")

    dup = base_graph() + [link(1, 30, 20), link(2, 21, 10), link(3, 30, 10)]
    r = cr.analyse_graph(dup)
    check(not r["healthy"] and any("duplicate path" in i for i in r["issues"]),
          "duplicate playback (app -> CiAYN and app -> sink) is detected")

    fb = base_graph() + [link(1, 21, 20)]
    r = cr.analyse_graph(fb)
    check(any("feedback" in i for i in r["issues"]), "feedback CiAYN output -> CiAYN sink is detected")

    two = base_graph() + [link(1, 30, 20), link(2, 21, 10), link(3, 21, 11)]
    r = cr.analyse_graph(two)
    check(any("several sinks" in i for i in r["issues"]), "CiAYN output to two sinks is detected")

    nonsink = base_graph() + [link(1, 21, 31)]
    r = cr.analyse_graph(nonsink)
    check(any("non-sink" in i for i in r["issues"]), "CiAYN output linked to a non-sink is detected")

    r = cr.analyse_graph(base_graph(default="ciayn-audio-sink"))
    check(any("default sink" in i for i in r["issues"]), "CiAYN as default sink is flagged")

    dangling = base_graph() + [link(1, 30, 20)]
    r = cr.analyse_graph(dangling)
    check(any("not connected" in i for i in r["issues"]),
          "applications feeding CiAYN with an unconnected output are flagged")

    bypassed = base_graph() + [link(1, 30, 10),
                               meta("filters", [{"subject": 20, "key": "filter.smart.disabled",
                                                 "type": "Spa:String:JSON", "value": True}])]
    r = cr.analyse_graph(bypassed)
    check(r["bypassed"] and r["healthy"] and r["streams_into_ciayn"] == [],
          "bypass via filters metadata is reported; direct routing is healthy")

    off = [n for n in base_graph() if n["id"] not in (20, 21)] + [link(1, 30, 10)]
    r = cr.analyse_graph(off)
    check(not r["running"] and r["healthy"] and r["main_node_id"] is None,
          "CiAYN not running: direct routing is reported healthy")

    chosen = base_graph() + [link(1, 30, 20),
                             meta("default", [{"subject": 0, "key": "default.configured.audio.sink",
                                               "type": "Spa:String:JSON",
                                               "value": {"name": "ciayn-audio-sink"}}])]
    r = cr.analyse_graph(chosen)
    out = io.StringIO()
    cr.print_default_warning(r, out)
    check(any("selected as the default output" in i for i in r["issues"])
          and any(l.startswith("wpctl set-default 10") for l in r["recovery"])
          and not any("ciayn" in l.split("#")[0] for l in r["recovery"])
          and "WARNING" in out.getvalue(),
          "CiAYN selected as default by the user: issue, WARNING and recovery commands "
          "naming the real outputs")
    r = cr.analyse_graph(base_graph())
    check(r["recovery"] == [], "no warning or recovery hint in a normal graph")

    r = cr.analyse_graph(base_graph() + [node(22, "ciayn-audio-sink", "Audio/Sink", "ciayn-audio")])
    check(any("more than one" in i for i in r["issues"]), "two CiAYN instances are flagged")


def test_status_details(cr):
    g = base_graph() + [link(1, 30, 20), link(2, 21, 10)]
    for o in g:
        if o.get("id") == 21:
            o["info"]["params"] = {"Format": [{"mediaType": "audio", "rate": 44100}],
                                   "ProcessLatency": [{"quantum": 0.0, "rate": 751, "ns": 0}]}
        if o.get("id") == 20:
            # As in the real graph: the pid is on the owning client.
            o["info"]["props"]["client.id"] = 85
        if o.get("id") == 10:
            o["info"]["props"]["node.description"] = "Speakers"
    g.append({"id": 85, "type": "PipeWire:Interface:Client",
              "info": {"props": {"application.name": "ciayn-audio", "application.process.id": 4242}}})
    g.append(meta("settings", [{"subject": 0, "key": "clock.rate", "value": 48000},
                               {"subject": 0, "key": "clock.quantum", "value": 1024}]))
    r = cr.analyse_graph(g)
    check(r["sample_rate"] == 44100 and r["sample_rate_source"] == "ciayn-output-format"
          and r["latency_samples"] == 751 and r["graph_quantum"] == 1024 and r["process_id"] == 4242,
          "status: rate from CiAYN's negotiated format, reported DSP latency, quantum, "
          "process id from the owning client")
    check([o["name"] for o in r["outputs"]] == ["alsa_out", "other_sink"]
          and r["current_output"] == {"id": 10, "name": "alsa_out", "description": "Speakers",
                                      "is_default": True},
          "status: physical outputs listed (CiAYN excluded), current default output identified")
    idle = [n for n in base_graph() if n["id"] not in (20, 21)] + \
        [meta("settings", [{"subject": 0, "key": "clock.rate", "value": 48000}])]
    r = cr.analyse_graph(idle)
    check(r["sample_rate"] == 48000 and r["sample_rate_source"] == "graph-clock"
          and r["latency_samples"] is None,
          "status: without CiAYN the graph clock rate is reported and no DSP latency is claimed")
    check(cr.preset_from_argv(["/x/ciayn-audio", "--smart", "--preset", "demo"]) == "demo"
          and cr.preset_from_argv(["/x/ciayn-audio", "--smart"]) == "neutral"
          and cr.preset_from_argv(None) is None,
          "running preset parsed from the process arguments (default neutral)")
    env = {"XDG_RUNTIME_DIR": "/run/user/1000"}
    check(cr.control_socket_from_argv(["/x/ciayn-audio", "--smart"], env) == "/run/user/1000/ciayn-audio/control.sock"
          and cr.control_socket_from_argv(["/x/ciayn-audio", "--smart", "--control-socket", "/a/b.sock"], env) == "/a/b.sock"
          and cr.control_socket_from_argv(["/x/ciayn-audio", "--control-socket", "none"], env) is None
          and cr.control_socket_from_argv(["/x/ciayn-audio"], {}) is None
          and cr.control_socket_from_argv(None, env) is None
          and not cr.socket_present("/nonexistent/control.sock"),
          "status.control_socket: from --control-socket / default path, none when disabled or unknown")


def test_status_unavailable(cr):
    import argparse
    saved = cr.pw_dump

    def fail():
        raise RuntimeError("pw-dump failed: is PipeWire running?")
    try:
        cr.pw_dump = fail
        out = io.StringIO()
        with tempfile.TemporaryDirectory() as tmp, contextlib.redirect_stdout(out):
            rc = cr.cmd_status(argparse.Namespace(json=True, no_systemctl=True),
                               cr.Paths(os.path.join(tmp, "home")))
    finally:
        cr.pw_dump = saved
    d = json.loads(out.getvalue())
    check(rc == 3 and d["pipewire"] == "unavailable" and not d["running"] and d["outputs"] == []
          and "PipeWire" in d["error"] and d["control_socket"] is None,
          "status --json with PipeWire unavailable: exit 3 and a complete JSON report")


def test_restart_and_preset_info(cr):
    import argparse
    with tempfile.TemporaryDirectory() as tmp:
        paths = cr.Paths(os.path.join(tmp, "home"))
        binary = make_binary(tmp)
        calls = []
        R = type("R", (), {"returncode": 0, "stdout": "", "stderr": ""})
        state = {"transient": True, "graph": base_graph()}
        saved = (cr.active, cr.pw_dump, cr.run)
        try:
            def fake_run(cmd, check=False):
                calls.append(cmd)
                if cmd[:3] == ["systemctl", "--user", "stop"]:
                    state["transient"] = False
                    state["graph"] = [n for n in base_graph() if n["id"] not in (20, 21)]
                return R()
            cr.run = fake_run
            cr.active = lambda unit: unit == cr.TRANSIENT_UNIT + ".service" and state["transient"]
            cr.pw_dump = lambda: state["graph"]
            args = argparse.Namespace(preset="demo", target_sink=None, binary=binary, persistent=False)
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                rc = cr.cmd_restart(args, paths)
            stops = [c for c in calls if c[:3] == ["systemctl", "--user", "stop"]]
            starts = [c for c in calls if c and c[0] == "systemd-run"]
            check(rc == 0 and len(stops) == 1 and len(starts) == 1
                  and calls.index(stops[0]) < calls.index(starts[0])
                  and starts[0][-4:] == ["--preset", "demo", "--preset-dir", paths.presets],
                  "restart --preset demo: stops the transient unit, waits for CiAYN to go, "
                  "starts it with the new preset")
            calls.clear()
            cr.active = lambda unit: unit == cr.UNIT_NAME
            with contextlib.redirect_stderr(io.StringIO()):
                rc = cr.cmd_restart(args, paths)
            check(rc == 1 and not calls, "restart refuses while the installed unit is in use")
        finally:
            cr.active, cr.pw_dump, cr.run = saved
        err = io.StringIO()
        # Independent of the caller's environment ($CIAYN_PRESET_INFO wins).
        saved_env = os.environ.pop("CIAYN_PRESET_INFO", None)
        try:
            with contextlib.redirect_stderr(err):
                rc = cr.main(["--binary", os.path.join(tmp, "nowhere", "ciayn-audio"),
                              "preset-info", "--preset", "demo"])
        finally:
            if saved_env is not None:
                os.environ["CIAYN_PRESET_INFO"] = saved_env
        check(rc == 2 and "not found" in err.getvalue(),
              "preset-info with a missing ciayn-preset-info: exit 2 with a clear message")

        # --values is passed through unchanged as one argument (M16).
        calls = []
        R = type("R", (), {"returncode": 0, "stdout": "{}", "stderr": ""})
        saved_run = cr.run
        saved_env = os.environ.get("CIAYN_PRESET_INFO")
        os.environ["CIAYN_PRESET_INFO"] = sys.executable   # any executable path
        try:
            cr.run = lambda cmd, check=False: (calls.append(cmd), R())[1]
            vals = '{"limiter.ceiling_db": -3}'
            with contextlib.redirect_stdout(io.StringIO()):
                rc = cr.main(["preset-info", "--preset", "demo", "--rate", "44100", "--values", vals])
                rc2 = cr.main(["preset-info", "--preset", "neutral"])
        finally:
            cr.run = saved_run
            if saved_env is None:
                os.environ.pop("CIAYN_PRESET_INFO", None)
            else:
                os.environ["CIAYN_PRESET_INFO"] = saved_env
        check(rc == 0 and rc2 == 0 and calls[0][1:] == ["--preset", "demo", "--rate", "44100", "--values", vals]
              and "--values" not in calls[1],
              "preset-info --values: passed through as one argument; absent when not given")


def test_presets_m17(cr):
    import argparse
    with tempfile.TemporaryDirectory() as tmp:
        home = os.path.join(tmp, "home")
        paths = cr.Paths(home)
        check(paths.presets == os.path.join(home, ".config", "CiAYN", "presets"),
              "preset directory: <config>/CiAYN/presets")
        binary = make_binary(tmp)
        quiet(cr.install, paths, binary)
        unit = open(paths.unit).read()
        check(f"--smart --preset startup --preset-dir {paths.presets}\n" in unit,
              "install default: ExecStart reads the startup selection of the absolute preset directory")
        cid = "custom:" + "ab" * 16
        quiet(cr.install, paths, binary, cid, preset_dir="/srv/my presets/100%")
        unit = open(paths.unit).read()
        check(f'--preset {cid} --preset-dir "/srv/my presets/100%%"' in unit,
              "install custom:<id> with an unusual directory: quoted, % escaped")
        quiet(cr.uninstall, paths)

        good = all(cr.preset_choice(v) == v for v in ("neutral", "demo", "startup", cid))
        bad = 0
        for v in ("custom:", "custom:../x", "custom:" + "AB" * 16, "loud", "Demo"):
            try:
                cr.preset_choice(v)
            except argparse.ArgumentTypeError:
                bad += 1
        check(good and bad == 5, "preset values: neutral, demo, startup, custom:<32 hex> only")

        calls = []
        saved = (cr.active, cr.pw_dump, cr.run)
        try:
            cr.run = lambda cmd, check=False: calls.append(cmd) or \
                type("R", (), {"returncode": 0, "stdout": "", "stderr": ""})()
            cr.active = lambda unit: False
            cr.pw_dump = lambda: [n for n in base_graph() if n["id"] not in (20, 21)]
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                rc = cr.main(["--binary", binary, "enable"])
                rc2 = cr.main(["--binary", binary, "enable", "--preset", cid, "--preset-dir", "/tmp/p"])
                rc3 = cr.main(["--binary", binary, "enable", "--preset-dir", "relative"])
        except SystemExit as e:
            rc3 = e.code
        finally:
            cr.active, cr.pw_dump, cr.run = saved
        starts = [c for c in calls if c and c[0] == "systemd-run"]
        check(rc == 0 and len(starts) >= 1
              and starts[0][-4:] == ["--preset", "startup", "--preset-dir", cr.Paths().presets],
              "enable default: --preset startup --preset-dir <absolute default directory>")
        check(rc2 == 0 and len(starts) == 2 and starts[1][-4:] == ["--preset", cid, "--preset-dir", "/tmp/p"],
              "enable --preset custom:<id> --preset-dir DIR passed through")
        check(rc3 == 2 and len(starts) == 2, "enable with a relative --preset-dir: usage error, nothing started")


def test_cli(cr):
    with tempfile.TemporaryDirectory() as tmp:
        home = os.path.join(tmp, "home")
        binary = make_binary(tmp)
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            rc = cr.main(["--home", home, "--binary", binary, "install", "--preset", "demo"])
        check(rc == 0 and "Nothing was started" in out.getvalue()
              and os.path.exists(cr.Paths(home).unit),
              "CLI install with --home works without systemctl and starts nothing")
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            rc = cr.main(["--home", home, "enable"])
        check(rc == 2, "CLI enable refuses to run in isolated --home mode")
        with contextlib.redirect_stdout(io.StringIO()):
            rc = cr.main(["--home", home, "uninstall"])
        check(rc == 0 and not os.path.exists(cr.Paths(home).unit), "CLI uninstall with --home")


def main():
    cr = load(sys.argv[1])
    test_install_uninstall(cr)
    test_backup_and_restore(cr)
    test_modified_file_kept(cr)
    test_install_rejects_missing_binary(cr)
    test_reinstall_keeps_earliest_backup(cr)
    test_failed_install_is_recoverable(cr)
    test_lost_manifest(cr)
    test_wants_link_and_unit_hardening(cr)
    test_enable_single_instance(cr)
    test_graph_analysis(cr)
    test_status_details(cr)
    test_status_unavailable(cr)
    test_restart_and_preset_info(cr)
    test_presets_m17(cr)
    test_cli(cr)
    if FAILURES:
        print(f"\n{len(FAILURES)} ciayn-routing test(s) failed.")
        return 1
    print("\nAll ciayn-routing tests passed.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
