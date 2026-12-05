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
                    heading: qsTr("All-pass ×8")
                    detail: root.s ? (root.s.allpass_active ? qsTr("depth %1").arg(Theme.fmt(root.s.depth, 2)) : qsTr("skipped (depth 0)")) : "—"
                    highlight: root.s !== undefined && root.s.allpass_active
                }
                Arrow {}
                FlowBox {
                    heading: qsTr("× width")
                    detail: root.s ? Theme.fmt(root.s.width, 2) : "—"
                    highlight: root.s !== undefined && root.s.width !== 1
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
                        width: Math.max(6, parent.width * 0.4 * (root.s ? root.s.width : 1))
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
                MeterBar {
                    label: qsTr("Width (side gain)")
                    value: root.s ? root.s.width : 1
                    from: 0
                    to: 2
                    reference: 1
                    valueText: root.s ? Theme.fmt(root.s.width, 2) : "—"
                    rangeText: qsTr("0 (mono) – 2; 1 = unchanged")
                }
                MeterBar {
                    label: qsTr("Depth (phase dispersion)")
                    value: root.s ? root.s.depth : 0
                    valueText: root.s ? Theme.fmt(root.s.depth, 2) : "—"
                    rangeText: qsTr("0 (off) – 1")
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

        ReadOnlyNote {}
    }
}
