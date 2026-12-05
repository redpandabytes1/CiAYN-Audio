pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import CiAYN.Gui

// Overview: routing state and controls, output, engine figures, preset,
// the five effects of the shown preset, problems and recent activity.
// Every value comes from `ciayn-routing status --json`, `preset-info` or,
// while connected, the engine's runtime control API (M16).
ScrollView {
    id: root

    signal navigate(int page)

    readonly property string title: qsTr("Dashboard")
    readonly property var info: CiaynController.presetInfo
    readonly property var fx: info.effects
    readonly property bool connected: CiaynController.pipewireState === CiaynController.PipeWireConnected
    readonly property bool running: CiaynController.routingRunning
    readonly property int columns: availableWidth > 1150 ? 3 : availableWidth > 720 ? 2 : 1

    contentWidth: availableWidth
    padding: Theme.s6
    clip: true

    ColumnLayout {
        width: root.availableWidth
        spacing: Theme.s5

        // ------------------------------------------------------------ header
        RowLayout {
            Layout.fillWidth: true
            spacing: Theme.s3
            ColumnLayout {
                Layout.fillWidth: true
                spacing: 2
                Label {
                    text: qsTr("CiAYN Audio")
                    color: Theme.text
                    font.pixelSize: Theme.fontDisplay
                    font.weight: Font.DemiBold
                }
                Label {
                    text: qsTr("Version %1 · system-wide enhancement via WirePlumber · status %2")
                          .arg(CiaynController.version)
                          .arg(CiaynController.lastUpdated.length > 0
                               ? qsTr("updated %1").arg(CiaynController.lastUpdated) : qsTr("not received yet"))
                    color: Theme.textMuted
                    font.pixelSize: Theme.fontBody
                }
            }
            StatusPill {
                text: root.connected ? qsTr("PipeWire connected")
                    : CiaynController.pipewireState === CiaynController.PipeWireUnavailable
                      ? qsTr("PipeWire unavailable") : qsTr("PipeWire unknown")
                kind: root.connected ? "ok"
                    : CiaynController.pipewireState === CiaynController.PipeWireUnavailable ? "error" : "off"
            }
            ActionButton {
                text: qsTr("Refresh")
                onClicked: CiaynController.refresh()
                ToolTip.visible: hovered
                ToolTip.text: qsTr("Query the routing status now (F5)")
            }
        }

        GridLayout {
            Layout.fillWidth: true
            columns: root.columns
            columnSpacing: Theme.s4
            rowSpacing: Theme.s4

            // -------------------------------------------------------- routing
            Card {
                title: qsTr("Routing")
                subtitle: qsTr("Applications → CiAYN → your selected output")
                Layout.fillWidth: true
                Layout.fillHeight: true
                headerItems: [
                    StatusPill {
                        text: CiaynController.routingStateText
                        kind: Theme.routingKind(CiaynController.routingState)
                    }
                ]

                Label {
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    color: Theme.textMuted
                    font.pixelSize: Theme.fontBody
                    text: CiaynController.busy ? CiaynController.operation
                        : !root.connected ? qsTr("Routing control needs PipeWire.")
                        : CiaynController.bypassed ? qsTr("CiAYN is running but bypassed: applications play directly to the output.")
                        : root.running ? qsTr("Applications without a fixed output are processed by CiAYN (%1 preset).").arg(CiaynController.runningPreset)
                        : qsTr("Routing is off. Enabling starts a temporary routing service until you stop it or log out.")
                }
                Label {
                    visible: root.running
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    color: Theme.textFaint
                    font.pixelSize: Theme.fontSmall
                    text: CiaynController.streams.length > 0
                          ? qsTr("Processing: %1").arg(CiaynController.streams.join(", "))
                          : qsTr("No application is playing through CiAYN right now.")
                }
                RowLayout {
                    spacing: Theme.s2
                    Layout.topMargin: Theme.s2
                    ActionButton {
                        objectName: "enableButton"
                        text: qsTr("Enable routing")
                        variant: "primary"
                        enabled: root.connected && !root.running && !CiaynController.busy
                        onClicked: CiaynController.enableRouting()
                    }
                    ActionButton {
                        objectName: "stopButton"
                        text: qsTr("Stop routing")
                        variant: "danger"
                        enabled: root.running && !CiaynController.busy
                        onClicked: CiaynController.disableRouting()
                    }
                    ActionButton {
                        objectName: "bypassButton"
                        text: CiaynController.bypassed ? qsTr("Resume processing") : qsTr("Bypass")
                        enabled: root.running && !CiaynController.busy
                        onClicked: CiaynController.setBypass(!CiaynController.bypassed)
                        ToolTip.visible: hovered
                        ToolTip.text: qsTr("Global bypass: WirePlumber routes applications around CiAYN while it keeps running.")
                    }
                }
                ValueRow {
                    label: qsTr("Global bypass")
                    value: !root.running ? qsTr("n/a (not running)") : CiaynController.bypassed ? qsTr("ON") : qsTr("off")
                    valueColor: CiaynController.bypassed ? Theme.warn : Theme.text
                }
            }

            // --------------------------------------------------------- output
            Card {
                title: qsTr("Output")
                subtitle: qsTr("Chosen in your system sound settings; CiAYN follows it and never changes it")
                Layout.fillWidth: true
                Layout.fillHeight: true

                Label {
                    text: CiaynController.currentOutput.description !== undefined
                          ? CiaynController.currentOutput.description : qsTr("No output detected")
                    color: Theme.text
                    font.pixelSize: Theme.fontTitle
                    font.weight: Font.DemiBold
                    elide: Text.ElideRight
                    Layout.fillWidth: true
                }
                Label {
                    visible: CiaynController.currentOutput.name !== undefined
                    text: CiaynController.currentOutput.name !== undefined ? CiaynController.currentOutput.name : ""
                    color: Theme.textFaint
                    font.family: Theme.monoFamily
                    font.pixelSize: Theme.fontSmall
                    elide: Text.ElideMiddle
                    Layout.fillWidth: true
                }
                ValueRow {
                    visible: root.running
                    label: qsTr("CiAYN currently outputs to")
                    value: CiaynController.routingOutputs.length > 0
                           ? CiaynController.routingOutputs.map(n => Theme.outputLabel(n)).join(", ")
                           : qsTr("not linked yet")
                }
                SectionHeader { text: qsTr("Playback devices (%1)").arg(CiaynController.outputs.length) }
                Repeater {
                    model: CiaynController.outputs
                    delegate: RowLayout {
                        id: outputRow
                        required property var modelData
                        Layout.fillWidth: true
                        Label {
                            text: (outputRow.modelData.isDefault ? "● " : "○ ") + outputRow.modelData.description
                            color: outputRow.modelData.isDefault ? Theme.text : Theme.textMuted
                            font.pixelSize: Theme.fontBody
                            elide: Text.ElideRight
                            Layout.fillWidth: true
                        }
                        Label {
                            text: "#" + outputRow.modelData.id
                            color: Theme.textFaint
                            font.family: Theme.monoFamily
                            font.pixelSize: Theme.fontSmall
                        }
                    }
                }
            }

            // --------------------------------------------------------- engine
            Card {
                title: qsTr("Audio engine")
                subtitle: root.running ? qsTr("Reported by the running CiAYN process")
                                       : qsTr("CiAYN is not running; figures for the next start")
                Layout.fillWidth: true
                Layout.fillHeight: true

                ValueRow {
                    label: qsTr("Sample rate")
                    value: CiaynController.sampleRate > 0 ? CiaynController.sampleRate + " Hz" : "—"
                    note: CiaynController.sampleRateSource === "ciayn-output-format" ? qsTr("negotiated")
                        : CiaynController.sampleRateSource === "graph-clock" ? qsTr("graph clock") : ""
                }
                ValueRow {
                    label: qsTr("Graph quantum")
                    value: CiaynController.graphQuantum > 0 ? CiaynController.graphQuantum + " frames" : "—"
                }
                ValueRow {
                    label: qsTr("DSP latency")
                    value: root.running && CiaynController.latencySamples >= 0
                           ? Theme.fmtLatency(CiaynController.latencySamples, CiaynController.sampleRate)
                           : root.info.latency_samples !== undefined
                             ? Theme.fmtLatency(root.info.latency_samples, root.info.sample_rate) : "—"
                    note: root.running && CiaynController.latencySamples >= 0 ? qsTr("reported")
                        : root.info.latency_samples !== undefined ? qsTr("expected") : ""
                }
                ValueRow {
                    label: qsTr("Graph buffering")
                    value: CiaynController.graphQuantum > 0 && root.running
                           ? Theme.fmtLatency(CiaynController.graphQuantum, CiaynController.sampleRate) : "—"
                    note: root.running ? qsTr("+1 cycle in the filter path") : ""
                }
                ValueRow {
                    label: qsTr("Preset")
                    value: EngineControl.connected ? EngineControl.presetText
                           : root.running ? CiaynController.runningPreset : qsTr("%1 (next start)").arg(CiaynController.selectedPreset)
                }

                SectionHeader { text: qsTr("Live control") }
                RowLayout {
                    Layout.fillWidth: true
                    ConnectionPill { objectName: "connectionPill" }
                    Item { Layout.fillWidth: true }
                    StatusPill {
                        visible: EngineControl.connected
                        text: EngineControl.engineStateText
                        kind: EngineControl.engineState === "processing" ? "ok"
                              : EngineControl.engineState === "engine_failed" ? "error"
                              : EngineControl.engineState === "reconfiguring" ? "info" : "warn"
                    }
                }
                ValueRow {
                    visible: EngineControl.connected
                    label: qsTr("Engine latency")
                    value: Theme.fmtLatency(EngineControl.latencySamples, EngineControl.sampleRate)
                    note: qsTr("live")
                }
                ValueRow {
                    visible: EngineControl.connected && EngineControl.status.reconfigure !== undefined
                             && EngineControl.status.reconfigure.last_ms !== undefined
                    label: qsTr("Last reconfiguration")
                    value: EngineControl.status.reconfigure !== undefined && EngineControl.status.reconfigure.last_ms !== undefined
                           ? Theme.fmt(EngineControl.status.reconfigure.last_ms, 1) + " ms" : "—"
                }
                Label {
                    visible: !EngineControl.connected
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    color: Theme.textFaint
                    font.pixelSize: Theme.fontSmall
                    text: EngineControl.connectionText
                }
            }
        }

        // ------------------------------------------------------------ presets
        Card {
            title: qsTr("Preset")
            subtitle: EngineControl.connected
                      ? qsTr("Loaded into the running engine without a restart (a confirmation is asked if it needs a short reconfiguration). Live changes are not saved.")
                      : qsTr("Presets are applied when CiAYN starts. Changing it while routing runs restarts routing after you confirm.")
            Layout.fillWidth: true

            RowLayout {
                Layout.fillWidth: true
                spacing: Theme.s3
                Repeater {
                    model: [
                        { name: "neutral", title: qsTr("Neutral"),
                          text: qsTr("Transparent: flat FIR, clarity, surround and reverb off; limiter at −1 dBFS.") },
                        { name: "demo", title: qsTr("Demo"),
                          text: qsTr("Moderate settings that activate all five effects.") }
                    ]
                    delegate: AbstractButton {
                        id: tile
                        required property var modelData
                        readonly property bool isRunning: root.running && CiaynController.runningPreset === modelData.name
                        readonly property bool isShown: CiaynController.displayedPreset === modelData.name
                        objectName: "preset_" + modelData.name
                        Layout.fillWidth: true
                        implicitHeight: tileCol.implicitHeight + 2 * Theme.s3
                        enabled: !CiaynController.busy
                        focusPolicy: Qt.StrongFocus
                        Accessible.name: qsTr("%1 preset").arg(modelData.title)
                        onClicked: CiaynController.requestPreset(modelData.name)
                        background: Rectangle {
                            radius: Theme.radius
                            color: tile.isShown ? Qt.rgba(Theme.accent.r, Theme.accent.g, Theme.accent.b, 0.10) : Theme.surfaceSunken
                            border.width: tile.visualFocus ? 2 : 1
                            border.color: tile.visualFocus ? Theme.text : tile.isShown ? Theme.accent : Theme.border
                        }
                        contentItem: ColumnLayout {
                            id: tileCol
                            spacing: 4
                            RowLayout {
                                Label {
                                    text: tile.modelData.title
                                    color: Theme.text
                                    font.pixelSize: Theme.fontValue
                                    font.weight: Font.DemiBold
                                    Layout.fillWidth: true
                                }
                                StatusPill {
                                    visible: tile.isRunning || (!root.running && tile.isShown)
                                             || CiaynController.pendingPreset === tile.modelData.name
                                    text: tile.isRunning ? (EngineControl.connected && EngineControl.presetModified
                                                            ? qsTr("running (modified)") : qsTr("running"))
                                        : CiaynController.pendingPreset === tile.modelData.name ? qsTr("confirm…")
                                        : qsTr("next start")
                                    kind: tile.isRunning ? "ok" : "info"
                                }
                            }
                            Label {
                                text: tile.modelData.text
                                color: Theme.textMuted
                                font.pixelSize: Theme.fontLabel
                                wrapMode: Text.WordWrap
                                Layout.fillWidth: true
                            }
                        }
                    }
                }
            }
        }

        // ------------------------------------------------------------ effects
        ColumnLayout {
            Layout.fillWidth: true
            spacing: Theme.s2
            SectionHeader {
                text: qsTr("Signal chain · %1 preset%2").arg(CiaynController.displayedPreset)
                      .arg(root.running ? "" : qsTr(" (not running)"))
            }
            Label {
                visible: CiaynController.presetInfoError.length > 0
                text: CiaynController.presetInfoError
                color: Theme.error
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
            }
            GridLayout {
                Layout.fillWidth: true
                columns: root.availableWidth > 1150 ? 5 : root.availableWidth > 720 ? 3 : 2
                columnSpacing: Theme.s3
                rowSpacing: Theme.s3

                Repeater {
                    model: [
                        { key: "equalizer", page: 1, title: qsTr("FIR Equalizer") },
                        { key: "clarity", page: 2, title: qsTr("CiAYN Clarity") },
                        { key: "surround", page: 3, title: qsTr("Differential Surround") },
                        { key: "reverb", page: 4, title: qsTr("Stereo Reverberation") },
                        { key: "limiter", page: 5, title: qsTr("Master Limiter") }
                    ]
                    delegate: AbstractButton {
                        id: effectCard
                        required property var modelData
                        required property int index
                        readonly property var e: root.fx ? root.fx[modelData.key] : undefined
                        objectName: "effectCard_" + modelData.key
                        Layout.fillWidth: true
                        implicitHeight: effectCol.implicitHeight + 2 * Theme.s3
                        focusPolicy: Qt.StrongFocus
                        Accessible.name: modelData.title
                        onClicked: root.navigate(modelData.page)
                        background: Rectangle {
                            radius: Theme.radius
                            color: effectCard.hovered ? Theme.surfaceRaised : Theme.surface
                            border.width: effectCard.visualFocus ? 2 : 1
                            border.color: effectCard.visualFocus ? Theme.text : Theme.border
                        }
                        contentItem: ColumnLayout {
                            id: effectCol
                            spacing: 6
                            Label {
                                text: (effectCard.index + 1) + " · " + effectCard.modelData.title
                                color: Theme.text
                                font.pixelSize: Theme.fontBody
                                font.weight: Font.DemiBold
                                elide: Text.ElideRight
                                Layout.fillWidth: true
                            }
                            StatusPill {
                                text: effectCard.e === undefined ? qsTr("unknown")
                                    : !root.running ? (effectCard.e.active ? qsTr("on at next start") : qsTr("off in preset"))
                                    : CiaynController.bypassed ? qsTr("bypassed")
                                    : effectCard.e.active ? qsTr("active") : qsTr("off in preset")
                                kind: effectCard.e === undefined ? "off"
                                    : root.running && CiaynController.bypassed ? "warn"
                                    : effectCard.e.active ? (root.running ? "ok" : "info") : "off"
                            }
                            Label {
                                text: root.summary(effectCard.modelData.key, effectCard.e)
                                color: Theme.textMuted
                                font.pixelSize: Theme.fontSmall
                                wrapMode: Text.WordWrap
                                Layout.fillWidth: true
                            }
                        }
                    }
                }
            }
        }

        // ------------------------------------------------------------ problems
        Card {
            visible: CiaynController.issues.length > 0
            title: qsTr("Routing problems")
            Layout.fillWidth: true
            Repeater {
                model: CiaynController.issues
                delegate: Label {
                    required property string modelData
                    text: "• " + modelData
                    color: Theme.warn
                    wrapMode: Text.WordWrap
                    Layout.fillWidth: true
                }
            }
            Label {
                visible: CiaynController.recovery.length > 0
                text: qsTr("“CiAYN Audio Enhancer” is selected as your default output. It is a filter, not a device, so audio is silent while it runs. Select your real output again in your sound settings, or run:")
                color: Theme.textMuted
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
            }
            TextArea {
                visible: CiaynController.recovery.length > 0
                readOnly: true
                selectByMouse: true
                text: CiaynController.recovery.join("\n")
                color: Theme.text
                font.family: Theme.monoFamily
                font.pixelSize: Theme.fontLabel
                Layout.fillWidth: true
                background: Rectangle { color: Theme.surfaceSunken; radius: 6 }
            }
        }

        // ------------------------------------------------------------ activity
        Card {
            title: qsTr("Recent activity")
            Layout.fillWidth: true
            Label {
                visible: CiaynController.activity.length === 0
                text: qsTr("No operations yet. The GUI never starts routing on its own.")
                color: Theme.textFaint
                font.pixelSize: Theme.fontBody
            }
            Repeater {
                model: CiaynController.activity
                delegate: RowLayout {
                    id: activityRow
                    required property var modelData
                    Layout.fillWidth: true
                    spacing: Theme.s3
                    Label {
                        text: activityRow.modelData.time
                        color: Theme.textFaint
                        font.family: Theme.monoFamily
                        font.pixelSize: Theme.fontSmall
                    }
                    Label {
                        text: activityRow.modelData.text
                        color: activityRow.modelData.error ? Theme.error : Theme.textMuted
                        font.pixelSize: Theme.fontBody
                        wrapMode: Text.WordWrap
                        Layout.fillWidth: true
                    }
                }
            }
        }
    }

    function summary(key, e) {
        if (e === undefined)
            return ""
        switch (key) {
        case "equalizer":
            return e.bands.length === 0 ? qsTr("Flat · %1 taps").arg(e.tap_count)
                                        : qsTr("%1 bands · %2 taps").arg(e.bands.length).arg(e.tap_count)
        case "clarity":
            return qsTr("Intensity %1").arg(Theme.fmt(e.intensity, 2))
        case "surround":
            return qsTr("Width %1 · depth %2").arg(Theme.fmt(e.width, 2)).arg(Theme.fmt(e.depth, 2))
        case "reverb":
            return qsTr("Wet %1 · decay %2 s").arg(Theme.fmt(e.wet, 2)).arg(Theme.fmt(e.decay_time_seconds, 1))
        case "limiter":
            return qsTr("Ceiling %1 dBFS · %2 ms lookahead").arg(Theme.fmt(e.ceiling_db, 1)).arg(Theme.fmt(e.lookahead_ms, 1))
        }
        return ""
    }
}
