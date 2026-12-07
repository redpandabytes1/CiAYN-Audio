// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import CiAYN.Gui

// Title block of an effect page with the effect's state in the shown preset.
// v1.1: the effect's on/off switch (`switchParam`, e.g. "limiter.enabled")
// sits in the title row. It shows the engine's value (the requested one
// while a change is in flight) and is editable only with a live engine;
// without one it shows the preset's value. The engine's actual state
// (turning on / off) comes from get_status.stages.
ColumnLayout {
    id: root

    property string stage
    property string title
    property string summary
    property bool activeInPreset: false
    // Pill text when the effect is inactive (%1 = preset); default: exact bypass.
    property string inactiveText: ""
    // v1.1 effect switch.
    property string switchParam: ""
    // The preset's switch value (preset-info "enabled"), shown while not live.
    property bool presetEnabled: true
    // Extra warning pill while the effect is switched off (empty: none).
    property string offWarning: ""

    readonly property var sw: EngineControl.revision >= 0 && switchParam.length > 0
                              ? EngineControl.param(switchParam) : ({})
    readonly property bool switchKnown: sw.id !== undefined
    readonly property bool switchLive: EngineControl.connected && switchKnown
    readonly property bool switchedOn: switchLive ? sw.value === true : presetEnabled
    readonly property string stageKey: switchParam.length > 0 ? switchParam.split(".")[0] : ""
    readonly property var stageStatus: EngineControl.connected && EngineControl.status.stages !== undefined
                                       && stageKey.length > 0 ? EngineControl.status.stages[stageKey] : undefined
    readonly property string engineStageState: stageStatus !== undefined ? stageStatus.state : ""

    readonly property string presetName: EngineControl.connected && EngineControl.presetText.length > 0
                                         ? EngineControl.presetText : PresetManager.displayName(CiaynController.displayedPreset)
    readonly property bool running: CiaynController.routingRunning

    Layout.fillWidth: true
    spacing: Theme.s2

    Label {
        text: root.stage
        color: Theme.accent
        font.pixelSize: Theme.fontSmall
        font.weight: Font.DemiBold
        font.capitalization: Font.AllUppercase
        font.letterSpacing: 1.2
    }
    RowLayout {
        Layout.fillWidth: true
        spacing: Theme.s3
        Label {
            text: root.title
            color: Theme.text
            font.pixelSize: Theme.fontDisplay
            font.weight: Font.DemiBold
            Layout.fillWidth: true
            elide: Text.ElideRight
        }
        Switch {
            id: effectSwitch
            objectName: "effectSwitch"
            visible: root.switchParam.length > 0
            checked: root.switchedOn
            enabled: root.switchLive && root.sw.enabled === true
            padding: 0
            Accessible.name: qsTr("%1 on").arg(root.title)
            ToolTip.visible: hoverSw.hovered
            ToolTip.text: root.switchLive ? qsTr("Switch the effect on or off (live, click-free)")
                                          : qsTr("Start routing to switch the effect live")
            HoverHandler { id: hoverSw }
            onToggled: EngineControl.setValue(root.switchParam, checked, false)
        }
        Label {
            objectName: "stageState"
            visible: root.engineStageState === "turning_on" || root.engineStageState === "turning_off"
            text: root.engineStageState === "turning_on" ? qsTr("Turning on…") : qsTr("Turning off…")
            color: Theme.info
            font.pixelSize: Theme.fontSmall
        }
        StatusPill {
            objectName: "offWarningPill"
            visible: root.offWarning.length > 0 && !root.switchedOn
            text: root.offWarning
            kind: "warn"
        }
        StatusPill {
            text: !root.switchedOn ? (root.switchLive ? qsTr("Off (switched off)") : qsTr("Switched off in %1").arg(root.presetName))
                : root.activeInPreset ? qsTr("Active in %1").arg(root.presetName)
                : root.inactiveText.length > 0 ? root.inactiveText.arg(root.presetName)
                : qsTr("Off in %1 (exact bypass)").arg(root.presetName)
            kind: root.switchedOn && root.activeInPreset ? "ok" : "off"
        }
        StatusPill {
            text: root.running ? (CiaynController.bypassed ? qsTr("Routing bypassed") : qsTr("Running"))
                               : qsTr("Not running: next start")
            kind: root.running ? (CiaynController.bypassed ? "warn" : "accent") : "off"
        }
        ConnectionPill {
            visible: root.running
        }
    }
    ParamStateMarker {
        objectName: "switchMarker"
        Layout.fillWidth: true
        ui: root.switchKnown ? root.sw.ui : "idle"
        message: root.switchKnown ? root.sw.message : ""
    }
    Label {
        text: root.summary
        color: Theme.textMuted
        font.pixelSize: Theme.fontBody
        wrapMode: Text.WordWrap
        Layout.fillWidth: true
    }
}
