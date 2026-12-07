// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import CiAYN.Gui

// How the values on an effect page relate to the running engine (M16).
Rectangle {
    id: root

    readonly property bool live: EngineControl.connected
    readonly property string text: live
        ? qsTr("Changes apply live to the running engine and are not saved: restarting routing starts from the selected preset. Figures and plots are computed from the values in effect.")
        : CiaynController.routingRunning
          ? qsTr("Live adjustment unavailable: %1. The values shown are the last known ones.").arg(EngineControl.connectionText)
          : qsTr("Routing is off: these are the actual values of the %1 preset, from the effect chain itself. Start routing to adjust them live.").arg(CiaynController.displayedPreset)
    readonly property color tone: live ? Theme.accent : Theme.info

    Layout.fillWidth: true
    implicitHeight: label.implicitHeight + 2 * Theme.s3
    radius: Theme.radius
    color: Qt.rgba(tone.r, tone.g, tone.b, 0.08)
    border.color: Qt.rgba(tone.r, tone.g, tone.b, 0.35)

    Label {
        id: label
        anchors.fill: parent
        anchors.margins: Theme.s3
        text: "ⓘ  " + root.text
        wrapMode: Text.WordWrap
        color: Theme.textMuted
        font.pixelSize: Theme.fontLabel
    }
}
