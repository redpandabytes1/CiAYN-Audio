# CiAYN Audio 1.2.0: user guide

CiAYN Audio processes your desktop's playback audio. Its effects are a
limiter, an FIR equalizer, differential surround, reverb and a clarity
enhancer. It runs as a per-user PipeWire client on Linux.

When **routing** is on, every application's playback goes through CiAYN
and then to your output device (speakers, headphones, Bluetooth). Routing
is *fail-closed*: if CiAYN cannot process, applications are **muted**,
never played unprocessed. The exceptions are an explicit **Bypass** or
**Stop**.

Before you rely on it, read the
[known limitations](release/RELEASE-NOTES-1.0.0.md#known-limitations)
(they still apply to 1.2.0), the
[1.1.0 limitations](release/RELEASE-NOTES-1.1.0.md#known-limitations) and the
[1.2.0 limitations](release/RELEASE-NOTES-1.2.0.md#known-limitations) and
[known issues](release/RELEASE-NOTES-1.2.0.md#known-issues).
Pay particular attention to the Bluetooth note in this guide.

## 1. Requirements

- **A Linux desktop with PipeWire and WirePlumber, as your user session's
  audio server.** Validated on Fedora 45 with PipeWire 1.6.12.
- **WirePlumber 0.5.19 exactly.** CiAYN's gate guard depends on
  WirePlumber internals. With any other version, `enable` refuses to turn
  routing on, and `ciayn-doctor` tells you why.
- A systemd user session (`systemctl --user`).
- **`pipewire-utils`** (`pw-dump`, `pw-metadata`): routing and
  `ciayn-doctor` use them. Fedora Workstation installs it by default;
  check with `command -v pw-dump pw-metadata`.
- No root access is needed to install, use or uninstall. Nothing is
  written outside your HOME and `$XDG_RUNTIME_DIR`.

### Fedora build prerequisites

```sh
sudo dnf install gcc-c++ cmake make pkgconf-pkg-config \
    pipewire-devel qt6-qtbase-devel qt6-qtdeclarative-devel python3
```

`python3-numpy` is needed only for the audio-measuring live test suites.

## 2. Build and install

On Fedora 45 x86_64 you can instead install the prebuilt binary bundle
(`ciayn-audio-1.2.0-fedora45-x86_64.tar.gz` on the
[releases page](https://github.com/redpandabytes1/CiAYN-Audio/releases));
its `README-BUNDLE.md` has the steps. It uses the same per-user installer.

From the release archive (or a checkout):

```sh
tar xf ciayn-audio-1.2.0.tar.gz && cd ciayn-audio-1.2.0
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCIAYN_BUILD_GUI=ON -DCIAYN_BUILD_PIPEWIRE=ON
cmake --build build -j"$(nproc)"
ctest --test-dir build -j"$(nproc)"          # optional; all tests should pass
tools/ciayn-install check   --build build    # read-only: can this build be installed?
tools/ciayn-install install --build build
```

**What `install` does:**
- installs into `~/.local/lib/ciayn/versions/<version>-<hash>`;
- points `~/.local/lib/ciayn/current` at that tree;
- writes launchers to `~/.local/bin` (`ciayn-audio-gui`, `ciayn-routing`,
  `ciayn-ctl`, `ciayn-doctor`, `ciayn-presets`, `ciayn-install`);
- adds a desktop entry, "CiAYN Audio".

**What it does not do:** it does not turn routing on, and it does not touch
your WirePlumber configuration. Make sure `~/.local/bin` is in your `PATH`.

**Check the installation:**

```sh
ciayn-install verify       # every installed file against its manifest
ciayn-routing --version    # ciayn-routing 1.2.0
ciayn-doctor               # read-only diagnosis
```

**Never install a build configured with `-DCIAYN_TEST_HOOKS=ON`.** It
contains test-only fault injection. The installer refuses it.

### The gate guard (once)

Fail-closed routing needs a small WirePlumber hook, the *gate guard*.
Install it once:

```sh
ciayn-routing guard install
```

This writes two files: `~/.config/wireplumber/wireplumber.conf.d/90-ciayn-gate-guard.conf`
and `~/.local/share/wireplumber/scripts/ciayn/gate-guard.lua`.

- They are **inert** unless routing is on. Your normal WirePlumber profile
  does not load them.
- An existing file of yours is never overwritten. With `--replace` it is set
  aside and restored at uninstall.

## 3. Launching

- **GUI:** start "CiAYN Audio" from the desktop menu, or run
  `ciayn-audio-gui`. Starting or closing the GUI does not change routing; it
  shows and controls the current state.
- **Command line:** `ciayn-routing status` shows:
  - the routing safety state;
  - the running preset (the engine's live preset);
  - the output device;
  - the sample rate and latency.

  `ciayn-routing status --json` gives the same as JSON.

## 4. Turning routing on and off

| Action | GUI | Command line |
|---|---|---|
| On | **Enable routing** | `ciayn-routing enable [--preset neutral\|demo\|custom:ID]` |
| Off (direct audio) | **Stop routing** | `ciayn-routing disable` |
| Bypass (keep the engine, play direct) | **Bypass** | `ciayn-routing bypass on` / `off` |
| Restart the engine | — | `ciayn-routing restart [--preset …]` |
| After a failure | **Retry** | `ciayn-routing retry` |

- **Enable restarts WirePlumber once**, to load the guarded profile. Audio
  stops for about a second; in the validation, `processing` was reached in
  1.0–1.2 s. See section 6 if a Bluetooth device is connected.
- **Disable does not restart WirePlumber.** Applications play directly to
  your output again within about 0.7 s.
  - WirePlumber keeps running with the guard *disarmed*, which is inert.
  - It returns to its stock profile at its next normal start, i.e. your
    next login.
- Routing is per session by default: it is off again after you log out.
  `enable --persistent` keeps it across logins. **That mode was not
  validated on real hardware for 1.0.0, 1.1.0 or 1.2.0**; see the release notes.

**Safety states** (`ciayn-routing status`, the GUI status pill):

| State | Your audio |
|---|---|
| `off` | direct, unprocessed (your choice) |
| `ready-idle` | ready; nothing is playing |
| `processing` | processed by CiAYN |
| `bypassed` | direct, unprocessed (your choice) |
| `failed`, `guard-lost`, `unavailable` | **muted** (fail-closed): use Retry, or Stop routing for direct audio |

## 5. Presets and DSP controls

**Factory presets:**
- `neutral`: transparent, bit-exact in the validation;
- `demo`: all effects audible.

**User presets** live in `~/.config/CiAYN/presets` (versioned JSON files).
CiAYN never deletes them: not when you disable routing, not when you
uninstall.

**In the GUI**, while routing is on, the effect pages (Equalizer, Clarity,
Surround, Reverb, Limiter) change the running engine live. The Presets card
can save, rename, duplicate, delete, import, export, back up and restore
presets, and choose the **startup preset**: the one used when routing
starts.

**From the command line:**

```sh
ciayn-ctl status                                  # the engine's live state
ciayn-ctl preset demo                             # load a preset live
ciayn-ctl --allow-reconfigure --wait preset demo  # if the preset needs a reconfiguration
ciayn-ctl set clarity.intensity=0.4                # one parameter (ciayn-ctl params lists them)
ciayn-presets list                                # user presets
```

**`--allow-reconfigure`.** Some changes cannot be applied gap-free,
because they change the processing structure: reverb pre-delay and
equalizer bands, among others. Switching `neutral` → `demo` is one of
them.
- Without the flag, `ciayn-ctl` **refuses** such a change and nothing is
  modified (`requires_reconfigure`).
- With it, the engine reconfigures with a short, fail-closed audio gap.
  The output is muted, never raw.

The GUI asks for confirmation in the same situation.

`ciayn-routing status` reports the preset the engine is actually running,
including after live changes:
- a factory preset by name;
- a saved user preset as `custom:<id>`;
- a modified configuration as `unsaved`.

`startup_preset` is the preset the engine started with.

### Effect switches and the 1.1 controls

Each effect page has an **on/off switch** in its header
(`<effect>.enabled`). Switching is live and click-free (a 20 ms
crossfade). An effect that is off is skipped, but the total latency does
not change: CiAYN delays the signal by what the effect would have added,
so nothing in the audio graph has to renegotiate. Turning an effect on
again starts it fresh (no old reverb tail comes back).

> **Limiter off means no peak limiting.** The output can then exceed
> 0 dBFS and clip at the output device. The limiter's output gain and pan
> are inactive while it is off; the page says so. They take effect again
> when you turn it back on.

| Control | Parameter | Range | Default |
|---|---|---|---|
| Limiter: output gain | `limiter.output_gain_db` | −12 … +12 dB | 0 dB |
| Limiter: output pan (balance) | `limiter.output_pan` | L100 … R100 (−1 … +1) | centre |
| Limiter: threshold limit | `limiter.ceiling_db` (unchanged) | −12 … 0 dBFS | −1 dBFS |
| Surround: delay | `surround.delay_ms` | 0 … 20 ms | 0 |
| Surround: reverse | `surround.reverse` | on / off | off |
| Surround: wet/dry mix | `surround.mix` | 0 … 100 % | 100 % |
| Surround: low-pass | `surround.lp_cutoff_hz` | Off, or 200 … 20000 Hz | Off |

- The limiter's output gain and pan are applied **before** the limiter,
  so the ceiling still holds: +12 dB makes the music louder and limited,
  never above the ceiling.
- The surround controls act on the side (stereo-difference) signal only;
  the centre is never delayed or filtered, so a mono downmix is
  unchanged. Reverse swaps the left and right parts of the stereo image.
- The reverb page shows wet and dry as percentages; the values are the
  same as in 1.0.

**1.2: wider dry and width.** Two maxima were raised; defaults and every
other control are unchanged:

| Control | Parameter | Range | Default |
|---|---|---|---|
| Reverb: dry | `reverb.dry` | 0 … 200 % (0 … 2.0 linear gain; was 0 … 100 %) | 100 % |
| Surround: width | `surround.width` | 0 … 5.0 (was 0 … 2.0) | 1.0 |

- Dry 200 % is exactly twice the unprocessed signal (+6.02 dB); wet and
  dry stay independent (wet is still 0 … 100 %).
- Width 5 multiplies the side (stereo-difference) signal by 5; the centre
  is unchanged.
- Both can raise the level a lot: with every control at its maximum and
  the limiter off, full-scale noise peaks at about +23 dBFS (+19 dBFS in
  1.1). With the limiter on, the output never exceeds the threshold
  limit; **with the limiter off it is unlimited and can clip**.
- Switching the limiter off together with other effects: the limiter now
  fades out last, after the others, so the output stays limited until
  they are off.

From the command line:

```sh
ciayn-ctl set limiter.enabled=off            # also: on, true, false
ciayn-ctl set surround.lp_cutoff_hz=0        # 0 = low-pass off
ciayn-ctl set limiter.output_gain_db=3 limiter.output_pan=-0.2
```

At their defaults the new controls sound exactly like 1.0 (bit-identical
output in the release tests).

**Presets.** 1.2 saves presets as schema 3 (1.1: schema 2). Presets from
1.1 load unchanged, presets from 1.0 load unchanged (shown as
*upgraded*), and neither is rewritten until you save it. **After rolling
back to 1.1 (or 1.0), presets saved with 1.2 cannot be loaded until you
upgrade again; they are not deleted or changed.**

## 6. Bluetooth

CiAYN follows the default output, including Bluetooth headphones. In the
validation it was used with AAC (A2DP) earbuds:
- the default output was switched between the speakers and the earbuds in
  both directions;
- disconnect and reconnect were tested: CiAYN processed again within about
  0.1 s;
- a 30-minute soak ran without a disconnect.

### Enable with Bluetooth disconnected

**Enabling routing restarts WirePlumber.** When Bluetooth audio is
connected, this tears down its stream: the device disconnects or loses
audio for about **80 s**, and the default output may fall back to the
speakers. Use this order:

1. Disconnect the Bluetooth headphones, or make sure they are not
   connected.
2. Turn routing on (`ciayn-routing enable` or **Enable routing**).
3. Wait until the state is `processing` or `ready-idle`.
4. Connect the headphones. Connecting does **not** restart WirePlumber.
5. If they did not become the default output by themselves, select them in
   your sound settings or with `wpctl set-default <id>`.

Disabling routing does not restart WirePlumber, so it is safe with
Bluetooth connected.

**Headset (HFP) microphone.** In the validation, the profile switch to the
headset profile was handled correctly: playback stayed processed and
nothing played around CiAYN. However, the earbuds' microphone recorded
**digital silence with CiAYN off as well**. This is an issue of the device
or of the Bluetooth stack on the test system, and CiAYN does not process
capture. Microphone use with CiAYN is therefore **not validated**: no
working-microphone claim is made.

## 7. Recovery

If something does not sound right, these steps go from mildest to
strongest:

| Step | What to do | Result |
|---|---|---|
| 1 | **Stop routing** in the GUI, or `ciayn-routing disable` | direct, unprocessed audio |
| 2 | `ciayn-doctor` | read-only diagnosis, with a hint for each problem |
| 3 | Manual recovery without CiAYN's tools (below) | the stock WirePlumber, no CiAYN nodes |
| 4 | `ciayn-install uninstall --disable-routing` | no CiAYN files at all (presets kept) |
| 5 | Log out and back in | session-mode routing units vanish, and the guard files are inert without them |

**Manual recovery**, if `ciayn-routing` itself is unavailable. Run the
steps in this order:

```sh
rm -f "$XDG_RUNTIME_DIR"/systemd/user/wireplumber.service.d/50-ciayn-gate-guard.conf \
      ~/.config/systemd/user/wireplumber.service.d/50-ciayn-gate-guard.conf
systemctl --user daemon-reload
systemctl --user stop ciayn-audio.service       # the engine first (it would recreate the gate)
systemctl --user stop ciayn-gate.service
systemctl --user disable ciayn-audio.service ciayn-gate.service   # persistent mode only
systemctl --user restart wireplumber.service
~/.local/lib/ciayn/current/bin/ciayn-audio --gate remove
```

**Dead-man switch for experiments.** If you try something risky, such as a
new preset at high volume or an unusual device, you can schedule an
automatic way back to direct audio. A transient user timer turns routing
off unless you cancel it:

```sh
systemd-run --user --on-active=10min --unit ciayn-deadman ~/.local/bin/ciayn-routing disable
systemctl --user stop ciayn-deadman.timer   # cancel once you are happy
```

## 8. Upgrade, rollback, uninstall

```sh
tools/ciayn-install install --build build   # upgrade from a newer build
ciayn-install status                        # current and previous version ids
ciayn-install rollback                      # back to the previous version
ciayn-install uninstall --disable-routing   # remove CiAYN
```

**Version ids.** A version id is `<version>-<hash>`. The hash is taken over
the installed files, so installing the same build twice changes nothing.
Two different builds always get different ids.

**Applying an upgrade or rollback.** If routing is on, the running engine
keeps the old binary until `ciayn-routing restart`.

**Rolling back from 1.2 to 1.1.** Presets saved with 1.2 (schema 3) are
listed by 1.1 as *incompatible*: they cannot be loaded until you upgrade
again, but they are not deleted or changed. Presets that 1.2 only read
stay schema 2 and keep working in 1.1. A backup made with 1.2 is refused
by 1.1.

**Rolling back from 1.1 to 1.0.** Presets saved with 1.1 (schema 2) are
listed by 1.0 as *incompatible*: they cannot be loaded until you upgrade
again, but they are not deleted or changed. Presets that 1.1 only read
stay schema 1 and keep working in 1.0.

**What uninstall removes:**
- the installed versions, the launchers, the desktop entry and the icon;
- the gate guard files.

**What uninstall keeps:**
- **`~/.config/CiAYN`**: your presets and settings;
- the (empty) WirePlumber configuration directories the guard created;
- entries that WirePlumber itself saved in `~/.local/state/wireplumber`
  about CiAYN's sinks, for example a volume of 1.0 for `ciayn-audio-sink`.

These leftovers are harmless, and CiAYN does not delete them for you. You
can remove the empty directories with `rmdir`.

## 9. Troubleshooting

| Symptom | Check / fix |
|---|---|
| `enable` refuses: WirePlumber version | CiAYN 1.0.0 to 1.2.0 support WirePlumber 0.5.19 only. Keep routing off. Use a CiAYN release tested with your version. |
| Audio muted, state `failed` | `ciayn-routing status` shows `failure {step, detail}`. Use **Retry**, or `ciayn-routing disable` for direct audio. Then run `ciayn-doctor`. |
| State `guard-lost` | WirePlumber runs without the guard (for example, the drop-in was removed by hand). Run `ciayn-routing disable`, then `enable`. |
| An application is silent while others play | It may have chosen an explicit output device. It is **held** while CiAYN is on (listed by `status`/doctor). Move it to the default output, or Bypass. |
| Audio from one application is unprocessed | Check for links made by hand (qpwgraph, Helvum, `pw-link`). **They bypass CiAYN and are not detected.** Remove them. |
| Bluetooth drops for about a minute when routing starts | Expected: enable restarts WirePlumber. Use the order in section 6. |
| `ciayn-ctl preset …` refused with `requires_reconfigure` | Add `--allow-reconfigure` (short muted gap). |
| Status, version or installation questions | `ciayn-doctor`, `ciayn-install verify`, `<tool> --version` |

`ciayn-doctor` is read-only. Exit status 0 means OK, 1 means warnings and 2
means errors; each comes with a hint.

The technical background is in
[docs/architecture/](architecture/), in particular
[system-routing.md](architecture/system-routing.md) and
[installation.md](architecture/installation.md).
