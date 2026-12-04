# ADR-001: Linux Audio Backend

## Status
Proposed — subject to further prototype validation.

## Context
CiAYN Audio requires a Linux audio backend that supports
custom real-time digital signal processing.

The DSP engine must remain independent of the user interface
and audio backend.

## Options considered

### pw_filter
Native PipeWire processing interface.
Provides custom processing callbacks and DSP ports.

### pw_stream
PipeWire playback and capture stream interface.

### Filter-Chain
Configurable PipeWire processing graph supporting
built-in filters and external plugin formats.

## Initial decision
Use pw_filter as the primary candidate for CiAYN's
independent Linux DSP integration.

Retain Filter-Chain for experimentation and possible
plugin integration.

## Validation status
- Native filter registration: successful.
- Input/output port discovery: successful.
- Actual routed audio passthrough: not yet validated.
- Stereo processing: not yet implemented.
- Latency and CPU measurements: pending.
- Sample-rate change handling: pending.
- Recovery from disconnection: pending.

## Limitations
The current prototype is mono float32 passthrough.
It is not a system-wide audio enhancement application.
