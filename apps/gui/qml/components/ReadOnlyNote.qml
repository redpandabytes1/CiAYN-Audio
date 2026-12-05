import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import CiAYN.Gui

// Explains why effect parameters are shown read-only.
Rectangle {
    id: root

    property string text: qsTr("Read-only. These are the actual values of the preset shown above, "
                             + "taken from the effect chain itself. Presets are applied when CiAYN "
                             + "starts; live adjustment of individual parameters will be available "
                             + "after the runtime-control API is implemented.")

    Layout.fillWidth: true
    implicitHeight: label.implicitHeight + 2 * Theme.s3
    radius: Theme.radius
    color: Qt.rgba(Theme.info.r, Theme.info.g, Theme.info.b, 0.08)
    border.color: Qt.rgba(Theme.info.r, Theme.info.g, Theme.info.b, 0.35)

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
