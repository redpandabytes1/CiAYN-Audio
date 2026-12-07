// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import CiAYN.Gui

// "Label ........ value unit" row for read-only values.
RowLayout {
    id: root

    property string label
    property string value
    property string unit
    property string note
    property color valueColor: Theme.text

    Layout.fillWidth: true
    spacing: Theme.s2

    Label {
        text: root.label
        color: Theme.textMuted
        font.pixelSize: Theme.fontBody
        Layout.fillWidth: true
        elide: Text.ElideRight
    }
    Label {
        visible: root.note.length > 0
        text: root.note
        color: Theme.textFaint
        font.pixelSize: Theme.fontSmall
    }
    Label {
        text: root.value + (root.unit.length > 0 ? " " + root.unit : "")
        color: root.valueColor
        font.pixelSize: Theme.fontBody
        font.family: Theme.monoFamily
        horizontalAlignment: Text.AlignRight
    }
}
