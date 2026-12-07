// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtQuick.Controls
import CiAYN.Gui

// Command button: variant = primary | danger | neutral. Disabled state is
// visually distinct; keyboard focus shows a ring.
Button {
    id: root

    property string variant: "neutral"
    readonly property color tone: variant === "primary" ? Theme.accent
                                : variant === "danger" ? Theme.error : Theme.borderStrong

    implicitHeight: 34
    leftPadding: 16
    rightPadding: 16
    focusPolicy: Qt.StrongFocus
    Accessible.name: text

    contentItem: Label {
        text: root.text
        font.pixelSize: Theme.fontBody
        font.weight: Font.DemiBold
        horizontalAlignment: Text.AlignHCenter
        verticalAlignment: Text.AlignVCenter
        color: !root.enabled ? Theme.textFaint
             : root.variant === "primary" ? Theme.accentText
             : root.variant === "danger" ? Theme.error : Theme.text
    }

    background: Rectangle {
        radius: 6
        color: !root.enabled ? Theme.surfaceSunken
             : root.variant === "primary" ? (root.down ? Qt.darker(root.tone, 1.2) : root.hovered ? Qt.lighter(root.tone, 1.08) : root.tone)
             : root.down ? Theme.surfaceSunken : root.hovered ? Theme.surfaceRaised : Theme.surface
        border.width: root.visualFocus ? 2 : 1
        border.color: root.visualFocus ? Theme.text
                    : !root.enabled ? Theme.border
                    : root.variant === "danger" ? Qt.rgba(root.tone.r, root.tone.g, root.tone.b, 0.6)
                    : root.tone
    }
}
