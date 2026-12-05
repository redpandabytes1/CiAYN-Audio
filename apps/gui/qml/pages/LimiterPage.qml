import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import CiAYN.Gui

// Master Limiter: ceiling, lookahead and release; static transfer curve.
ScrollView {
    id: root

    readonly property string title: qsTr("Master Limiter")
    readonly property var info: CiaynController.presetInfo
    readonly property var l: info.effects ? info.effects.limiter : undefined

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
                    property real ceiling: root.l ? root.l.ceiling_db : NaN
                    onCeilingChanged: requestPaint()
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
                        // Limiter curve.
                        ctx.strokeStyle = Theme.accent
                        ctx.lineWidth = 2
                        ctx.beginPath()
                        ctx.moveTo(x(lo), y(lo)); ctx.lineTo(x(ceiling), y(ceiling)); ctx.lineTo(x(hi), y(ceiling))
                        ctx.stroke()
                        ctx.fillStyle = Theme.warn
                        ctx.fillText(qsTr("ceiling %1 dBFS").arg(ceiling.toFixed(1)), x(lo) + 6, y(ceiling) - 6)
                        ctx.fillStyle = Theme.textFaint
                        ctx.fillText(qsTr("input dBFS →"), right - 70, bottom - 6)
                    }
                }
            }

            Card {
                title: qsTr("Settings")
                Layout.fillWidth: true
                Layout.fillHeight: true
                ValueRow {
                    label: qsTr("Ceiling (sample peak)")
                    value: root.l ? Theme.fmt(root.l.ceiling_db, 1) + " dBFS" : "—"
                    note: root.l ? qsTr("×%1").arg(Theme.fmt(root.l.ceiling_linear, 6)) : ""
                }
                ValueRow {
                    label: qsTr("Lookahead")
                    value: root.l ? Theme.fmt(root.l.lookahead_ms, 1) + " ms" : "—"
                    note: root.l ? qsTr("= %1 samples latency").arg(root.l.latency_samples) : ""
                }
                ValueRow { label: qsTr("Release time constant"); value: root.l ? Theme.fmt(root.l.release_ms, 0) + " ms" : "—" }
                ValueRow { label: qsTr("Attack"); value: qsTr("immediate (within lookahead)") }
                ValueRow { label: qsTr("Linking"); value: qsTr("stereo-linked") }

                SectionHeader { text: qsTr("Gain reduction") }
                Label {
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    color: Theme.textMuted
                    font.pixelSize: Theme.fontLabel
                    text: qsTr("Live gain-reduction metering is not available yet: the running CiAYN process does not publish meter data. It will arrive together with the runtime-control API.")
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

        ReadOnlyNote {}
    }
}
