// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtQuick.Controls
import CiAYN.Gui

// Small state badge: kind = ok | warn | error | info | accent | off.
Rectangle {
    id: root

    property string text
    property string kind: "off"
    readonly property color tone: Theme.stateColor(kind)

    implicitWidth: row.implicitWidth + 20
    implicitHeight: 24
    radius: height / 2
    color: Qt.rgba(tone.r, tone.g, tone.b, 0.14)
    border.color: Qt.rgba(tone.r, tone.g, tone.b, 0.45)
    border.width: 1

    Accessible.role: Accessible.StaticText
    Accessible.name: text

    Row {
        id: row
        anchors.centerIn: parent
        spacing: 6
        Rectangle {
            width: 7
            height: 7
            radius: 3.5
            color: root.tone
            anchors.verticalCenter: parent.verticalCenter
        }
        Label {
            text: root.text
            color: root.tone
            font.pixelSize: Theme.fontSmall
            font.weight: Font.DemiBold
            anchors.verticalCenter: parent.verticalCenter
        }
    }
}
