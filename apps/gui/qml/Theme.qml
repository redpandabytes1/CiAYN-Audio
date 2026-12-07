// SPDX-License-Identifier: GPL-3.0-or-later
pragma Singleton
import QtQuick
import CiAYN.Gui

// Colours, type scale and spacing for the whole UI (dark, low-glare).
QtObject {
    readonly property color background: "#0e1216"
    readonly property color sidebar: "#11161b"
    readonly property color surface: "#161c22"
    readonly property color surfaceRaised: "#1c232b"
    readonly property color surfaceSunken: "#0f1418"
    readonly property color border: "#252e38"
    readonly property color borderStrong: "#33404d"
    readonly property color text: "#e6edf3"
    readonly property color textMuted: "#93a1ae"
    readonly property color textFaint: "#5f6b77"

    readonly property color accent: AppSettings.accent === "amber" ? "#f2a93b"
                                   : AppSettings.accent === "violet" ? "#a48bf5" : "#2fc8b4"
    readonly property color accentText: "#0b1013"
    readonly property color ok: "#3ccf8e"
    readonly property color warn: "#f2c14e"
    readonly property color error: "#f26d6d"
    readonly property color info: "#5aa9f0"
    readonly property color off: "#6b7785"

    function stateColor(kind) {
        switch (kind) {
        case "ok": return ok
        case "warn": return warn
        case "error": return error
        case "info": return info
        case "accent": return accent
        default: return off
        }
    }

    readonly property int s1: 4
    readonly property int s2: 8
    readonly property int s3: 12
    readonly property int s4: AppSettings.compact ? 12 : 16
    readonly property int s5: AppSettings.compact ? 18 : 24
    readonly property int s6: AppSettings.compact ? 24 : 32
    readonly property int radius: 8

    readonly property int fontSmall: 11
    readonly property int fontLabel: 12
    readonly property int fontBody: 13
    readonly property int fontValue: 15
    readonly property int fontTitle: 20
    readonly property int fontDisplay: 26
    readonly property string monoFamily: "monospace"

    // Pill colour for a CiaynController.RoutingState value.
    function routingKind(state) {
        switch (state) {
        case CiaynController.RoutingActive:
        case CiaynController.RoutingReadyIdle: return "ok"
        case CiaynController.RoutingBypassed: return "warn"
        case CiaynController.RoutingStarting:
        case CiaynController.RoutingSecuring:
        case CiaynController.RoutingStopping:
        case CiaynController.RoutingRestarting: return "info"
        case CiaynController.RoutingError:
        case CiaynController.RoutingFailed:
        case CiaynController.RoutingGuardLost: return "error"
        default: return "off"
        }
    }

    // Description of an output node by node name (falls back to the name).
    function outputLabel(name) {
        for (const o of CiaynController.outputs)
            if (o.name === name)
                return o.description
        return name
    }

    // What CiAYN feeds while it runs; otherwise the current default output.
    function routedOutputText() {
        if (CiaynController.routingRunning && CiaynController.routingOutputs.length > 0)
            return CiaynController.routingOutputs.map(n => outputLabel(n)).join(", ")
        return CiaynController.currentOutput.description !== undefined
               ? CiaynController.currentOutput.description : ""
    }

    // Formatting helpers ("—" for unknown values).
    function known(v) { return v !== undefined && v !== null && !(typeof v === "number" && isNaN(v)) }
    function fmt(v, digits) { return known(v) ? Number(v).toFixed(digits) : "—" }
    function fmtSigned(v, digits) { return known(v) ? (v > 0 ? "+" : "") + Number(v).toFixed(digits) : "—" }
    function fmtHz(v) {
        if (!known(v)) return "—"
        return v >= 1000 ? (v / 1000).toFixed(v >= 10000 ? 1 : 2) + " kHz" : Math.round(v) + " Hz"
    }
    function samplesToMs(samples, rate) { return (known(samples) && rate > 0) ? 1000 * samples / rate : NaN }
    function fmtLatency(samples, rate) {
        if (!known(samples) || samples < 0) return "—"
        if (AppSettings.latencyUnit === "samples" || !(rate > 0))
            return samples + " samples"
        return (1000 * samples / rate).toFixed(2) + " ms"
    }
}
