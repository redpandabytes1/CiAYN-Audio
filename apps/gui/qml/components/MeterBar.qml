// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import CiAYN.Gui

// Read-only position of a value within its valid range (no handle: this is
// a display, not a control).
ColumnLayout {
    id: root

    property string label
    property real value: 0
    property real from: 0
    property real to: 1
    property real reference: NaN     // optional tick, e.g. the neutral value
    property string valueText: value.toFixed(2)
    property string rangeText: from + " – " + to

    Layout.fillWidth: true
    spacing: 4

    RowLayout {
        Layout.fillWidth: true
        Label {
            text: root.label
            color: Theme.textMuted
            font.pixelSize: Theme.fontBody
            Layout.fillWidth: true
        }
        Label {
            text: root.valueText
            color: Theme.text
            font.family: Theme.monoFamily
            font.pixelSize: Theme.fontBody
        }
    }
    Rectangle {
        Layout.fillWidth: true
        implicitHeight: 6
        radius: 3
        color: Theme.surfaceSunken
        border.color: Theme.border

        Rectangle {
            width: parent.width * Math.max(0, Math.min(1, (root.value - root.from) / (root.to - root.from)))
            height: parent.height
            radius: 3
            color: Theme.accent
        }
        Rectangle {
            visible: !isNaN(root.reference)
            x: parent.width * (root.reference - root.from) / (root.to - root.from) - 1
            width: 2
            height: parent.height + 6
            y: -3
            color: Theme.textMuted
        }
    }
    Label {
        text: qsTr("valid range %1").arg(root.rangeText)
        color: Theme.textFaint
        font.pixelSize: Theme.fontSmall
    }
}
