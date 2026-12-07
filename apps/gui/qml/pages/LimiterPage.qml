// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import CiAYN.Gui

// Master Limiter: ceiling, lookahead and release (live controls, M16);
// v1.1 output gain and pan (before the detector) and the effect switch;
// static transfer curve; live gain reduction from the engine.
ScrollView {
    id: root

    readonly property string title: qsTr("Master Limiter")
    readonly property var info: CiaynController.presetInfo
    readonly property var l: info.effects ? info.effects.limiter : undefined
    readonly property var ceilingParam: EngineControl.revision >= 0 ? EngineControl.param("limiter.ceiling_db") : ({})
    readonly property real ceilingDb: EngineControl.connected && ceilingParam.value !== undefined
                                      ? ceilingParam.value : (l ? l.ceiling_db : NaN)
    readonly property var enabledParam: EngineControl.revision >= 0 ? EngineControl.param("limiter.enabled") : ({})
    readonly property bool limiterOn: EngineControl.connected && enabledParam.value !== undefined
                                      ? enabledParam.value === true : (l === undefined || l.enabled !== false)
    readonly property string offMessage: qsTr("No peak limiting — output gain and pan are inactive while this effect is disabled.")
    readonly property var panParam: EngineControl.revision >= 0 ? EngineControl.param("limiter.output_pan") : ({})
    readonly property real panValue: EngineControl.connected && panParam.value !== undefined
                                     ? panParam.value : (l && l.output_pan !== undefined ? l.output_pan : 0)

    function panText(p) {
        const v = Math.round(Math.abs(p) * 100)
        return v === 0 ? qsTr("centre") : (p < 0 ? qsTr("L%1").arg(v) : qsTr("R%1").arg(v))
    }

    // 10 Hz status (gain reduction) only while this page is shown.
    Binding {
        target: EngineControl
        property: "meterActive"
        value: root.visible
    }

    contentWidth: availableWidth
    padding: Theme.s6
    clip: true

    ColumnLayout {
        width: root.availableWidth
        spacing: Theme.s5

        EffectPageHeader {
            stage: qsTr("Stage 5 of 5")
            title: root.title
            activeInPreset: root.l !== undefined && root.l.active
            switchParam: "limiter.enabled"
            presetEnabled: root.l === undefined || root.l.enabled !== false
            offWarning: qsTr("No peak limiting")
            summary: qsTr("Stereo-linked lookahead sample-peak limiter: the last stage guarantees that no output sample exceeds the ceiling.")
        }

        GridLayout {
            Layout.fillWidth: true
            columns: root.availableWidth > 900 ? 2 : 1
            columnSpacing: Theme.s4
            rowSpacing: Theme.s4

            Card {
                title: qsTr("Static transfer")
                subtitle: qsTr("Sample peak in → out (steady state). Above the ceiling the gain is reduced; below it the signal passes unchanged.")
                Layout.fillWidth: true
                Layout.fillHeight: true

                Canvas {
                    id: transfer
                    Layout.fillWidth: true
                    implicitHeight: 240
                    property real ceiling: root.ceilingDb
                    property bool limiting: root.limiterOn
                    onCeilingChanged: requestPaint()
                    onLimitingChanged: requestPaint()
                    onWidthChanged: requestPaint()
                    onPaint: {
                        const ctx = getContext("2d")
                        ctx.reset()
                        ctx.fillStyle = Theme.surfaceSunken
                        ctx.fillRect(0, 0, width, height)
                        if (isNaN(ceiling))
                            return
                        const lo = -24, hi = 6
                        const left = 44, right = width - 12, top = 10, bottom = height - 24
                        const x = db => left + (right - left) * (db - lo) / (hi - lo)
                        const y = db => bottom - (bottom - top) * (db - lo) / (hi - lo)
                        ctx.font = "10px sans-serif"
                        ctx.strokeStyle = Theme.border
                        ctx.fillStyle = Theme.textFaint
                        for (let d = lo; d <= hi; d += 6) {
                            ctx.beginPath(); ctx.moveTo(x(d), top); ctx.lineTo(x(d), bottom); ctx.stroke()
                            ctx.beginPath(); ctx.moveTo(left, y(d)); ctx.lineTo(right, y(d)); ctx.stroke()
                            ctx.fillText(d, x(d) - 6, height - 8)
                            ctx.fillText(d, 4, y(d) + 3)
                        }
                        // Unity reference.
                        ctx.setLineDash([4, 4])
                        ctx.strokeStyle = Theme.borderStrong
                        ctx.beginPath(); ctx.moveTo(x(lo), y(lo)); ctx.lineTo(x(hi), y(hi)); ctx.stroke()
                        ctx.setLineDash([])
                        // Limiter curve; switched off: the bypass (unity) line.
                        ctx.strokeStyle = limiting ? Theme.accent : Theme.warn
                        ctx.lineWidth = 2
                        ctx.beginPath()
                        if (limiting) {
                            ctx.moveTo(x(lo), y(lo)); ctx.lineTo(x(ceiling), y(ceiling)); ctx.lineTo(x(hi), y(ceiling))
                        } else {
                            ctx.moveTo(x(lo), y(lo)); ctx.lineTo(x(hi), y(hi))
                        }
                        ctx.stroke()
                        ctx.fillStyle = Theme.warn
                        ctx.fillText(limiting ? qsTr("ceiling %1 dBFS").arg(ceiling.toFixed(1))
                                              : qsTr("off: no limiting (bypass)"), x(lo) + 6, y(limiting ? ceiling : 0) - 6)
                        ctx.fillStyle = Theme.textFaint
                        ctx.fillText(qsTr("input dBFS →"), right - 70, bottom - 6)
                    }
                }
            }

            Card {
                title: qsTr("Settings")
                Layout.fillWidth: true
                Layout.fillHeight: true
                ControlNote {
                    objectName: "limiterOffNote"
                    visible: !root.limiterOn
                    warning: true
                    message: root.offMessage
                }
                ParamControl {
                    paramId: "limiter.ceiling_db"
                    label: qsTr("Threshold limit (ceiling)")
                    decimals: 1
                    note: root.l ? qsTr("×%1").arg(Theme.fmt(root.l.ceiling_linear, 6)) : ""
                    fallbackText: root.l ? Theme.fmt(root.l.ceiling_db, 1) + " dBFS" : "—"
                }
                ParamControl {
                    paramId: "limiter.lookahead_ms"
                    label: qsTr("Lookahead")
                    decimals: 1
                    note: root.l ? qsTr("= %1 samples latency").arg(root.l.latency_samples) : ""
                    fallbackText: root.l ? Theme.fmt(root.l.lookahead_ms, 1) + " ms" : "—"
                }
                ParamControl {
                    paramId: "limiter.release_ms"
                    label: qsTr("Release time constant")
                    fallbackText: root.l ? Theme.fmt(root.l.release_ms, 0) + " ms" : "—"
                }
                ParamControl {
                    paramId: "limiter.output_gain_db"
                    label: qsTr("Output gain (before limiting)")
                    decimals: 1
                    inactive: !root.limiterOn
                    fallbackText: root.l && root.l.output_gain_db !== undefined ? Theme.fmt(root.l.output_gain_db, 1) + " dB" : "—"
                }
                ParamControl {
                    paramId: "limiter.output_pan"
                    label: qsTr("Output pan (balance)")
                    displayScale: 100
                    decimals: 0
                    unitText: qsTr("L ← → R")
                    note: root.panText(root.panValue)
                    inactive: !root.limiterOn
                    fallbackText: root.panText(root.panValue)
                }
                ValueRow { label: qsTr("Attack"); value: qsTr("immediate (within lookahead)") }
                ValueRow { label: qsTr("Linking"); value: qsTr("stereo-linked") }

                SectionHeader { text: qsTr("Gain reduction") }
                MeterBar {
                    objectName: "grMeter"
                    visible: EngineControl.connected
                    label: qsTr("Gain reduction")
                    value: EngineControl.gainReductionDb
                    from: 0
                    to: 12
                    valueText: Theme.fmt(EngineControl.gainReductionDb, 1) + " dB"
                    rangeText: qsTr("0 – 12 dB · instantaneous gain reduction, sampled 10×/s")
                }
                Label {
                    visible: !EngineControl.connected
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    color: Theme.textMuted
                    font.pixelSize: Theme.fontLabel
                    text: qsTr("Gain reduction is shown while connected to the running engine.")
                }
                Label {
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    color: Theme.textFaint
                    font.pixelSize: Theme.fontSmall
                    text: qsTr("The ceiling applies to sample peaks; inter-sample (true) peaks may exceed it slightly.")
                }
            }
        }

        ControlNote {}
    }
}
