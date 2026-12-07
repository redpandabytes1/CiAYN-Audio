// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import CiAYN.Gui

// One engine parameter as a live control (M16). Range, class, ramp and
// description come from the engine (get_parameters); only the control's
// scale and display precision are chosen here. Reconfiguration-class
// parameters are staged and need Apply… plus a confirmation.
// v1.1: boolean parameters render as a switch; a parameter with an
// "off_value" gets an inline On switch (the slider is disabled while off);
// displayScale shows the value scaled (e.g. 100 for %); `inactive` dims a
// control whose effect is switched off (it stays editable).
ColumnLayout {
    id: root

    property string paramId
    property string label
    property string unitText: ""
    property int decimals: -1
    // Shown while no engine metadata is known (routing off): the preset's value.
    property string fallbackText: "—"
    property string note: ""
    // Display only: shown value = engine value x displayScale.
    property real displayScale: 1
    // Value sent when an "off" parameter is switched on for the first time.
    property real onDefault: NaN
    property bool inactive: false
    property string inactiveText: qsTr("inactive")

    readonly property var p: EngineControl.revision >= 0 ? EngineControl.param(root.paramId) : ({})
    readonly property bool known: p.id !== undefined
    readonly property bool live: EngineControl.connected && known
    readonly property bool isBool: known && p.type === "boolean"
    readonly property bool hasOff: known && p.off_value !== undefined
    readonly property bool isOff: hasOff && p.value === p.off_value
    // The last value in range (an "off" parameter switched on returns to it).
    property real lastOn: NaN
    readonly property real span: (known && !isBool ? p.max - p.min : 1) * displayScale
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

    function onValue() {
        return !isNaN(lastOn) ? lastOn : !isNaN(onDefault) ? onDefault : p.min
    }
    onPChanged: if (known && !isBool && !isOff && p.value !== undefined && p.value >= p.min) lastOn = p.value

    objectName: "param:" + paramId
    Layout.fillWidth: true
    spacing: 4
    opacity: inactive ? 0.6 : 1.0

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
            objectName: "inactiveLabel"
            visible: root.inactive
            text: root.inactiveText
            color: Theme.warn
            font.pixelSize: Theme.fontSmall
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
        Switch {
            // Boolean parameter, or the On switch of an "off" parameter.
            objectName: root.isBool ? "switch" : "offSwitch"
            visible: root.isBool || root.hasOff
            checked: root.isBool ? root.p.value === true : !root.isOff
            enabled: root.live && root.p.enabled === true
            padding: 0
            Accessible.name: root.isBool ? root.label : qsTr("%1 on").arg(root.label)
            onToggled: EngineControl.setValue(root.paramId,
                                              root.isBool ? checked : (checked ? root.onValue() : root.p.off_value),
                                              false)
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
        visible: root.known && !root.isBool
        value: (root.known ? (root.isOff ? root.onValue() : root.p.value) : 0) * root.displayScale
        from: (root.known ? root.p.min : 0) * root.displayScale
        to: (root.known ? root.p.max : 1) * root.displayScale
        logScale: root.logScale
        decimals: root.places
        unit: root.unit
        editable: root.live && root.p.enabled === true && !root.isOff
        opacity: root.isOff ? 0.5 : 1.0
        snap: v => root.snap(v / root.displayScale) * root.displayScale
        accessibleName: root.label
        accessibleDescription: root.known ? root.p.description : ""
        onEdited: (value, dragging) => EngineControl.setValue(root.paramId, value / root.displayScale, dragging)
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
