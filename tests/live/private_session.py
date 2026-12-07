# SPDX-License-Identifier: GPL-3.0-or-later
"""Private PipeWire + WirePlumber session for M19 safety tests.

Everything runs against a throw-away audio stack:

* its own XDG_RUNTIME_DIR (sockets), XDG_CONFIG_HOME, XDG_STATE_HOME and HOME
  under a temporary root, so no state of the user's real session is read or
  written;
* a minimal PipeWire configuration with a dummy driver and only
  ``ciayn-test-*`` null sinks: no ALSA, Bluetooth, V4L2 or D-Bus access;
* a WirePlumber profile that inherits the stock ``policy`` profile (the
  standard linking and smart-filter scripts the real session uses) but with
  every hardware monitor, D-Bus, logind, portal and state feature disabled.

The real PipeWire, WirePlumber, devices and defaults are never contacted:
every child gets the private environment, and DBUS_SESSION_BUS_ADDRESS,
NOTIFY_SOCKET, PIPEWIRE_REMOTE and PULSE_SERVER are removed from it.

Standard library only.
"""

import json
import os
import shutil
import signal
import subprocess
import tempfile
import time

PIPEWIRE_CONF = """\
context.properties = {{
    core.daemon                 = true
    core.name                   = pipewire-0
    default.clock.rate          = {rate}
    default.clock.allowed-rates = [ {allowed} ]
    default.clock.quantum       = {quantum}
    default.clock.min-quantum   = {quantum}
    default.clock.max-quantum   = {quantum}
    mem.allow-mlock             = false
    log.level                   = 2
}}
context.spa-libs = {{
    audio.convert.* = audioconvert/libspa-audioconvert
    support.*       = support/libspa-support
}}
context.modules = [
    {{ name = libpipewire-module-rt  args = {{ nice.level = -11  rtportal.enabled = false  rtkit.enabled = false }}  flags = [ ifexists nofail ] }}
    {{ name = libpipewire-module-protocol-native }}
    {{ name = libpipewire-module-profiler }}
    {{ name = libpipewire-module-metadata }}
    {{ name = libpipewire-module-access  args = {{ }} }}
    {{ name = libpipewire-module-spa-node-factory }}
    {{ name = libpipewire-module-client-node }}
    {{ name = libpipewire-module-adapter }}
    {{ name = libpipewire-module-link-factory }}
]
context.objects = [
    {{ factory = spa-node-factory
       args = {{ factory.name = support.node.driver  node.name = Dummy-Driver
                 node.group = pipewire.dummy  priority.driver = 200000 }} }}
{sinks}
]
"""

SINK_OBJECT = """\
    {{ factory = adapter
       args = {{ factory.name = support.null-audio-sink  node.name = "{name}"
                 node.description = "{name}"  media.class = Audio/Sink
                 audio.position = [ FL FR ]  monitor.channel-volumes = true
                 priority.session = {priority} }} }}"""

WIREPLUMBER_FRAGMENT = """\
wireplumber.profiles = {
  ciayn-test = {
    inherits = [ policy, mixin.systemwide-session, mixin.stateless ]
    support.dbus = disabled
  }
  # The test counterpart of CiAYN's "ciayn-guarded" profile (which inherits
  # "main"): the same guard component, required, on top of ciayn-test.
  ciayn-test-guarded = {
    inherits = [ ciayn-test ]
    hooks.ciayn.gate-guard = required
  }
}
"""

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
GUARD_SCRIPT = os.path.join(REPO, "packaging", "wireplumber", "ciayn", "gate-guard.lua")
GUARD_FRAGMENT = os.path.join(REPO, "packaging", "wireplumber", "90-ciayn-gate-guard.conf")

_STRIP_ENV = ("DBUS_SESSION_BUS_ADDRESS", "NOTIFY_SOCKET", "PIPEWIRE_REMOTE", "PIPEWIRE_CORE",
              "PULSE_SERVER", "PIPEWIRE_RUNTIME_DIR", "WAYLAND_DISPLAY", "DISPLAY",
              "WIREPLUMBER_DEBUG", "PIPEWIRE_DEBUG", "INVOCATION_ID", "JOURNAL_STREAM")


