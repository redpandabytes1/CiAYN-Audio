// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import CiAYN.Gui

// Stereo Reverberation: room, decay, damping, pre-delay and mix of the
// shown preset, with the configured decay drawn to scale.
ScrollView {
    id: root

    readonly property string title: qsTr("Stereo Reverberation")
    readonly property var info: CiaynController.presetInfo
    readonly property var r: info.effects ? info.effects.reverb : undefined

    contentWidth: availableWidth
    padding: Theme.s6
    clip: true

    ColumnLayout {
        width: root.availableWidth
        spacing: Theme.s5

        EffectPageHeader {
            stage: qsTr("Stage 4 of 5")
            title: root.title
            activeInPreset: root.r !== undefined && root.r.active
            switchParam: "reverb.enabled"
            presetEnabled: root.r === undefined || root.r.enabled !== false
            summary: qsTr("Hybrid algorithmic reverb: pre-delay, early reflections and an 8-line feedback delay network. The dry path is not delayed.")
        }

        Card {
            title: qsTr("Decay")
            subtitle: qsTr("The configured broadband decay to −60 dB (RT60) after the pre-delay, drawn to scale. This is the design target, not a measurement.")
            Layout.fillWidth: true

            Canvas {
                id: decay
                Layout.fillWidth: true
                implicitHeight: 200
                property var cfg: root.r
                onCfgChanged: requestPaint()
                onWidthChanged: requestPaint()
                onPaint: {
                    const ctx = getContext("2d")
                    ctx.reset()
                    ctx.fillStyle = Theme.surfaceSunken
                    ctx.fillRect(0, 0, width, height)
                    if (!cfg)
                        return
                    const pre = cfg.pre_delay_ms / 1000, t60 = cfg.decay_time_seconds
                    const span = Math.max(0.5, (pre + t60) * 1.15)
                    const left = 40, bottom = height - 22, top = 12, right = width - 12
                    const x = t => left + (right - left) * t / span
                    const y = db => top + (bottom - top) * (-db) / 66
                    ctx.font = "10px sans-serif"
                    ctx.strokeStyle = Theme.border
                    ctx.fillStyle = Theme.textFaint
                    for (let db = 0; db >= -60; db -= 20) {
                        ctx.beginPath(); ctx.moveTo(left, y(db)); ctx.lineTo(right, y(db)); ctx.stroke()
                        ctx.fillText(db + " dB", 2, y(db) + 3)
                    }
                    const tick = span > 4 ? 1 : span > 1.5 ? 0.5 : 0.1
                    for (let t = 0; t <= span; t += tick) {
                        ctx.fillText(t.toFixed(tick < 0.5 ? 1 : 1) + " s", x(t) - 8, height - 6)
                    }
                    // Dry impulse at t = 0.
                    ctx.strokeStyle = Theme.textMuted
                    ctx.lineWidth = 2
                    ctx.beginPath(); ctx.moveTo(x(0), bottom); ctx.lineTo(x(0), y(0)); ctx.stroke()
                    // Wet: starts after pre-delay at the wet level, falls 60 dB over T60.
                    const wetDb = cfg.wet > 0 ? 20 * Math.log10(cfg.wet) : -66
                    ctx.strokeStyle = Theme.accent
                    ctx.beginPath()
                    ctx.moveTo(x(pre), bottom)
                    ctx.lineTo(x(pre), y(wetDb))
                    ctx.lineTo(x(pre + t60 * (wetDb + 66) / 60), y(-66))   // 60 dB per RT60
                    ctx.stroke()
                    ctx.fillStyle = Theme.accent
                    ctx.fillText(qsTr("wet %1 dB").arg(wetDb.toFixed(1)), x(pre) + 6, y(wetDb) - 4)
                    ctx.fillStyle = Theme.textMuted
                    ctx.fillText(qsTr("dry"), x(0) + 4, y(0) + 10)
                }
            }
        }

        GridLayout {
            Layout.fillWidth: true
            columns: root.availableWidth > 900 ? 2 : 1
            columnSpacing: Theme.s4
            rowSpacing: Theme.s4

            Card {
                title: qsTr("Space")
                Layout.fillWidth: true
                Layout.fillHeight: true
                ParamControl {
                    paramId: "reverb.room_size"
                    label: qsTr("Room size (delay scale)")
                    fallbackText: root.r ? Theme.fmt(root.r.room_size, 2) : "—"
                }
                ParamControl {
                    paramId: "reverb.decay_time_seconds"
                    label: qsTr("Decay time (RT60)")
                    fallbackText: root.r ? Theme.fmt(root.r.decay_time_seconds, 2) + " s" : "—"
                }
                ParamControl {
                    paramId: "reverb.damping_frequency_hz"
                    label: qsTr("Damping frequency")
                    note: qsTr("decay halves here")
                    fallbackText: root.r ? Theme.fmtHz(root.r.damping_frequency_hz) : "—"
                }
                ParamControl {
                    paramId: "reverb.pre_delay_ms"
                    label: qsTr("Pre-delay")
                    note: root.r ? root.r.pre_delay_samples + " samples" : ""
                    fallbackText: root.r ? Theme.fmt(root.r.pre_delay_ms, 1) + " ms" : "—"
                }
                ValueRow {
                    label: qsTr("Delay memory")
                    value: root.r ? Theme.fmt(root.r.memory_bytes / 1024, 0) + " KiB" : "—"
                }
            }

            Card {
                title: qsTr("Mix")
                Layout.fillWidth: true
                Layout.fillHeight: true
                ParamControl {
                    paramId: "reverb.wet"
                    label: qsTr("Wet (0 % with dry 100 % = exact bypass)")
                    displayScale: 100
                    decimals: 0
                    unitText: "%"
                    fallbackText: root.r ? Math.round(root.r.wet * 100) + " %" : "—"
                }
                ParamControl {
                    paramId: "reverb.dry"
                    label: qsTr("Dry")
                    displayScale: 100
                    decimals: 0
                    unitText: "%"
                    fallbackText: root.r ? Math.round(root.r.dry * 100) + " %" : "—"
                }
                ParamControl {
                    paramId: "reverb.stereo_width"
                    label: qsTr("Wet stereo width (0 = mono wet)")
                    fallbackText: root.r ? Theme.fmt(root.r.stereo_width, 2) : "—"
                }
                Label {
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    color: Theme.textFaint
                    font.pixelSize: Theme.fontSmall
                    text: qsTr("Raising wet from 0 starts from a cleared reverb tail (no stale sound from before).")
                }
                ValueRow { label: qsTr("Latency (dry path)"); value: root.r ? root.r.latency_samples + " samples" : "—" }
            }
        }

        ControlNote {}
    }
}
