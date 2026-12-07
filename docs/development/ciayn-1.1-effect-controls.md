# CiAYN Audio v1.1 — DSP Controls Expansion

## 1. Preserve the five existing effects

CiAYN must retain exactly these five modules:

1. FIR Equalizer
2. CiAYN Clarity
3. Master Limiter
4. Differential Surround
5. Stereo Reverb

FIR Equalizer and CiAYN Clarity remain unchanged.

No additional effect modules are requested.

## 2. Add an independent ON/OFF switch to EVERY effect

All five existing effect pages must have their own compact ON/OFF toggle, integrated into the existing effect-card header.

The toggle must:
- Enable or bypass that individual DSP stage.
- Operate without stopping the complete CiAYN engine.
- Use click-safe transitions without abrupt audio discontinuities.
- Reflect the actual running state.
- Be saved and restored in custom presets.
- Have independent tests.
- Preserve the existing DSP order.

Disabling one effect must not disable other effects or global routing.

For Master Limiter, clearly indicate that disabling limiting removes its normal peak-control function.

## 3. Expand Master Limiter

Keep its existing:
- Ceiling
- Release
- Lookahead

Add:
- Output Gain (dB)
- Output Pan (left/right balance)
- Threshold Limit (reuse the existing ceiling parameter; do not create duplicate controls).

Output gain and pan must be integrated into the correct signal path. The final limiter protection must not be accidentally bypassed by output gain.

## 4. Expand Differential Surround

Keep existing:
- Width
- Depth

Add:
- Delay (ms)
- Reverse (ON/OFF)
- Wet/Dry Mix (%)
- LP Cutoff (Hz, with an Off state).

Define the exact mathematical meaning and signal path of each parameter before implementation.

In particular:
- Specify what is delayed and how the differential stereo signal is constructed.
- Define Reverse precisely, including its effect on stereo polarity.
- Define the Wet/Dry blend.
- Define where the low-pass filter is applied.

Use an original, technically sound implementation. Do not copy proprietary ViPER algorithms or source code.

## 5. Expand Stereo Reverb

Keep existing:
- Decay
- Pre-delay

Expose and support:
- Room Size
- Width
- Damping
- Wet Signal (%)
- Dry Signal (%).

Reuse existing DSP parameters wherever they already exist. Do not create duplicate parameters or duplicate implementations.

Provide appropriate validation and sensible defaults.

## 6. UI requirements — STRICT

Preserve CiAYN 1.0's existing GUI design.

- Same dark theme.
- Same sidebar and exactly five effect pages.
- Same cards, typography, spacing, controls and visual hierarchy.
- Same slider and numerical-value presentation.
- Put each effect's ON/OFF toggle in its existing page/card header.
- Add the expanded controls inside their existing pages.
- No complicated mixer interfaces, hardware-rack layouts, new dashboards or unnecessary visualizations.
- Do not add any separate effect modules.

The objective is to make the existing CiAYN interface more capable, not visually more complicated.

## 7. Preset compatibility

- Preserve all existing custom presets created in v1.0.
- Introduce an explicit, tested preset-schema migration if new fields are required.
- Old presets must load without losing existing values.
- New parameter defaults must preserve the sound of existing v1.0 presets as closely as technically possible.
- Store all five effect-enable states.
- Export/import must preserve all new settings.
- Factory Neutral and Demo presets must remain available and immutable.

## 8. Engineering and testing

Every new parameter must be genuine DSP functionality, not a GUI-only control.

Require:
- Parameter registry integration and validation.
- Thread-safe control updates with no allocation or locking on the audio thread.
- Live updates where safe and explicit reconfiguration where required.
- Correct state reporting and error handling.
- Click-free effect bypass transitions.
- DSP unit tests and reference-signal tests.
- Preset migration and persistence tests.
- GUI tests for every switch and parameter.
- Integration tests across combinations of enabled and bypassed effects.
- Frequency-response, clipping, latency, CPU and stability measurements.
- Regression tests preserving all existing v1.0 functionality.

Do not lower existing test thresholds or weaken fail-closed routing protections.

## 9. Development strategy

- Preserve public v1.0.0 and its tag unchanged.
- Create the development branch only after v1.0.0 publication is successfully verified.
- Implement CiAYN 1.1 on feature/ciayn-1.1-effect-controls.
- Use cohesive engineering milestones; do not split individual parameters into unnecessarily small projects.
- Release only after complete testing and validation.

No new effects, no scope expansion, and no GUI redesign.

This is the definitive CiAYN 1.1 specification.

---

## Status and provenance

- Recorded on 2026-12-07, after CiAYN Audio 1.0.0 was published
  (tag `v1.0.0` → `83ce49f`).
- Sections 1–9 above are the definitive v1.1 specification as given by the
  project owner. They are recorded verbatim.
- Implementation has not started. Section 4 asks for the signal-path
  definitions to be written before implementation.

## Open items carried from the 1.0.0 publication audit

These are not v1.1 features. They are small maintenance items found while
publishing 1.0.0, recorded here so they are not lost:

- `.gitignore` begins with two stray lines from a shell heredoc
  (`cat > .gitignore <<'EOF'` and `EOF`). They are harmless; remove them.
- README: add the repository URL and clone instructions. Align the
  install example with the user guide (the README uses `-G Ninja`, the
  guide uses Makefiles).
- `packaging/wireplumber/ciayn/gate-guard.lua` has no SPDX header (it is
  covered by `LICENSE`). Adding one changes the guard file, so installed
  guards are reported as not current until `guard install` updates them.
  Do it together with any other guard change.
- Fedora packaging: 1.0.0 ships a per-user binary bundle, not an RPM. A
  system-wide RPM would need:
  - `ciayn-install` to install from a packaged payload, without a CMake
    build directory;
  - a safe answer for removing the package while a user has routing on
    (today the units would then point to a missing engine, and audio would
    stay muted).
- Binary bundle documentation: routing and `ciayn-doctor` need
  `pipewire-utils` (`pw-dump`, `pw-metadata`). Add it to the documented
  runtime requirements in the user guide.