class GraphClient:
    """pw-dump / pw-cli based queries against one PipeWire instance, given
    the environment that selects it (XDG_RUNTIME_DIR / PIPEWIRE_REMOTE)."""

    def __init__(self, env=None):
        self._env = dict(os.environ if env is None else env)

    @property
    def env(self):
        return self._env

    # -- tools ---------------------------------------------------------------

    def run(self, argv, timeout=10, check=False, **kw):
        return subprocess.run(argv, env=self.env, capture_output=True, text=True,
                              timeout=timeout, check=check, **kw)

    def dump(self):
        r = self.run(["pw-dump", "-N"])
        if r.returncode != 0:
            return []
        try:
            return json.loads(r.stdout or "[]")
        except ValueError:
            return []

    def objects(self, kind, dump=None):
        return [o for o in (self.dump() if dump is None else dump)
                if str(o.get("type", "")).endswith(":" + kind)]

    def nodes(self, dump=None):
        return {o["id"]: o for o in self.objects("Node", dump)}

    def node_props(self, node):
        return node.get("info", {}).get("props", {})

    def node_id(self, name, dump=None):
        for i, n in self.nodes(dump).items():
            if self.node_props(n).get("node.name") == name:
                return i
        return None

    def find_nodes(self, dump=None, **props):
        out = []
        for i, n in self.nodes(dump).items():
            p = self.node_props(n)
            if all(str(p.get(k)) == str(v) for k, v in props.items()):
                out.append(n)
        return out

    def links(self, dump=None):
        """[(output node id, input node id, state)] of all links."""
        out = []
        for o in self.objects("Link", dump):
            info = o.get("info", {})
            out.append((info.get("output-node-id"), info.get("input-node-id"), info.get("state")))
        return out

    def default_sink(self, dump=None):
        for m in self.objects("Metadata", dump):
            if m.get("props", {}).get("metadata.name") != "default":
                continue
            for item in m.get("metadata") or []:
                if item.get("key") == "default.audio.sink":
                    v = item.get("value")
                    return v.get("name") if isinstance(v, dict) else v
        return None


