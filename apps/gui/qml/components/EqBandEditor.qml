// SPDX-License-Identifier: GPL-3.0-or-later
pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import CiAYN.Gui

// Live editor of equalizer.bands (M16). Every edit sends the whole band
// list (the API's unit), on its own; ranges come from the engine's band
// metadata, the frequency limit from the engine's sample rate (Nyquist).
ColumnLayout {
    id: root

    readonly property var p: EngineControl.revision >= 0 ? EngineControl.param("equalizer.bands") : ({})
    readonly property bool known: p.id !== undefined
    readonly property bool live: EngineControl.connected && known
    readonly property var bands: known && p.value ? p.value : []
    readonly property var meta: known && p.band ? p.band : ({})
    readonly property int maxBands: known ? p.max_bands : 0
    readonly property real nyquist: EngineControl.sampleRate > 0 ? EngineControl.sampleRate / 2 : 24000
    readonly property real freqMax: Math.min(20000, Math.floor(nyquist - 1))

    function edited(index, field, value, dragging) {
        const b = JSON.parse(JSON.stringify(root.bands))
        b[index][field] = value
        EngineControl.setValue("equalizer.bands", b, dragging)
    }
    function removeBand(index) {
        const b = JSON.parse(JSON.stringify(root.bands))
        b.splice(index, 1)
        EngineControl.setValue("equalizer.bands", b, false)
    }
    function addBand() {
        const b = JSON.parse(JSON.stringify(root.bands))
        b.push(EngineControl.suggestBand(root.bands))
        EngineControl.setValue("equalizer.bands", b, false)
    }

    objectName: "eqBandEditor"
    Layout.fillWidth: true
    spacing: Theme.s3

    Label {
        visible: root.bands.length === 0
        text: qsTr("No bands: the response is flat (the filter is a pure delay).")
        color: Theme.textMuted
        wrapMode: Text.WordWrap
        Layout.fillWidth: true
    }

    Repeater {
        model: root.bands.length
        delegate: ColumnLayout {
            id: row
            required property int index
            readonly property var band: root.bands[index] || ({})
            objectName: "band" + index
            Layout.fillWidth: true
            spacing: 2

            RowLayout {
                Layout.fillWidth: true
                Label {
                    text: qsTr("Band %1").arg(row.index + 1)
                    color: Theme.text
                    font.pixelSize: Theme.fontBody
                    font.weight: Font.DemiBold
                    Layout.fillWidth: true
                }
                Button {
                    objectName: "remove"
                    text: qsTr("Remove")
                    flat: true
                    enabled: root.live
                    Accessible.name: qsTr("Remove band %1").arg(row.index + 1)
                    onClicked: root.removeBand(row.index)
                }
            }
            NumberControl {
                objectName: "frequency"
                value: row.band.frequency_hz !== undefined ? row.band.frequency_hz : 1000
                from: 20
                to: root.freqMax
                logScale: true
                decimals: 0
                unit: "Hz"
                editable: root.live
                accessibleName: qsTr("Band %1 frequency").arg(row.index + 1)
                onEdited: (value, dragging) => root.edited(row.index, "frequency_hz", value, dragging)
            }
            NumberControl {
                objectName: "gain"
                value: row.band.gain_db !== undefined ? row.band.gain_db : 0
                from: root.meta.gain_db ? root.meta.gain_db.min : -24
                to: root.meta.gain_db ? root.meta.gain_db.max : 24
                decimals: 1
                unit: "dB"
                editable: root.live
                accessibleName: qsTr("Band %1 gain").arg(row.index + 1)
                onEdited: (value, dragging) => root.edited(row.index, "gain_db", value, dragging)
            }
            NumberControl {
                objectName: "bandwidth"
                value: row.band.bandwidth_octaves !== undefined ? row.band.bandwidth_octaves : 1
                from: root.meta.bandwidth_octaves ? root.meta.bandwidth_octaves.min : 0.05
                to: root.meta.bandwidth_octaves ? root.meta.bandwidth_octaves.max : 6
                logScale: true
                decimals: 2
                unit: qsTr("oct")
                editable: root.live
                accessibleName: qsTr("Band %1 bandwidth").arg(row.index + 1)
                onEdited: (value, dragging) => root.edited(row.index, "bandwidth_octaves", value, dragging)
            }
        }
    }

    RowLayout {
        Layout.fillWidth: true
        Button {
            objectName: "addBand"
            text: qsTr("Add band")
            enabled: root.live && root.bands.length < root.maxBands
            onClicked: root.addBand()
        }
        Label {
            text: root.known ? qsTr("%1 of %2 bands. A new band starts at 0 dB (no audible change), 1 octave wide.")
                                   .arg(root.bands.length).arg(root.maxBands) : ""
            color: Theme.textFaint
            font.pixelSize: Theme.fontSmall
            wrapMode: Text.WordWrap
            Layout.fillWidth: true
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
