// SPDX-License-Identifier: GPL-3.0-or-later
pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import CiAYN.Gui

// Presets card (M17): factory presets (read-only) and the user's saved
// presets, with Load, Set as startup, Duplicate, Rename, Delete, Save as and
// Update; M18: Export per preset, Import, Back up and Restore (previewed,
// run in the background with progress). The active row and "modified" come from the engine's identity
// (get_status), never from the selection; the startup marker from the
// preset store (startup.json). Every change goes through PresetManager /
// EngineControl, whose messages are shown verbatim.
Card {
    id: root

    readonly property bool running: CiaynController.routingRunning
    readonly property bool live: EngineControl.connected
    readonly property string source: EngineControl.presetSource
    readonly property var activeRow: source === "custom" ? PresetManager.preset(EngineControl.presetId) : ({})
    property string message
    property bool messageIsError: false

    function report(r, okText) {
        root.message = r.ok ? okText : r.message
        root.messageIsError = !r.ok
    }

    function isActive(row) {
        if (!root.live)
            return root.running && row.kind === "factory" && CiaynController.runningPreset === row.id
        return row.kind === "factory" ? root.source === "factory" && EngineControl.preset === row.id
                                      : root.source === "custom" && EngineControl.presetId === row.id
    }

    function doLoad(row) {
        if (row.kind === "factory") {
            CiaynController.requestPreset(row.id)
        } else if (root.live) {
            const r = EngineControl.loadCustom(row.id)
            if (!r.ok)
                root.report(r, "")
        } else {
            CiaynController.requestPreset("custom:" + row.id)
        }
    }

    // Loading replaces the running values: ask first when they are unsaved.
    function load(row) {
        if (root.live && EngineControl.presetModified) {
            discardDialog.row = row
            discardDialog.open()
            return
        }
        root.doLoad(row)
    }

    title: qsTr("Presets")
    subtitle: root.live
              ? qsTr("Loaded into the running engine without a restart (a confirmation is asked if it needs a short reconfiguration). Changes are kept until you save them.")
              : root.running ? qsTr("Live control is not available: loading a preset restarts routing after you confirm.")
              : qsTr("Routing is off. The startup preset is used when routing starts.")
    Layout.fillWidth: true

    // ---- state of the running configuration and of the last start
    Label {
        objectName: "presetActiveText"
        visible: root.live
        text: root.source === "unsaved"
              ? qsTr("Running: %1 — not saved; use “Save as…” to keep it.").arg(EngineControl.presetText)
              : qsTr("Running: %1").arg(EngineControl.presetText)
        color: root.source === "unsaved" ? Theme.warn : Theme.text
        font.pixelSize: Theme.fontBody
        wrapMode: Text.WordWrap
        Layout.fillWidth: true
    }
    Label {
        objectName: "presetStartupError"
        visible: root.live && (EngineControl.startupReport.error || "").length > 0
        text: qsTr("At start-up (preset “%1”): %2 — started with Neutral.")
              .arg(EngineControl.startupReport.requested || "")
              .arg(EngineControl.startupReport.error || "")
        color: Theme.warn
        font.pixelSize: Theme.fontLabel
        wrapMode: Text.WordWrap
        Layout.fillWidth: true
    }
    Label {
        visible: PresetManager.error.length > 0
        text: qsTr("Preset directory: %1").arg(PresetManager.error)
        color: Theme.error
        font.pixelSize: Theme.fontLabel
        wrapMode: Text.WordWrap
        Layout.fillWidth: true
    }

    // ---- rows
    Repeater {
        model: PresetManager.presets
        delegate: Rectangle {
            id: row
            required property var modelData
            readonly property bool active: root.isActive(modelData)
            readonly property bool custom: modelData.kind === "custom"
            readonly property bool usable: modelData.loadable === true
            objectName: "presetRow_" + modelData.id
            Layout.fillWidth: true
            implicitHeight: rowCol.implicitHeight + 2 * Theme.s3
            radius: Theme.radius
            color: row.active ? Qt.rgba(Theme.accent.r, Theme.accent.g, Theme.accent.b, 0.10) : Theme.surfaceSunken
            border.width: 1
            border.color: row.active ? Theme.accent : Theme.border

            ColumnLayout {
                id: rowCol
                anchors.fill: parent
                anchors.margins: Theme.s3
                spacing: 4
                RowLayout {
                    spacing: Theme.s2
                    Label {
                        text: row.modelData.title
                        color: row.usable ? Theme.text : Theme.textMuted
                        font.pixelSize: Theme.fontValue
                        font.weight: Font.DemiBold
                        elide: Text.ElideRight
                        Layout.fillWidth: true
                    }
                    StatusPill {
                        visible: !row.custom
                        text: qsTr("factory · read-only")
                        kind: "off"
                    }
                    StatusPill {
                        visible: row.custom && row.modelData.status !== "ok"
                        text: row.modelData.status
                        kind: row.modelData.status === "upgraded" ? "info" : "error"
                    }
                    StatusPill {
                        objectName: "presetActive_" + row.modelData.id
                        visible: row.active
                        text: root.live && EngineControl.presetModified ? qsTr("active (modified)") : qsTr("active")
                        kind: "ok"
                    }
                    StatusPill {
                        objectName: "presetStartupMark_" + row.modelData.id
                        visible: row.modelData.startup === true
                        text: qsTr("startup")
                        kind: "info"
                    }
                }
                Label {
                    text: row.modelData.description || ""
                    visible: text.length > 0
                    color: row.usable ? Theme.textMuted : Theme.error
                    font.pixelSize: Theme.fontLabel
                    wrapMode: Text.WordWrap
                    Layout.fillWidth: true
                }
                Label {
                    visible: (row.modelData.warnings || []).length > 0
                    text: (row.modelData.warnings || []).join("; ")
                    color: Theme.warn
                    font.pixelSize: Theme.fontLabel
                    wrapMode: Text.WordWrap
                    Layout.fillWidth: true
                }
                Flow {
                    Layout.fillWidth: true
                    spacing: Theme.s2
                    ActionButton {
                        objectName: "presetLoad_" + row.modelData.id
                        text: row.active && !(root.live && EngineControl.presetModified) ? qsTr("Loaded")
                              : row.active ? qsTr("Reload") : qsTr("Load")
                        variant: "primary"
                        enabled: row.usable && root.running && !CiaynController.busy
                                 && (!row.active || (root.live && EngineControl.presetModified))
                                 && (row.custom ? (root.live ? EngineControl.presetsSupported : true) : true)
                        ToolTip.visible: hovered && !root.running
                        ToolTip.text: qsTr("Start routing to load a preset")
                        onClicked: root.load(row.modelData)
                    }
                    ActionButton {
                        objectName: "presetStartup_" + row.modelData.id
                        text: qsTr("Set as startup")
                        enabled: row.usable && row.modelData.startup !== true && PresetManager.available && !PresetManager.busy
                        onClicked: root.report(PresetManager.setStartup(row.custom ? "custom:" + row.modelData.id
                                                                                   : row.modelData.id),
                                               qsTr("“%1” is now the startup preset.").arg(row.modelData.title))
                    }
                    ActionButton {
                        objectName: "presetDuplicate_" + row.modelData.id
                        text: qsTr("Duplicate…")
                        enabled: row.usable && PresetManager.available && !PresetManager.busy
                        onClicked: nameDialog.openFor("duplicate", row.modelData)
                    }
                    ActionButton {
                        objectName: "presetRename_" + row.modelData.id
                        visible: row.custom
                        text: qsTr("Rename…")
                        enabled: row.usable && !PresetManager.busy
                        onClicked: nameDialog.openFor("rename", row.modelData)
                    }
                    ActionButton {
                        objectName: "presetExport_" + row.modelData.id
                        text: qsTr("Export…")
                        enabled: row.usable && PresetManager.available && !PresetManager.busy
                        onClicked: transfer.startExport(row.modelData)
                    }
                    ActionButton {
                        objectName: "presetDelete_" + row.modelData.id
                        visible: row.custom
                        text: qsTr("Delete…")
                        variant: "danger"
                        enabled: !PresetManager.busy
                        onClicked: deleteDialog.openFor(row.modelData)
                    }
                }
            }
        }
    }

    // ---- save / update
    RowLayout {
        Layout.fillWidth: true
        spacing: Theme.s2
        ActionButton {
            objectName: "presetSaveAs"
            text: qsTr("Save as…")
            enabled: root.live && EngineControl.settled && EngineControl.presetsSupported && PresetManager.available
                     && !PresetManager.busy
            onClicked: nameDialog.openFor("save", ({}))
        }
        ActionButton {
            objectName: "presetUpdate"
            text: root.source === "custom" ? qsTr("Update “%1”").arg(EngineControl.preset) : qsTr("Update")
            enabled: root.live && root.source === "custom" && EngineControl.presetModified && EngineControl.settled
                     && !PresetManager.busy
            onClicked: updateDialog.open()
        }
        Item { Layout.fillWidth: true }
        ActionButton {
            objectName: "presetImport"
            text: qsTr("Import…")
            enabled: PresetManager.available && !PresetManager.busy
            onClicked: transfer.startImport()
        }
        ActionButton {
            objectName: "presetBackup"
            text: qsTr("Back up…")
            enabled: PresetManager.available && !PresetManager.busy
            onClicked: transfer.startBackup()
        }
        ActionButton {
            objectName: "presetRestore"
            text: qsTr("Restore…")
            enabled: PresetManager.available && !PresetManager.busy
            onClicked: transfer.startRestore()
        }
    }
    // Background preset job (M18): stage, progress, Cancel.
    RowLayout {
        objectName: "presetJobStrip"
        visible: PresetManager.busy
        Layout.fillWidth: true
        spacing: Theme.s2
        Label {
            objectName: "presetJobText"
            text: PresetManager.progressText
            color: Theme.textMuted
            font.pixelSize: Theme.fontLabel
        }
        ProgressBar {
            objectName: "presetJobBar"
            Layout.fillWidth: true
            from: 0
            to: 1
            indeterminate: PresetManager.progress < 0
            value: Math.max(0, PresetManager.progress)
        }
        ActionButton {
            objectName: "presetJobCancel"
            text: PresetManager.canCancel ? qsTr("Cancel") : qsTr("Finishing…")
            enabled: PresetManager.canCancel
            onClicked: PresetManager.cancelJob()
        }
    }
    Label {
        objectName: "presetTransferResult"
        visible: transfer.resultText.length > 0
        text: transfer.resultText
        color: transfer.resultIsError ? Theme.error : Theme.textMuted
        font.pixelSize: Theme.fontLabel
        wrapMode: Text.WordWrap
        Layout.fillWidth: true
    }
    Label {
        objectName: "presetTransferDetails"
        visible: transfer.resultDetails.length > 0
        text: transfer.resultDetails.map(x => "• " + x).join("\n")
        color: Theme.warn
        font.pixelSize: Theme.fontLabel
        wrapMode: Text.WordWrap
        Layout.fillWidth: true
    }
    PresetTransferDialogs {
        id: transfer
        objectName: "presetTransfer"
    }
    Label {
        objectName: "presetMessage"
        visible: root.message.length > 0
        text: root.message
        color: root.messageIsError ? Theme.error : Theme.textMuted
        font.pixelSize: Theme.fontLabel
        wrapMode: Text.WordWrap
        Layout.fillWidth: true
    }

    // ================================================================ dialogs

    component DialogFrame: Rectangle {
        color: Theme.surfaceRaised
        radius: Theme.radius
        border.color: Theme.borderStrong
    }

    // Save as / Rename / Duplicate: one name dialog.
    Dialog {
        id: nameDialog
        objectName: "presetNameDialog"

        property string mode: "save"
        property var row: ({})
        readonly property string problem: PresetManager.validateName(nameField.text,
                                                                     mode === "rename" ? (row.id || "") : "")
        property string error

        function openFor(m, r) {
            mode = m
            row = r
            error = ""
            nameField.text = m === "rename" ? r.title : m === "duplicate" ? qsTr("%1 copy").arg(r.title) : ""
            descField.text = ""
            open()
            nameField.forceActiveFocus()
        }

        function submit() {
            if (problem.length > 0)
                return
            let r
            if (mode === "save")
                r = EngineControl.saveAs(nameField.text, descField.text)
            else if (mode === "rename")
                r = EngineControl.renamePreset(row.id, row.revision, nameField.text)
            else
                r = PresetManager.duplicatePreset(row.id, nameField.text)
            if (!r.ok) {
                error = r.message
                return
            }
            root.report(r, mode === "save" ? qsTr("Saved “%1”.").arg(r.name)
                         : mode === "rename" ? qsTr("Renamed to “%1”.").arg(r.name)
                         : qsTr("Duplicated as “%1”.").arg(r.name))
            close()
        }

        parent: Overlay.overlay
        anchors.centerIn: parent
        width: Math.min(480, (parent ? parent.width : 600) - 80)
        modal: true
        focus: true
        title: mode === "save" ? qsTr("Save the current sound as a preset")
             : mode === "rename" ? qsTr("Rename “%1”").arg(row.title || "")
             : qsTr("Duplicate “%1”").arg(row.title || "")
        background: DialogFrame {}
        header: Label {
            text: nameDialog.title
            color: Theme.text
            font.pixelSize: Theme.fontValue
            font.weight: Font.DemiBold
            padding: Theme.s5
            bottomPadding: 0
        }
        contentItem: ColumnLayout {
            spacing: Theme.s2
            Label { text: qsTr("Name"); color: Theme.textMuted; font.pixelSize: Theme.fontLabel }
            TextField {
                id: nameField
                objectName: "presetNameField"
                Layout.fillWidth: true
                maximumLength: 64
                color: Theme.text
                onAccepted: nameDialog.submit()
            }
            Label {
                text: qsTr("Description (optional)")
                visible: nameDialog.mode === "save"
                color: Theme.textMuted
                font.pixelSize: Theme.fontLabel
            }
            TextField {
                id: descField
                objectName: "presetDescriptionField"
                visible: nameDialog.mode === "save"
                Layout.fillWidth: true
                color: Theme.text
            }
            Label {
                objectName: "presetNameProblem"
                text: nameField.text.length > 0 ? nameDialog.problem : ""
                visible: text.length > 0
                color: Theme.warn
                font.pixelSize: Theme.fontLabel
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
            }
            Label {
                objectName: "presetNameError"
                text: nameDialog.error
                visible: text.length > 0
                color: Theme.error
                font.pixelSize: Theme.fontLabel
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
            }
        }
        footer: DialogButtonBox {
            background: Item {}
            padding: Theme.s4
            ActionButton {
                objectName: "presetNameCancel"
                text: qsTr("Cancel")
                DialogButtonBox.buttonRole: DialogButtonBox.RejectRole
            }
            ActionButton {
                objectName: "presetNameOk"
                text: nameDialog.mode === "save" ? qsTr("Save") : nameDialog.mode === "rename" ? qsTr("Rename")
                                                                                               : qsTr("Duplicate")
                variant: "primary"
                enabled: nameDialog.problem.length === 0
                onClicked: nameDialog.submit()
            }
        }
    }

    // Delete: the three cases of deleting the active and/or startup preset.
    Dialog {
        id: deleteDialog
        objectName: "presetDeleteDialog"

        property var row: ({})
        readonly property bool isActive: root.live && root.source === "custom" && EngineControl.presetId === (row.id || "")
        readonly property bool isStartup: row.startup === true
        property var replacements: []
        property string error

        function openFor(r) {
            row = r
            error = ""
            replacements = PresetManager.startupReplacements(r.id)
            replacementBox.currentIndex = 0
            open()
        }

        parent: Overlay.overlay
        anchors.centerIn: parent
        width: Math.min(520, (parent ? parent.width : 600) - 80)
        modal: true
        focus: true
        title: qsTr("Delete “%1”?").arg(row.title || "")
        background: DialogFrame {}
        header: Label {
            text: deleteDialog.title
            color: Theme.text
            font.pixelSize: Theme.fontValue
            font.weight: Font.DemiBold
            padding: Theme.s5
            bottomPadding: 0
        }
        contentItem: ColumnLayout {
            spacing: Theme.s3
            Label {
                objectName: "presetDeleteText"
                text: (deleteDialog.isActive
                       ? qsTr("“%1” is in use. The current sound is kept as an unsaved configuration; nothing is restarted.").arg(deleteDialog.row.title || "") + "\n\n"
                       : "")
                      + (deleteDialog.isStartup
                         ? qsTr("“%1” is the startup preset. At the next start CiAYN will use:").arg(deleteDialog.row.title || "")
                         : qsTr("The preset file is removed. This cannot be undone."))
                color: Theme.textMuted
                wrapMode: Text.WordWrap
                font.pixelSize: Theme.fontBody
                Layout.fillWidth: true
            }
            ComboBox {
                id: replacementBox
                objectName: "presetReplacement"
                visible: deleteDialog.isStartup
                Layout.fillWidth: true
                model: deleteDialog.replacements
                textRole: "title"
                valueRole: "selection"
            }
            Label {
                objectName: "presetDeleteError"
                text: deleteDialog.error
                visible: text.length > 0
                color: Theme.error
                font.pixelSize: Theme.fontLabel
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
            }
        }
        footer: DialogButtonBox {
            background: Item {}
            padding: Theme.s4
            ActionButton {
                objectName: "presetDeleteCancel"
                text: qsTr("Cancel")
                focus: true
                DialogButtonBox.buttonRole: DialogButtonBox.RejectRole
            }
            ActionButton {
                objectName: "presetDeleteOk"
                text: qsTr("Delete")
                variant: "danger"
                onClicked: {
                    const r = EngineControl.deletePreset(deleteDialog.row.id, deleteDialog.row.revision || 0,
                                                         deleteDialog.isStartup ? replacementBox.currentValue : "")
                    if (!r.ok) {
                        deleteDialog.error = r.message
                        return
                    }
                    root.report(r, EngineControl.notice)
                    deleteDialog.close()
                }
            }
        }
    }

    // Update: overwrite the active preset with the current values.
    Dialog {
        id: updateDialog
        objectName: "presetUpdateDialog"

        parent: Overlay.overlay
        anchors.centerIn: parent
        width: Math.min(480, (parent ? parent.width : 600) - 80)
        modal: true
        focus: true
        title: qsTr("Update “%1”?").arg(EngineControl.preset)
        background: DialogFrame {}
        header: Label {
            text: updateDialog.title
            color: Theme.text
            font.pixelSize: Theme.fontValue
            font.weight: Font.DemiBold
            padding: Theme.s5
            bottomPadding: 0
        }
        contentItem: Label {
            text: qsTr("The saved values of “%1” (last saved %2) are replaced with the current sound.")
                  .arg(EngineControl.preset).arg(root.activeRow.modified || "—")
            color: Theme.textMuted
            wrapMode: Text.WordWrap
            font.pixelSize: Theme.fontBody
        }
        footer: DialogButtonBox {
            background: Item {}
            padding: Theme.s4
            ActionButton {
                objectName: "presetUpdateCancel"
                text: qsTr("Cancel")
                DialogButtonBox.buttonRole: DialogButtonBox.RejectRole
            }
            ActionButton {
                objectName: "presetUpdateOk"
                text: qsTr("Update")
                variant: "primary"
                onClicked: {
                    root.report(EngineControl.updateActive(), qsTr("Updated “%1”.").arg(EngineControl.preset))
                    updateDialog.close()
                }
            }
        }
    }

    // Loading another preset while the running values are unsaved.
    Dialog {
        id: discardDialog
        objectName: "presetDiscardDialog"

        property var row: ({})

        parent: Overlay.overlay
        anchors.centerIn: parent
        width: Math.min(480, (parent ? parent.width : 600) - 80)
        modal: true
        focus: true
        title: qsTr("Discard unsaved changes?")
        background: DialogFrame {}
        header: Label {
            text: discardDialog.title
            color: Theme.text
            font.pixelSize: Theme.fontValue
            font.weight: Font.DemiBold
            padding: Theme.s5
            bottomPadding: 0
        }
        contentItem: Label {
            text: qsTr("The running sound (%1) has changes that are not saved. Loading “%2” replaces them.")
                  .arg(EngineControl.presetText).arg(discardDialog.row.title || "")
            color: Theme.textMuted
            wrapMode: Text.WordWrap
            font.pixelSize: Theme.fontBody
        }
        footer: DialogButtonBox {
            background: Item {}
            padding: Theme.s4
            ActionButton {
                objectName: "presetDiscardCancel"
                text: qsTr("Keep editing")
                DialogButtonBox.buttonRole: DialogButtonBox.RejectRole
            }
            ActionButton {
                objectName: "presetDiscardOk"
                text: qsTr("Discard and load")
                variant: "danger"
                onClicked: {
                    discardDialog.close()
                    root.doLoad(discardDialog.row)
                }
            }
        }
    }
}
