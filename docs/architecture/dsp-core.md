# CiAYN Audio - DSP Core Architecture

## Purpose

The DSP core provides an audio-processing layer independent
of the operating system, audio backend and graphical interface.

## Audio representation

Audio is represented using planar stereo float32 buffers.

- Left channel: independent float array.
- Right channel: independent float array.
- Frame count: number of samples per channel.
- Sample rate: samples per second.

## AudioBlock

AudioBlock is a non-owning view of an audio buffer.

It does not allocate memory or manage the lifetime
of the underlying sample arrays.

## AudioProcessor

AudioProcessor is the common interface for CiAYN processing modules.

All processing implementations must follow the real-time contract:

- No dynamic memory allocation during processing.
- No blocking mutexes.
- No filesystem or network operations.
- No blocking operations.
- Processing functions must be noexcept.

## Channel layout

The initial DSP interface uses planar stereo data.

This design allows each channel to be processed independently
and is compatible with a future PipeWire stereo-port adapter.

## Current scope

This milestone establishes the data representation,
processor interface and initial automated tests.

It does not implement the five mandatory audio effects.

## Future extensions

- Parameter management and smoothing.
- Sample-rate-aware processing.
- Stereo and multichannel DSP modules.
- FIR Equalizer.
- Differential Surround.
- Reverberation.
- Clarity enhancement.
- Master Limiter.

## Portability

The DSP core must not directly depend on PipeWire, Qt,
Linux-specific headers or Windows-specific audio APIs.
