// SPDX-License-Identifier: GPL-3.0-or-later
pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import CiAYN.Gui

// Differential Surround: Mid/Side signal flow and the configured width,
// depth and all-pass network.
ScrollView {
    id: root

    readonly property string title: qsTr("Differential Surround")
    readonly property var info: CiaynController.presetInfo
    readonly property var s: info.effects ? info.effects.surround : undefined

    contentWidth: availableWidth
    padding: Theme.s6
    clip: true

    component FlowBox: Rectangle {
        id: box
        property string heading
        property string detail
        property bool highlight: false
        implicitWidth: 150
        implicitHeight: 64
        radius: 6
        color: highlight ? Qt.rgba(Theme.accent.r, Theme.accent.g, Theme.accent.b, 0.12) : Theme.surfaceSunken
        border.color: highlight ? Theme.accent : Theme.border
        Column {
            anchors.centerIn: parent
            spacing: 2
            Label {
                text: box.heading
                color: Theme.text
                font.pixelSize: Theme.fontBody
                font.weight: Font.DemiBold
                anchors.horizontalCenter: parent.horizontalCenter
            }
            Label {
                text: box.detail
                color: Theme.textMuted
                font.pixelSize: Theme.fontSmall
                font.family: Theme.monoFamily
                anchors.horizontalCenter: parent.horizontalCenter
            }
        }
    }
    component Arrow: Label {
        text: "→"
        color: Theme.textFaint
        font.pixelSize: 18
    }

    ColumnLayout {
        width: root.availableWidth
        spacing: Theme.s5

        EffectPageHeader {
            stage: qsTr("Stage 3 of 5")
            title: root.title
            activeInPreset: root.s !== undefined && root.s.active
            switchParam: "surround.enabled"
            presetEnabled: root.s === undefined || root.s.enabled !== false
            summary: qsTr("Mid/Side processing: the mid (L+R) is never touched, so mono stays mono and L+R is preserved. Only existing stereo differences are widened and phase-dispersed.")
        }

        Card {
            title: qsTr("Signal flow")
            subtitle: qsTr("Values of the %1 preset").arg(CiaynController.displayedPreset)
            Layout.fillWidth: true

            Flow {
                Layout.fillWidth: true
                spacing: Theme.s3
                FlowBox { heading: "L, R"; detail: qsTr("input") }
                Arrow {}
                FlowBox { heading: "M = ½(L+R)"; detail: qsTr("unchanged") }
                FlowBox { heading: "S = ½(L−R)"; detail: qsTr("side") }
                Arrow {}
                FlowBox {
                    heading: qsTr("Delay")
                    detail: root.s && root.s.delay_ms !== undefined
                            ? (root.s.delay_ms > 0 ? qsTr("%1 ms").arg(Theme.fmt(root.s.delay_ms, 1)) : qsTr("none")) : "—"
                    highlight: root.s !== undefined && root.s.delay_ms > 0
                }
                Arrow {}
                FlowBox {
                    heading: qsTr("All-pass ×8")
                    detail: root.s ? (root.s.allpass_active ? qsTr("depth %1").arg(Theme.fmt(root.s.depth, 2)) : qsTr("skipped (depth 0)")) : "—"
                    highlight: root.s !== undefined && root.s.allpass_active
                }
                Arrow {}
                FlowBox {
                    heading: qsTr("Low-pass")
                    detail: root.s && root.s.lp_cutoff_hz !== undefined
                            ? (root.s.lp_cutoff_hz > 0 ? Theme.fmtHz(root.s.lp_cutoff_hz) : qsTr("off")) : "—"
                    highlight: root.s !== undefined && root.s.lp_cutoff_hz > 0
                }
                Arrow {}
                FlowBox {
                    heading: qsTr("× width")
                    detail: root.s ? Theme.fmt(root.s.width, 2) + (root.s.reverse ? qsTr(" · reversed") : "") : "—"
                    highlight: root.s !== undefined && (root.s.width !== 1 || root.s.reverse === true)
                }
                Arrow {}
                FlowBox {
                    heading: qsTr("Mix")
                    detail: root.s && root.s.mix !== undefined ? qsTr("%1 % wet").arg(Math.round(root.s.mix * 100)) : "—"
                    highlight: root.s !== undefined && root.s.mix !== undefined && root.s.mix !== 1
                }
                Arrow {}
                FlowBox { heading: "M ± S′"; detail: qsTr("L′, R′ output") }
            }
        }

        GridLayout {
            Layout.fillWidth: true
            columns: root.availableWidth > 900 ? 2 : 1
            columnSpacing: Theme.s4
            rowSpacing: Theme.s4

            Card {
                title: qsTr("Stereo image")
                Layout.fillWidth: true
                Layout.fillHeight: true

                // Side gain relative to the original image (width 1 = unchanged).
                Item {
                    Layout.fillWidth: true
                    implicitHeight: 120
                    Rectangle {
                        anchors.centerIn: parent
                        width: parent.width * 0.4
                        height: 70
                        radius: height / 2
                        color: "transparent"
                        border.color: Theme.borderStrong
                        border.width: 1
                    }
                    Rectangle {
                        anchors.centerIn: parent
                        // 1.2: width goes up to 5; the shape stops at the card edge (the label gives the value).
                        width: Math.max(6, Math.min(parent.width, parent.width * 0.4 * (root.s ? root.s.width : 1)))
                        height: 70
                        radius: height / 2
                        color: Qt.rgba(Theme.accent.r, Theme.accent.g, Theme.accent.b, 0.15)
                        border.color: Theme.accent
                        border.width: 2
                    }
                    Label {
                        anchors.bottom: parent.bottom
                        anchors.horizontalCenter: parent.horizontalCenter
                        text: qsTr("outline: original image · filled: side gain %1").arg(root.s ? Theme.fmt(root.s.width, 2) : "—")
                        color: Theme.textFaint
                        font.pixelSize: Theme.fontSmall
                    }
                }
                ParamControl {
                    paramId: "surround.width"
                    label: qsTr("Width (side gain: 0 mono, 1 unchanged)")
                    fallbackText: root.s ? Theme.fmt(root.s.width, 2) : "—"
                }
                ParamControl {
                    paramId: "surround.depth"
                    label: qsTr("Depth (phase dispersion, 0 = off)")
                    fallbackText: root.s ? Theme.fmt(root.s.depth, 2) : "—"
                }
                ParamControl {
                    paramId: "surround.delay_ms"
                    label: qsTr("Delay (processed side)")
                    decimals: 1
                    fallbackText: root.s && root.s.delay_ms !== undefined ? Theme.fmt(root.s.delay_ms, 1) + " ms" : "—"
                }
                ParamControl {
                    paramId: "surround.reverse"
                    label: qsTr("Reverse (swap left and right)")
                    fallbackText: root.s && root.s.reverse !== undefined ? (root.s.reverse ? qsTr("on") : qsTr("off")) : "—"
                }
                ParamControl {
                    paramId: "surround.mix"
                    label: qsTr("Wet/dry mix (0 % = unprocessed)")
                    displayScale: 100
                    decimals: 0
                    unitText: "%"
                    fallbackText: root.s && root.s.mix !== undefined ? Math.round(root.s.mix * 100) + " %" : "—"
                }
                ParamControl {
                    paramId: "surround.lp_cutoff_hz"
                    label: qsTr("Low-pass cutoff (processed side)")
                    onDefault: 8000
                    fallbackText: root.s && root.s.lp_cutoff_hz !== undefined
                                  ? (root.s.lp_cutoff_hz > 0 ? Theme.fmtHz(root.s.lp_cutoff_hz) : qsTr("off")) : "—"
                }
            }

            Card {
                title: qsTr("All-pass network")
                Layout.fillWidth: true
                Layout.fillHeight: true
                ValueRow {
                    label: qsTr("State")
                    value: root.s ? (root.s.allpass_active ? qsTr("active") : qsTr("skipped")) : "—"
                }
                ValueRow { label: qsTr("Latency"); value: root.s ? root.s.latency_samples + " samples" : "—" }
                SectionHeader { text: qsTr("Section break frequencies") }
                Label {
                    visible: root.s !== undefined && !root.s.allpass_active
                    text: qsTr("Not used: with depth 0 the all-pass network is skipped.")
                    color: Theme.textMuted
                    font.pixelSize: Theme.fontLabel
                    wrapMode: Text.WordWrap
                    Layout.fillWidth: true
                }
                Flow {
                    visible: root.s !== undefined && root.s.allpass_active
                    Layout.fillWidth: true
                    spacing: 6
                    Repeater {
                        model: root.s ? root.s.break_frequencies_hz : []
                        delegate: Rectangle {
                            id: chip
                            required property real modelData
                            implicitWidth: bf.implicitWidth + 14
                            implicitHeight: 24
                            radius: 4
                            color: Theme.surfaceSunken
                            border.color: Theme.border
                            Label {
                                id: bf
                                anchors.centerIn: parent
                                text: Theme.fmtHz(chip.modelData)
                                color: Theme.text
                                font.family: Theme.monoFamily
                                font.pixelSize: Theme.fontSmall
                            }
                        }
                    }
                }
                Label {
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    color: Theme.textFaint
                    font.pixelSize: Theme.fontSmall
                    text: qsTr("Each section is a unit-magnitude first-order all-pass; together they spread the side signal's phase without changing its level.")
                }
            }
        }

        ControlNote {}
    }
}
