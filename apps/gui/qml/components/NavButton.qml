// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtQuick.Controls
import CiAYN.Gui

// Sidebar entry. Keyboard: Tab/arrow focus, Enter/Space activates.
AbstractButton {
    id: root

    property string glyph
    property string shortcutHint
    property string stateKind: ""   // optional status dot

    checkable: true
    implicitHeight: 38
    implicitWidth: 200
    focusPolicy: Qt.StrongFocus
    Accessible.role: Accessible.PageTab
    Accessible.name: text

    background: Rectangle {
        radius: 6
        color: root.checked ? Theme.surfaceRaised
             : root.hovered ? Qt.rgba(1, 1, 1, 0.03) : "transparent"
        border.width: root.visualFocus ? 2 : 0
        border.color: Theme.accent

        Rectangle {
            visible: root.checked
            width: 3
            height: parent.height - 14
            radius: 1.5
            anchors.left: parent.left
            anchors.verticalCenter: parent.verticalCenter
            color: Theme.accent
        }
    }

    contentItem: Item {
        Label {
            id: glyphLabel
            text: root.glyph
            width: 22
            horizontalAlignment: Text.AlignHCenter
            anchors.left: parent.left
            anchors.leftMargin: 10
            anchors.verticalCenter: parent.verticalCenter
            color: root.checked ? Theme.accent : Theme.textMuted
            font.pixelSize: Theme.fontBody
            font.family: Theme.monoFamily
        }
        Label {
            text: root.text
            anchors.left: glyphLabel.right
            anchors.leftMargin: 8
            anchors.right: dot.left
            anchors.rightMargin: 6
            anchors.verticalCenter: parent.verticalCenter
            elide: Text.ElideRight
            color: root.checked ? Theme.text : Theme.textMuted
            font.pixelSize: Theme.fontBody
            font.weight: root.checked ? Font.DemiBold : Font.Normal
        }
        Rectangle {
            id: dot
            visible: root.stateKind.length > 0
            width: 6
            height: 6
            radius: 3
            color: Theme.stateColor(root.stateKind)
            anchors.right: hint.left
            anchors.rightMargin: 8
            anchors.verticalCenter: parent.verticalCenter
        }
        Label {
            id: hint
            text: root.shortcutHint
            anchors.right: parent.right
            anchors.rightMargin: 10
            anchors.verticalCenter: parent.verticalCenter
            color: Theme.textFaint
            font.pixelSize: Theme.fontSmall
        }
    }
}