class PrivateSession(GraphClient):
    """A private PipeWire (+ optional WirePlumber). Use as a context manager."""

    def __init__(self, sinks=("ciayn-test-out",), rate=48000, quantum=1024,
                 allowed_rates=(48000,), root=None, wp_debug="W,s-linking:I"):
        self.rate, self.quantum = rate, quantum
        self.owned_root = root is None
        self.root = root or tempfile.mkdtemp(prefix="ciayn-test-session-")
        self.runtime = os.path.join(self.root, "run")
        self.config = os.path.join(self.root, "config")
        self.state = os.path.join(self.root, "state")
        self.home = os.path.join(self.root, "home")
        self.data = os.path.join(self.root, "data")
        for d in (self.runtime, self.config, self.state, self.home, self.data):
            os.makedirs(d, mode=0o700, exist_ok=True)
        os.chmod(self.runtime, 0o700)
        sink_text = "\n".join(SINK_OBJECT.format(name=n, priority=2000 - i * 10)
                              for i, n in enumerate(sinks))
        self.pw_conf = os.path.join(self.root, "pipewire.conf")
        with open(self.pw_conf, "w") as f:
            f.write(PIPEWIRE_CONF.format(rate=rate, quantum=quantum, sinks=sink_text,
                                         allowed=" ".join(str(r) for r in allowed_rates)))
        wp_dir = os.path.join(self.config, "wireplumber", "wireplumber.conf.d")
        os.makedirs(wp_dir, exist_ok=True)
        with open(os.path.join(wp_dir, "90-ciayn-test.conf"), "w") as f:
            f.write(WIREPLUMBER_FRAGMENT)
        self.wp_debug = wp_debug
        self.pipewire = None
        self.wireplumber = None
        self.children = []
        self._logs = []

    # -- environment ---------------------------------------------------------

    @property
    def env(self):
        e = {k: v for k, v in os.environ.items() if k not in _STRIP_ENV}
        e.update(XDG_RUNTIME_DIR=self.runtime, XDG_CONFIG_HOME=self.config,
                 XDG_STATE_HOME=self.state, XDG_DATA_HOME=self.data, HOME=self.home)
        return e

    @property
    def socket(self):
        return os.path.join(self.runtime, "pipewire-0")

    def log_path(self, name):
        return os.path.join(self.root, name + ".log")

    # -- processes -----------------------------------------------------------

    def spawn(self, argv, name, env=None, **kw):
        log = open(self.log_path(name), "ab")
        self._logs.append(log)
        p = subprocess.Popen(argv, env=env or self.env, stdout=log, stderr=subprocess.STDOUT,
                             start_new_session=True, **kw)
        self.children.append(p)
        return p

    def start_pipewire(self, timeout=5.0):
        if os.path.exists(self.socket):
            raise RuntimeError("private PipeWire socket already present")
        self.pipewire = self.spawn(["pipewire", "-c", self.pw_conf], "pipewire")
        if not wait_for(lambda: os.path.exists(self.socket), timeout):
            raise RuntimeError("private PipeWire did not start: " + self.read_log("pipewire"))
        if not wait_for(lambda: self.node_id("Dummy-Driver") is not None, timeout):
            raise RuntimeError("private PipeWire is not answering")
        return self.pipewire

    # -- guard files (private XDG dirs only) ---------------------------------

    @property
    def guard_script_path(self):
        return os.path.join(self.data, "wireplumber", "scripts", "ciayn", "gate-guard.lua")

    @property
    def guard_fragment_path(self):
        return os.path.join(self.config, "wireplumber", "wireplumber.conf.d", "90-ciayn-gate-guard.conf")

    def install_guard(self, script_text=None):
        """Copies the guard script (or a patched variant) and its fragment into
        the private XDG_DATA_HOME / XDG_CONFIG_HOME."""
        os.makedirs(os.path.dirname(self.guard_script_path), exist_ok=True)
        with open(GUARD_SCRIPT) as f:
            text = f.read() if script_text is None else script_text
        with open(self.guard_script_path, "w") as f:
            f.write(text)
        shutil.copyfile(GUARD_FRAGMENT, self.guard_fragment_path)

    def remove_guard(self):
        for path in (self.guard_script_path, self.guard_fragment_path):
            try:
                os.remove(path)
            except OSError:
                pass

    def start_wireplumber(self, timeout=5.0, wait_sinks=True, profile="ciayn-test", extra_env=None):
        env = dict(self.env, WIREPLUMBER_DEBUG=self.wp_debug, **(extra_env or {}))
        self.wireplumber = self.spawn(["wireplumber", "-p", profile], "wireplumber", env=env)
        if wait_sinks and not wait_for(self.wireplumber_ready, timeout):
            raise RuntimeError("private WirePlumber did not come up: " + self.read_log("wireplumber"))
        return self.wireplumber

    def wireplumber_ready(self):
        if self.wireplumber is None or self.wireplumber.poll() is not None:
            return False
        for o in self.dump():
            if o.get("type", "").endswith(":Client") and \
                    str(o.get("info", {}).get("props", {}).get("application.name", "")).startswith("WirePlumber"):
                return self.default_sink() is not None
        return False

    def stop(self, proc, sig=signal.SIGTERM, timeout=5.0):
        if proc is None or proc.poll() is not None:
            return None if proc is None else proc.returncode
        try:
            os.killpg(proc.pid, sig)
        except ProcessLookupError:
            pass
        try:
            return proc.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            os.killpg(proc.pid, signal.SIGKILL)
            return proc.wait()

    def stop_wireplumber(self, sig=signal.SIGTERM):
        rc = self.stop(self.wireplumber, sig)
        self.wireplumber = None
        return rc

    def stop_pipewire(self, sig=signal.SIGTERM):
        rc = self.stop(self.pipewire, sig)
        self.pipewire = None
        for suffix in ("", ".lock", "-manager", "-manager.lock"):
            try:
                os.remove(self.socket + suffix)
            except OSError:
                pass
        return rc

    def close(self):
        for p in reversed(self.children):
            self.stop(p, signal.SIGKILL, timeout=2.0)
        self.children.clear()
        self.pipewire = self.wireplumber = None
        for log in self._logs:
            log.close()
        self._logs.clear()
        if self.owned_root and not os.environ.get("CIAYN_KEEP_SESSION"):
            shutil.rmtree(self.root, ignore_errors=True)

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

    def read_log(self, name):
        try:
            with open(self.log_path(name), errors="replace") as f:
                return f.read()
        except OSError:
            return ""


def wait_for(pred, timeout, interval=0.02):
    deadline = time.monotonic() + timeout
    while True:
        try:
            if pred():
                return True
        except Exception:  # noqa: BLE001 - polling a changing graph
            pass
        if time.monotonic() >= deadline:
            return False
        time.sleep(interval)
