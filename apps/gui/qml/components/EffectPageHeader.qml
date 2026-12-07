// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import CiAYN.Gui

// Title block of an effect page with the effect's state in the shown preset.
ColumnLayout {
    id: root

    property string stage
    property string title
    property string summary
    property bool activeInPreset: false
    // Pill text when the effect is inactive (%1 = preset); default: exact bypass.
    property string inactiveText: ""

    readonly property string presetName: EngineControl.connected && EngineControl.presetText.length > 0
                                         ? EngineControl.presetText : PresetManager.displayName(CiaynController.displayedPreset)
    readonly property bool running: CiaynController.routingRunning

    Layout.fillWidth: true
    spacing: Theme.s2

    Label {
        text: root.stage
        color: Theme.accent
        font.pixelSize: Theme.fontSmall
        font.weight: Font.DemiBold
        font.capitalization: Font.AllUppercase
        font.letterSpacing: 1.2
    }
    RowLayout {
        Layout.fillWidth: true
        spacing: Theme.s3
        Label {
            text: root.title
            color: Theme.text
            font.pixelSize: Theme.fontDisplay
            font.weight: Font.DemiBold
            Layout.fillWidth: true
            elide: Text.ElideRight
        }
        StatusPill {
            text: root.activeInPreset ? qsTr("Active in %1").arg(root.presetName)
                : root.inactiveText.length > 0 ? root.inactiveText.arg(root.presetName)
                : qsTr("Off in %1 (exact bypass)").arg(root.presetName)
            kind: root.activeInPreset ? "ok" : "off"
        }
        StatusPill {
            text: root.running ? (CiaynController.bypassed ? qsTr("Routing bypassed") : qsTr("Running"))
                               : qsTr("Not running: next start")
            kind: root.running ? (CiaynController.bypassed ? "warn" : "accent") : "off"
        }
        ConnectionPill {
            visible: root.running
        }
    }
    Label {
        text: root.summary
        color: Theme.textMuted
        font.pixelSize: Theme.fontBody
        wrapMode: Text.WordWrap
        Layout.fillWidth: true
    }
}
