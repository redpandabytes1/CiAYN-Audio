# M20 real-device validation report (CiAYN Audio 1.0.0)

**Dates.** 2026-12-06 (P0) and 2026-12-07 (A1–A8).

**Scope.** One laptop running Fedora 45, with:
- PipeWire 1.6.12 and WirePlumber 0.5.19;
- the built-in speakers (Intel HDA, Realtek ALC257 analog, 44.1 and
  48 kHz);
- one pair of consumer Bluetooth earbuds (A2DP, AAC, 48 kHz).

**Privacy.** Device addresses, process ids, local paths and the names of
other people's devices seen during the tests are omitted. The raw evidence
(logs, JSON, sampler data) stays local and is not part of the repository
or the release archive. Audio captures were deleted right after measuring;
only levels were kept.

**What was tested.**
- The real-device steps ran build `a24b9ad` (0.1.0, Release,
  `CIAYN_TEST_HOOKS=OFF`), installed with `ciayn-install`.
- The 1.0.0 changes made after the steps were validated on private
  PipeWire stacks and in the unit and tool tests, not on the real
  session:
  - the live preset in `ciayn-routing status`;
  - reproducible binaries;
  - `--version`;
  - the version number and license.

  None of them touches the audio path.
- Unless stated otherwise, every real step used the 48 kHz graph clock
  (allowed rates `[ 48000 ]`).

## Method

- **Approvals.** Each real-session action belonged to one approved step
  (A1–A8). The harness (`tests/real/harness.py`) refuses real actions that
  are not covered by `--real --approved A<n>`.
- **Before and after each step:**
  - a read-only preflight (`tests/real/preflight.py`) and a compare;
  - the PipeWire, WirePlumber and pulse process ids;
  - the default output;
  - the clock settings;
  - SHA-256 trees of the user's configuration;
  - a semantic classification of WirePlumber's saved state.
- **During routing:**
  - a dead-man timer would run `ciayn-routing disable` if the harness
    stopped responding;
  - test signals were capped at −20 dBFS and played at a low speaker
    volume;
  - the earbuds were never worn during automated signals.
- **Objective measurements:**
  - recordings of the *digital* path, taken from the device sink monitor;
  - engine status counters;
  - pw-top;
  - /proc CPU and RSS;
  - the journal.

  Acoustic output was judged only by listening, and listening results
  appear only in the subjective section.
- **Raw detection.** The engine ran a mono test preset with an L≠R test
  signal, so any stereo block on a monitored output is unprocessed.
  Structural detection reports any playback stream linked past the gate
  (`unconfined`).

## Summary

| Step | What | Result |
|---|---|---|
| P0 | Preflight, private rehearsal of the whole procedure, full M19 regression, startup-gap fix | rehearsal 119/119 ×2; startup probe 100/100; regression green |
| A1 | `ciayn-install install` (real HOME) | installed, `verify` ok, doctor clean |
| A2 | `ciayn-routing guard install` | 2 inert files + manifest; nothing else changed |
| A3 | 3 harness cycles on the speakers | **57/57** |
| A4 | Listening session on the speakers | no artefacts; preference **neutral** |
| A5 | Bluetooth earbuds | 36/38: all routing and safety checks pass; HFP microphone silent (also without CiAYN) |
| A6 | Real 44.1 kHz graph on the speakers | **18/18** |
| A7 | 2 h speaker soak + 30 min Bluetooth soak | **26/26** and **29/29** |
| A8 | Install lifecycle (upgrade, rollback, re-upgrade, uninstall, reinstall, guard) | **183/183** |

Two process facts hold for the whole validation:
- PipeWire and pipewire-pulse were never restarted.
- WirePlumber was restarted only by the approved `enable` operations,
  exactly once per enable. **No `disable` ever restarted WirePlumber.**

## Objective results

### Activation and deactivation (speakers, A3: 3 cycles)

| | Cycle 1 | Cycle 2 | Cycle 3 |
|---|---|---|---|
| enable → processing | 1.18 s | 1.15 s | 1.13 s |
| WirePlumber restarts by enable | 1 | 1 | 1 |
| guard armed (nonce and owner verified), default unchanged | yes | yes | yes |
| raw blocks / raw links while processing | 0 / 0 | 0 / 0 | 0 / 0 |
| disable → direct audio | 0.69 s | 0.72 s | 0.73 s |
| WirePlumber restarted by disable | no | no | no |
| after disable: guard disarmed, no drop-in, gate or CiAYN node | yes | yes | yes |

Every cycle covered the steady state, bypass on and off, and an engine
restart. Raw audio occurred only where designed:
- the off state;
- a bounded prefix of the enable window, before the gate takes over;
- explicit bypass.

### Accuracy and latency

