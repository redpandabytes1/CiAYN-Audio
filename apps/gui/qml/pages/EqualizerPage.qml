// SPDX-License-Identifier: GPL-3.0-or-later
pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import CiAYN.Gui

// FIR Equalizer: band editor and filter controls (live, M16); the
// magnitude response computed from the actual FIR coefficients of the
// values in effect (or of the shown preset while routing is off).
ScrollView {
    id: root

    readonly property string title: qsTr("FIR Equalizer")
    readonly property var info: CiaynController.presetInfo
    readonly property var eq: info.effects ? info.effects.equalizer : undefined
    readonly property var response: eq ? eq.response : []
    readonly property real peakDb: {
        let m = 0
        for (const p of root.response)
            m = Math.max(m, Math.abs(p[1]))
        return m
    }
    readonly property real range: Math.max(6, Math.ceil((peakDb + 1.5) / 3) * 3)
    readonly property var eqStatus: EngineControl.status.equalizer !== undefined ? EngineControl.status.equalizer : ({})
    readonly property bool updating: EngineControl.connected && (!EngineControl.settled || !CiaynController.presetInfoLive)

    function actualAt(hz) {
        let best = undefined
        for (const p of root.response)
            if (best === undefined || Math.abs(Math.log(p[0] / hz)) < Math.abs(Math.log(best[0] / hz)))
                best = p
        return best ? best[1] : NaN
    }

    contentWidth: availableWidth
    padding: Theme.s6
    clip: true

    ColumnLayout {
        width: root.availableWidth
        spacing: Theme.s5

        EffectPageHeader {
            stage: qsTr("Stage 1 of 5")
            title: root.title
            activeInPreset: root.eq !== undefined && root.eq.active
            switchParam: "equalizer.enabled"
            presetEnabled: root.eq === undefined || root.eq.enabled !== false
            // No bands: the FIR still runs, as a flat pure delay.
            inactiveText: qsTr("Flat in %1 (pure delay)")
            summary: qsTr("Linear-phase FIR equalizer: every frequency is delayed equally, so the tonal changes add no phase distortion.")
        }

        Card {
            title: qsTr("Magnitude response")
            subtitle: (root.updating ? qsTr("Updating… ") : "")
                      + qsTr("Computed from the %1 actual filter coefficients of %2 at %3 Hz. Dots mark each band's nominal target.")
                      .arg(root.eq ? root.eq.tap_count : "—")
                      .arg(CiaynController.presetInfoLive ? qsTr("the values in effect")
                                                          : qsTr("the %1 preset").arg(CiaynController.displayedPreset))
                      .arg(root.info.sample_rate !== undefined ? root.info.sample_rate : "—")
            Layout.fillWidth: true

            ResponsePlot {
                Layout.fillWidth: true
                implicitHeight: 260
                opacity: root.updating ? 0.45 : 1
                points: root.response
                minDb: -root.range
                maxDb: root.range
                emptyText: qsTr("No response data (preset information unavailable)")
                markers: root.eq ? root.eq.bands.map(b => ({ hz: b.frequency_hz, db: b.gain_db,
                                                             label: Theme.fmtSigned(b.gain_db, 1) + " dB" })) : []
            }
        }

        GridLayout {
            Layout.fillWidth: true
            columns: root.availableWidth > 900 ? 2 : 1
            columnSpacing: Theme.s4
            rowSpacing: Theme.s4

            Card {
                title: qsTr("Bands")
                subtitle: EngineControl.connected ? qsTr("Each change sends the whole band list; the filter is redesigned off the audio thread and crossfaded in 20 ms.") : ""
                visible: EngineControl.connected || (EngineControl.revision >= 0 && EngineControl.param("equalizer.bands").id !== undefined)
                Layout.fillWidth: true
                Layout.columnSpan: parent.columns
                EqBandEditor {}
            }

            Card {
                title: qsTr("Response at the band centres")
                Layout.fillWidth: true
                Layout.fillHeight: true

                Label {
                    visible: root.eq !== undefined && root.eq.bands.length === 0
                    text: qsTr("No bands: the response is flat (the filter is a pure delay).")
                    color: Theme.textMuted
                    wrapMode: Text.WordWrap
                    Layout.fillWidth: true
                }
                GridLayout {
                    visible: root.eq !== undefined && root.eq.bands.length > 0
                    columns: 4
                    columnSpacing: Theme.s4
                    rowSpacing: 6
                    Layout.fillWidth: true
                    Repeater {
                        model: [qsTr("Frequency"), qsTr("Target"), qsTr("Bandwidth"), qsTr("Actual")]
                        delegate: Label {
                            required property string modelData
                            text: modelData
                            color: Theme.textFaint
                            font.pixelSize: Theme.fontSmall
                            font.capitalization: Font.AllUppercase
                        }
                    }
                    Repeater {
                        model: root.eq ? root.eq.bands : []
                        delegate: Repeater {
                            id: bandRow
                            required property var modelData
                            model: [Theme.fmtHz(bandRow.modelData.frequency_hz),
                                    Theme.fmtSigned(bandRow.modelData.gain_db, 1) + " dB",
                                    Theme.fmt(bandRow.modelData.bandwidth_octaves, 2) + " oct",
                                    Theme.fmtSigned(root.actualAt(bandRow.modelData.frequency_hz), 2) + " dB"]
                            delegate: Label {
                                required property string modelData
                                text: modelData
                                color: Theme.text
                                font.family: Theme.monoFamily
                                font.pixelSize: Theme.fontBody
                            }
                        }
                    }
                }
                Label {
                    visible: root.eq !== undefined && root.eq.bands.length > 0
                    text: qsTr("“Actual” is read from the computed response. Below a few hundred hertz the %1-tap filter cannot fully reach narrow targets.").arg(root.eq ? root.eq.tap_count : "")
                    color: Theme.textFaint
                    font.pixelSize: Theme.fontSmall
                    wrapMode: Text.WordWrap
                    Layout.fillWidth: true
                }
            }

            Card {
                title: qsTr("Filter")
                Layout.fillWidth: true
                Layout.fillHeight: true
                ParamControl {
                    paramId: "equalizer.tap_count"
                    label: qsTr("Taps")
                    fallbackText: root.eq ? String(root.eq.tap_count) : "—"
                }
                ParamControl {
                    paramId: "equalizer.kaiser_beta"
                    label: qsTr("Kaiser window β")
                    fallbackText: root.eq ? Theme.fmt(root.eq.kaiser_beta, 2) : "—"
                }
                ValueRow {
                    visible: EngineControl.connected
                    label: qsTr("Design")
                    value: !EngineControl.eqLive ? qsTr("live EQ unavailable (reconfiguration)")
                           : root.eqStatus.state === "designing" ? qsTr("designing…")
                           : root.eqStatus.state === "crossfading" ? qsTr("crossfading…")
                           : qsTr("idle")
                    note: root.eqStatus.last_design_ms !== undefined
                          ? qsTr("last %1 ms").arg(Theme.fmt(root.eqStatus.last_design_ms, 1)) : ""
                }
                ValueRow {
                    visible: EngineControl.connected && root.eqStatus.design_failures > 0
                    label: qsTr("Design failures")
                    value: String(root.eqStatus.design_failures)
                    valueColor: Theme.warn
                }
                ValueRow {
                    label: qsTr("Latency (group delay)")
                    value: root.eq ? Theme.fmtLatency(root.eq.latency_samples, root.info.sample_rate) : "—"
                }
                ValueRow { label: qsTr("Phase"); value: qsTr("linear (Type I)") }
                ValueRow {
                    label: qsTr("Largest deviation from 0 dB")
                    value: Theme.fmt(root.peakDb, 2) + " dB"
                }
            }
        }

        ControlNote {}
    }
}
