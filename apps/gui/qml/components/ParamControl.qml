// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import CiAYN.Gui

// One engine parameter as a live control (M16). Range, class, ramp and
// description come from the engine (get_parameters); only the control's
// scale and display precision are chosen here. Reconfiguration-class
// parameters are staged and need Apply… plus a confirmation.
ColumnLayout {
    id: root

    property string paramId
    property string label
    property string unitText: ""
    property int decimals: -1
    // Shown while no engine metadata is known (routing off): the preset's value.
    property string fallbackText: "—"
    property string note: ""

    readonly property var p: EngineControl.revision >= 0 ? EngineControl.param(root.paramId) : ({})
    readonly property bool known: p.id !== undefined
    readonly property bool live: EngineControl.connected && known
    readonly property real span: known ? p.max - p.min : 1
    readonly property int places: decimals >= 0 ? decimals
        : !known ? 2 : p.type === "integer" ? 0 : span >= 500 ? 0 : span >= 20 ? 1 : 2
    readonly property string unit: unitText.length > 0 ? unitText : known && p.unit !== undefined ? p.unit : ""
    readonly property bool logScale: known && p.min > 0 && p.max / p.min >= 20
                                     && ["Hz", "ms", "s", "taps"].indexOf(p.unit) >= 0
    readonly property string classText: !known ? ""
        : p.reconfigure ? qsTr("Needs reconfiguration")
        : p.class === "live_ramped" ? qsTr("Live · %1 ms ramp").arg(p.ramp_ms)
        : qsTr("Live")

    function snap(v) {
        if (!known)
            return v
        if (p.step !== undefined && p.step > 0)
            v = p.min + Math.round((v - p.min) / p.step) * p.step
        if (p.type === "integer")
            v = Math.round(v)
        if (p.parity === "odd" && Math.abs(v % 2) !== 1)
            v = v + 1 <= p.max ? v + 1 : v - 1
        if (p.parity === "even" && Math.abs(v % 2) === 1)
            v = v + 1 <= p.max ? v + 1 : v - 1
        return Math.max(p.min, Math.min(p.max, v))
    }

    objectName: "param:" + paramId
    Layout.fillWidth: true
    spacing: 4

    RowLayout {
        Layout.fillWidth: true
        spacing: Theme.s2
        Label {
            text: root.label
            color: Theme.textMuted
            font.pixelSize: Theme.fontBody
            Layout.fillWidth: true
            elide: Text.ElideRight
            ToolTip.visible: hover.hovered && root.known
            ToolTip.text: root.known ? root.p.description : ""
            HoverHandler { id: hover }
        }
        Label {
            visible: root.note.length > 0
            text: root.note
            color: Theme.textFaint
            font.pixelSize: Theme.fontSmall
        }
        Label {
            visible: root.classText.length > 0
            text: root.classText
            color: root.known && root.p.reconfigure ? Theme.warn : Theme.textFaint
            font.pixelSize: Theme.fontSmall
        }
        Label {
            visible: !root.known
            text: root.fallbackText
            color: Theme.text
            font.family: Theme.monoFamily
            font.pixelSize: Theme.fontBody
        }
    }

    NumberControl {
        id: control
        visible: root.known
        value: root.known ? root.p.value : 0
        from: root.known ? root.p.min : 0
        to: root.known ? root.p.max : 1
        logScale: root.logScale
        decimals: root.places
        unit: root.unit
        editable: root.live && root.p.enabled === true
        snap: v => root.snap(v)
        accessibleName: root.label
        accessibleDescription: root.known ? root.p.description : ""
        onEdited: (value, dragging) => EngineControl.setValue(root.paramId, value, dragging)
    }

    RowLayout {
        visible: root.live && root.p.ui === "staged"
        Layout.fillWidth: true
        spacing: Theme.s2
        Label {
            text: qsTr("Applying this briefly interrupts audio (the effect chain is rebuilt).")
            color: Theme.textMuted
            font.pixelSize: Theme.fontSmall
            wrapMode: Text.WordWrap
            Layout.fillWidth: true
        }
        Button {
            objectName: "apply"
            text: qsTr("Apply…")
            onClicked: EngineControl.applyStaged(root.paramId)
        }
        Button {
            objectName: "discard"
            text: qsTr("Discard")
            flat: true
            onClicked: EngineControl.discardStaged(root.paramId)
        }
    }

    ParamStateMarker {
        objectName: "marker"
        Layout.fillWidth: true
        ui: root.known ? root.p.ui : "idle"
        message: root.known ? root.p.message : ""
        stale: root.known && !EngineControl.connected && CiaynController.routingRunning
    }
}