| | Speakers (A3) | Earbuds (A5) |
|---|---|---|
| neutral: device monitor vs input | **bit-exact** (max error 0.0), both channels, 3/3 | bit-exact |
| CiAYN added latency | **751 samples (15.6 ms at 48 kHz)**, 3/3 | 751 samples; the AAC codec delay comes on top (not measured) |
| demo: processed, peak below the −1 dBFS ceiling | yes (−10.8 dBFS peak) | yes (−10.8 dBFS) |

**Reported latency.** Status shows 751 samples plus one graph quantum.
**At 44.1 kHz** (A6) the chain re-prepared with 732 samples (16.6 ms).

### CPU, xruns, memory

| | Speakers, A3 windows | Speakers, 2 h soak (A7) | Earbuds, 30 min soak (A7) |
|---|---|---|---|
| engine CPU, mean | 1.1–1.3 % (whole cycle), 4.3–5.6 % while processing | **4.45 %** (p99 6.91 %) | **4.07 %** (p99 6.89 %) |
| pw-top BUSY / quantum, CiAYN max | 0.03–0.08 | 0.06 | 0.05 |
| xruns, CiAYN nodes | 0 | **0** | **0** |
| xruns, device | 0 | 0 (baseline without CiAYN: 1 in 300 s) | 0 (baseline 0) |
| RSS growth | — | +0.10 % | 0 % |
| `nonfinite`, `invalid_duration`, `rate_mismatch`, `not_ready`, `missing_*` | 0 | 0 | 0 |
| `short_input` | — | +48 in 701 159 cycles | +12 in 175 451 cycles |

**Gates:** mean CPU < 5 % of one core; BUSY < 0.25; 0 CiAYN xruns; RSS
growth < 5 %. All passed. **The CPU margin is small:** the 4.07–4.45 %
soak means lie just under the 5 % gate. The gate was kept as it is.

### Soaks (A7)

- **Speakers, 7200 s:**
  - 7019 safety polls, all `processing`;
  - **0 unconfined**;
  - the background player was never linked past the gate;
  - guard armed and effective throughout;
  - no process id or default change;
  - 24/24 mute probes without silence.
- **Earbuds, 1800 s:**
  - 1761 polls, all `processing`;
  - **0 unconfined**;
  - 0 disconnects; A2DP in 177/177 checks;
  - 6/6 mute probes without silence.
- **Workload.** In both soaks the load was a continuous background noise
  bed at −35 dBFS. The user could also play their own audio. The soaks
  therefore validate a continuous single-stream load. A mixed load of
  video, calls and many streams was not specifically exercised.
- **Disable after the soaks:** direct audio in 0.75 s (speakers) and
  0.69 s (earbuds), without a WirePlumber restart.

### Bluetooth (A5)

**Device.** Earbuds, profile `a2dp-sink`, codec AAC, 48 kHz S16LE stereo.
The device offers 48 kHz only.

| Test (speakers and earbuds monitored) | Result |
|---|---|
| reconnect while routing is on | routing stays up, nothing unconfined, **no WirePlumber restart** |
| default speakers ↔ earbuds (`wpctl set-default`) | CiAYN follows both ways, 0 raw |
| user disconnect | fallback to the speakers; processing after **0.12 s**; 0 raw |
| user reconnect | processing on the earbuds again after **0.11 s**; 0 raw |
| bypass on / off, engine restart | direct by choice / 0 raw; no WirePlumber restart |
| HFP profile switch while playing | A2DP → headset → A2DP in 3.2 s; **0 unconfined** in 197 polls; 0 raw |
| HFP microphone level | **digital silence (−240 dBFS)**, with routing **on and off** |

**First A5 attempt.** It was stopped by the safety rules. Enabling routing
while the earbuds were connected restarted WirePlumber, as designed, and
that tore down their A2DP stream for about 80 s; the default fell back to
the speakers. The procedure used from then on was: enable with the earbuds
disconnected, then connect, then select them. It is documented in the user
guide and the release notes.

### Sample rates (A6)

- **Rule.** A real graph-rate change is allowed only for a rate in the
  device's own EnumFormat. 96 kHz was refused by that rule and never
  attempted on the speakers.
- **The test:**
  1. allowed rates set to `[ 44100 48000 ]`, then `force-rate 44100`;
  2. **the speakers negotiated 44100 Hz** (their own Format; this was not
     resampling);
  3. CiAYN re-prepared at 44100 and processed;
  4. the rates were restored exactly (`[ 48000 ]`, force-rate 0), and the
     graph returned to 48000 and processing.
- **Results:**
  - 0 raw blocks or links in every window;
  - the longest mute in the change window was 0.03 s;
  - 0 `rate_mismatch` or `not_ready` cycles at the steady state.
- **Limitation.** The 44.1 kHz state was verified, then reverted
  immediately (0.66 s). A long run at 44.1 kHz was not measured.

