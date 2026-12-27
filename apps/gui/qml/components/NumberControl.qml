// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import CiAYN.Gui

// Slider plus numeric field for one value (M16). Emits edited(value,
// dragging) on user input only; it never changes `value` itself: the
// owner decides what is shown (the engine's value or the user's pending
// one). Keyboard: arrows = fine step, Page Up / Page Down = coarse step,
// Enter in the field commits a typed value.
RowLayout {
    id: root

    property real value: 0
    property real from: 0
    property real to: 1
    property bool logScale: false
    property int decimals: 2
    property string unit
    property bool editable: true
    property string accessibleName
    property string accessibleDescription
    // Values are passed through snap() before being emitted (step, parity).
    property var snap: v => v
    property alias slider: sliderItem
    property alias field: field

    signal edited(real value, bool dragging)

    function toPos(v) {
        if (!(to > from))
            return 0
        if (logScale)
            return Math.log(Math.max(v, from) / from) / Math.log(to / from)
        return (v - from) / (to - from)
    }
    function fromPos(p) {
        return logScale ? from * Math.pow(to / from, p) : from + p * (to - from)
    }
    function rounded(v) {
        const k = Math.pow(10, decimals)
        return root.snap(Math.round(v * k) / k)
    }
    function emitFromSlider(dragging) {
        root.edited(root.rounded(root.fromPos(sliderItem.value)), dragging)
    }

    spacing: Theme.s3
    Layout.fillWidth: true

    Slider {
        id: sliderItem
        objectName: "slider"
        Layout.fillWidth: true
        from: 0
        to: 1
        value: root.toPos(root.value)
        stepSize: 0.005
        enabled: root.editable
        Accessible.name: root.accessibleName
        Accessible.description: root.accessibleDescription
        onMoved: root.emitFromSlider(pressed)
        onPressedChanged: if (!pressed) root.emitFromSlider(false)
        Keys.onPressed: event => {
            if (event.key === Qt.Key_PageUp || event.key === Qt.Key_PageDown) {
                const delta = (event.key === Qt.Key_PageUp ? 1 : -1) * 0.05
                sliderItem.value = Math.max(0, Math.min(1, sliderItem.value + delta))
                root.emitFromSlider(false)
                event.accepted = true
            }
        }
    }
    TextField {
        id: field
        objectName: "field"
        enabled: root.editable
        implicitWidth: 96
        horizontalAlignment: TextInput.AlignRight
        font.family: Theme.monoFamily
        font.pixelSize: Theme.fontBody
        color: Theme.text
        selectByMouse: true
        inputMethodHints: Qt.ImhFormattedNumbersOnly
        Accessible.name: root.accessibleName + " " + qsTr("value")
        Accessible.description: root.accessibleDescription
        background: Rectangle {
            radius: 4
            color: Theme.surfaceSunken
            border.color: field.activeFocus ? Theme.accent : Theme.border
        }
        Binding on text {
            when: !field.activeFocus
            value: Number(root.value).toFixed(root.decimals)
        }
        onAccepted: {
            const n = Number(text.trim().replace(",", "."))
            if (text.trim().length > 0 && !isNaN(n))
                root.edited(n, false)   // typed values are sent as typed: the engine validates
            field.focus = false
        }
    }
    Label {
        visible: root.unit.length > 0
        text: root.unit
        color: Theme.textFaint
        font.pixelSize: Theme.fontLabel
        Layout.minimumWidth: 32
    }
}
