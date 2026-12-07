// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import CiAYN.Gui

// Frequency plot on a log axis (20 Hz - 20 kHz) drawn with Canvas.
//   points:  [[hz, dB], ...]                 curve (e.g. the real FIR response)
//   regions: [{lo, hi, label, color}, ...]   shaded frequency ranges
//   markers: [{hz, db, label}, ...]          labelled points
// Nothing here is interactive: it only visualises reported values.
Canvas {
    id: root

    property var points: []
    property var regions: []
    property var markers: []
    property real minDb: -12
    property real maxDb: 12
    property real minHz: 20
    property real maxHz: 20000
    property color curveColor: Theme.accent
    property string emptyText: ""

    implicitHeight: 220
    implicitWidth: 400
    antialiasing: true

    onPointsChanged: requestPaint()
    onRegionsChanged: requestPaint()
    onMarkersChanged: requestPaint()
    onMinDbChanged: requestPaint()
    onMaxDbChanged: requestPaint()
    onCurveColorChanged: requestPaint()
    onWidthChanged: requestPaint()
    onHeightChanged: requestPaint()

    readonly property real padLeft: 40
    readonly property real padRight: 12
    readonly property real padTop: 10
    readonly property real padBottom: 22

    function xOf(hz) {
        const w = width - padLeft - padRight
        return padLeft + w * Math.log(hz / minHz) / Math.log(maxHz / minHz)
    }
    function yOf(db) {
        const h = height - padTop - padBottom
        const c = Math.max(minDb, Math.min(maxDb, db))
        return padTop + h * (maxDb - c) / (maxDb - minDb)
    }

    onPaint: {
        const ctx = getContext("2d")
        ctx.reset()
        ctx.fillStyle = Theme.surfaceSunken
        ctx.fillRect(0, 0, width, height)
        ctx.font = "10px sans-serif"

        // Shaded regions.
        for (const r of regions) {
            const x0 = xOf(Math.max(minHz, r.lo)), x1 = xOf(Math.min(maxHz, r.hi))
            ctx.fillStyle = Qt.rgba(r.color.r, r.color.g, r.color.b, 0.16)
            ctx.fillRect(x0, padTop, x1 - x0, height - padTop - padBottom)
            ctx.fillStyle = r.color
            ctx.fillText(r.label, x0 + 4, padTop + 12)
        }

        // Grid: decades and dB lines.
        ctx.lineWidth = 1
        ctx.strokeStyle = Theme.border
        ctx.fillStyle = Theme.textFaint
        for (const f of [20, 50, 100, 200, 500, 1000, 2000, 5000, 10000, 20000]) {
            const x = Math.round(xOf(f)) + 0.5
            ctx.beginPath(); ctx.moveTo(x, padTop); ctx.lineTo(x, height - padBottom); ctx.stroke()
            ctx.fillText(f >= 1000 ? (f / 1000) + "k" : f, x - 8, height - 7)
        }
        const step = (maxDb - minDb) > 30 ? 12 : (maxDb - minDb) > 14 ? 6 : 3
        for (let d = Math.ceil(minDb / step) * step; d <= maxDb; d += step) {
            const y = Math.round(yOf(d)) + 0.5
            ctx.strokeStyle = d === 0 ? Theme.borderStrong : Theme.border
            ctx.beginPath(); ctx.moveTo(padLeft, y); ctx.lineTo(width - padRight, y); ctx.stroke()
            ctx.fillText((d > 0 ? "+" : "") + d + " dB", 2, y + 3)
        }

        // Curve.
        if (points.length > 1) {
            ctx.strokeStyle = curveColor
            ctx.lineWidth = 2
            ctx.beginPath()
            for (let i = 0; i < points.length; ++i) {
                const x = xOf(points[i][0]), y = yOf(points[i][1])
                if (i === 0) ctx.moveTo(x, y); else ctx.lineTo(x, y)
            }
            ctx.stroke()
        } else if (emptyText.length > 0) {
            ctx.fillStyle = Theme.textMuted
            ctx.fillText(emptyText, padLeft + 8, height / 2)
        }

        // Markers.
        for (const m of markers) {
            const x = xOf(m.hz), y = yOf(m.db)
            ctx.fillStyle = Theme.text
            ctx.beginPath(); ctx.arc(x, y, 3.5, 0, 2 * Math.PI); ctx.fill()
            ctx.fillStyle = Theme.textMuted
            ctx.fillText(m.label, x + 6, y - 6)
        }
    }
}