### Installation lifecycle (A1, A2, A8)

**A1 and A2.**
- Install and guard install wrote exactly the expected files.
- A2's guard files are inert until routing is enabled.

**A8, 183/183.** The second build was a fresh `git archive` of the same
commit. The steps were:
1. upgrade;
2. rollback;
3. re-upgrade;
4. `uninstall --disable-routing`, which removed 64 entries and changed
   nothing else;
5. reinstall of the known-good build, which added 36 entries;
6. guard install, which added 4.

Each step produced exactly the expected file changes. After every step:
- no service was touched;
- `~/.config/CiAYN` was unchanged;
- WirePlumber's saved state was byte-identical.

**Final state.** It equals the pre-A8 state except two manifest
timestamps.

**Finding: different version ids for the same commit.** The two builds of
one commit got different version ids, because `ciayn-audio-gui` differed.
Fixed for 1.0.0: the source path is no longer compiled into the GUI. With
`SOURCE_DATE_EPOCH` set, rebuilds are byte-identical, including Qt's
resource timestamps; the release script sets it. Verified as follows:
- two builds of one commit, in different directories, gave identical
  binaries and the same installer id;
- without `SOURCE_DATE_EPOCH`, the ids differ;
- different trees always get different ids.

### Startup (P0)

**The defect, found in P0.** On the first playback after an engine start,
CiAYN dropped the first 273–3345 samples. It had two causes:
- lazy preparation of the effect chain;
- the R4 output latch zeroing the cycles it verifies.

**The fix:**
- the chain is prepared at format negotiation;
- the verified output of the confirming cycles is held, not discarded,
  in a bounded real-time-safe buffer that only ever receives processed
  audio.

**Result.** Private probe: 100/100 complete starts, with 0 CiAYN-attributed
gaps.

**Residual limitation.** After a start that has sound in its first quanta,
the output runs up to 2 quanta late:
- 5.7 ms on a fresh start;
- 27–43 ms when routing is enabled during playback.

The extra latency stays until the first stretch of exact digital silence.
Continuous material without silence keeps it until the sound stops.

## Subjective results (A4; informal, sighted; not a gate)

These are the user's own ratings, recorded verbatim, and they are not
pass/fail criteria.

| | Neutral | Demo |
|---|---|---|
| Overall | sounds normal | tonal balance 5, width/space 5, clarity and bass better than neutral, fatigue 5 (none) |
| Audible artefacts (clicks, pumping, distortion) | none | none (including the live switch) |

The user's **overall preference is neutral**, which they also use daily.
The demo ratings and the preference point in different directions; both
are reported as given. No artefact veto was raised.

## Known limitations and open items

1. **Enable restarts WirePlumber once.** Connected Bluetooth audio drops
   for about 80 s. Use the procedure above.
2. **HFP microphone.** It was silent with and without CiAYN on the test
   system. Microphone use is not validated, and CiAYN processes playback
   only.
3. **Links made by hand bypass CiAYN** (`pw-link`, patchbays). They are
   not detected and not reported. This was not exercised on the real
   session; it is covered and documented on private stacks.
4. **The startup hold latency** (≤ 2 quanta) lasts until the first exact
   silence.
5. **CPU headroom.** Mean CPU is 4.1–4.5 % against the 5 % gate during the
   soaks.
6. **`short_input` increments** (0.007 % of cycles). There was no mute or
   silence associated with them; their cause is not analysed (open).
7. **Leftovers after disable or uninstall.** These are kept, by design or
   as found:
   - 3 empty runtime lock files in `$XDG_RUNTIME_DIR`, which vanish at
     logout;
   - 4 empty WirePlumber configuration directories after guard uninstall;
   - WirePlumber's saved state keeps its own entries for CiAYN's sinks
     (for example `ciayn-audio-sink` volume 1.0) and for test tools.

   CiAYN deletes none of them.
8. **Not validated on real hardware:**
   - persistent mode (`enable --persistent`);
   - a long run at 44.1 kHz;
   - mixed real-world workloads beyond the soak bed;
   - Bluetooth codecs other than AAC;
   - other machines;
   - WirePlumber versions other than 0.5.19, which `enable` refuses;
   - acoustic (non-digital) quality beyond informal listening.

## Evidence

The evidence is the local, git-ignored `build/m20-evidence/2026-12-06/`
and `2026-12-07/` (per-step reports, `checks.json`, monitor and sampler
data, preflight compares). The tracked tools that produced it are:
- `tests/real/` (preflight, harness, rehearsal, listen, startup probe,
  regression driver);
- `tests/live/`.

The P0 details are in [m20-p0-report.md](m20-p0-report.md), and the
procedure in [m20-real-device-validation.md](m20-real-device-validation.md).
