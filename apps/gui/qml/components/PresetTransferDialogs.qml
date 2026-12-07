// SPDX-License-Identifier: GPL-3.0-or-later
pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs
import QtQuick.Layouts
import CiAYN.Gui

// Preset export / import / backup / restore (M18). File choice through
// QtQuick.Dialogs; every long operation runs on PresetManager's worker
// thread (progress in the Presets card), and its result arrives through
// PresetManager.jobFinished. Imports and restores are always previewed
// first; nothing is written before the user confirms.
Item {
    id: root

    // Shown by the Presets card.
    property string resultText
    property bool resultIsError: false
    property var resultDetails: []   // omissions, excluded files, warnings

    function report(r) {
        root.resultText = r.message || (r.ok ? "" : qsTr("Failed."))
        root.resultIsError = !r.ok
        const d = []
        for (const o of (r.omitted || []))
            d.push(qsTr("Not restored: %1 — %2").arg(o.name || o.id).arg(root.reasonText(o.reason, o.status)))
        for (const n of (r.notManaged || []))
            d.push(qsTr("Left as it is (unsafe file, not managed): %1").arg(n))
        for (const x of (r.excluded instanceof Array ? r.excluded : []))
            d.push(qsTr("Left out of the backup (unsafe): %1 — %2").arg(x.file).arg(x.reason))
        for (const w of (r.planWarnings || []))
            d.push(w)
        root.resultDetails = d
    }

    function reasonText(reason, status) {
        switch (reason) {
        case "excluded_at_backup": return qsTr("it was left out of the backup as unsafe (%1)").arg(status)
        case "conflict_kept_local": return qsTr("a different preset with the same id is kept")
        case "skipped_by_policy": return qsTr("its name is in use (skipped)")
        case "conflict_unrewritable": return qsTr("unreadable in the backup and its id is in use")
        default: return reason
        }
    }

    function actionText(action) {
        switch (action) {
        case "add": return qsTr("Will be added")
        case "add_readonly": return qsTr("Restored read-only (unreadable)")
        case "already_present": return qsTr("Already present")
        case "replace": return qsTr("Will be overwritten")
        case "keep_both": return qsTr("Added as a copy")
        case "remove": return qsTr("Will be removed")
        case "omitted": return qsTr("Omitted")
        default: return action
        }
    }

    function statusText(status) {
        switch (status) {
        case "ready": return qsTr("Ready")
        case "needs_migration": return qsTr("Needs migration")
        case "already_present": return qsTr("Already present")
        case "conflict": return qsTr("Name conflict")
        case "incompatible": return qsTr("Incompatible")
        case "corrupted": return qsTr("Corrupted")
        default: return status
        }
    }

    // The save dialogs cannot propose a file that does not exist yet; the
    // suffix is added when the user types a bare name.
    function startExport(row) {
        exportFile.row = row
        exportFile.open()
    }
    function startImport() { importFile.open() }
    function startBackup() { backupFile.open() }
    function startRestore() { restoreFile.open() }

    // The file dialogs' choices; also called directly by self-tests.
    function exportTo(row, file) {
        if (!PresetManager.exportPreset(row.id, file, true))
            root.report({ok: false, message: qsTr("Another preset operation is running.")})
    }
    function previewImportOf(file) {
        importDialog.file = file
        importDialog.plan = ({})
        importDialog.name = ""
        importDialog.skip = false
        PresetManager.previewImport(file, "", "rename")
    }
    function backupTo(file) { PresetManager.createBackup(file, true) }
    function previewRestoreOf(file) {
        restoreDialog.file = file
        restoreDialog.plan = ({})
        restoreDialog.confirmed = false
        restoreDialog.refresh()
    }

    // What each dialog's onAccepted does (also the self-tests' entry).
    function acceptFile(dialog, file) {
        switch (dialog) {
        case "presetExportFile": root.exportTo(exportFile.row, file); break
        case "presetImportFile": root.previewImportOf(file); break
        case "presetBackupFile": root.backupTo(file); break
        case "presetRestoreFile": root.previewRestoreOf(file); break
        }
    }

    FileDialog {
        id: exportFile
        objectName: "presetExportFile"
        property var row: ({})
        title: qsTr("Export “%1”").arg(row.title || "")
        fileMode: FileDialog.SaveFile
        defaultSuffix: "ciayn-preset.json"
        nameFilters: [qsTr("CiAYN preset (*.ciayn-preset.json *.json)")]
        onAccepted: root.acceptFile(objectName, selectedFile.toString())
    }
    FileDialog {
        id: importFile
        objectName: "presetImportFile"
        title: qsTr("Import a preset")
        fileMode: FileDialog.OpenFile
        nameFilters: [qsTr("CiAYN preset (*.ciayn-preset.json *.json)"), qsTr("All files (*)")]
        onAccepted: root.acceptFile(objectName, selectedFile.toString())
    }
    FileDialog {
        id: backupFile
        objectName: "presetBackupFile"
        title: qsTr("Back up all presets")
        fileMode: FileDialog.SaveFile
        defaultSuffix: "ciayn-backup"
        nameFilters: [qsTr("CiAYN preset backup (*.ciayn-backup)")]
        onAccepted: root.acceptFile(objectName, selectedFile.toString())
    }
    FileDialog {
        id: restoreFile
        objectName: "presetRestoreFile"
        title: qsTr("Restore presets from a backup")
        fileMode: FileDialog.OpenFile
        nameFilters: [qsTr("CiAYN preset backup (*.ciayn-backup)"), qsTr("All files (*)")]
        onAccepted: root.acceptFile(objectName, selectedFile.toString())
    }

    Connections {
        target: PresetManager
        function onJobFinished(kind, r) {
            if (kind === "previewImport") {
                if (!r.ok && !r.status) {
                    root.report(r)
                    return
                }
                importDialog.plan = r
                if (importDialog.name === "")
                    importDialog.name = r.finalName || r.name || ""
                if (!importDialog.opened)
                    importDialog.open()
            } else if (kind === "previewRestore") {
                restoreDialog.plan = r
                if (!restoreDialog.opened)
                    restoreDialog.open()
            } else if (kind === "import" || kind === "export" || kind === "backup" || kind === "restore"
                       || kind === "recover") {
                root.report(r)
            }
        }
    }

    component DialogFrame: Rectangle {
        color: Theme.surfaceRaised
        radius: Theme.radius
        border.color: Theme.borderStrong
    }
    component Heading: Label {
        color: Theme.text
        font.pixelSize: Theme.fontValue
        font.weight: Font.DemiBold
        padding: Theme.s5
        bottomPadding: 0
    }
    component Muted: Label {
        color: Theme.textMuted
        font.pixelSize: Theme.fontBody
        wrapMode: Text.WordWrap
        Layout.fillWidth: true
    }

    // ---------------------------------------------------------------- import
    Dialog {
        id: importDialog
        objectName: "presetImportDialog"

        property string file
        property var plan: ({})
        property string name
        property bool skip: false
        readonly property bool conflict: plan.nameConflict === true
        readonly property bool refused: plan.status === "incompatible" || plan.status === "corrupted"

        function repreview() {
            PresetManager.previewImport(file, conflict && !skip ? name : "", skip ? "skip" : "rename")
        }

        parent: Overlay.overlay
        anchors.centerIn: parent
        width: Math.min(560, (parent ? parent.width : 640) - 80)
        modal: true
        focus: true
        title: qsTr("Import “%1”").arg(plan.name || "")
        background: DialogFrame {}
        header: Heading { text: importDialog.title }
        contentItem: ColumnLayout {
            spacing: Theme.s3
            RowLayout {
                spacing: Theme.s2
                StatusPill {
                    objectName: "presetImportStatus"
                    text: root.statusText(importDialog.plan.status || "")
                    kind: importDialog.refused ? "error" : importDialog.conflict ? "warn" : "ok"
                }
                Muted {
                    text: (importDialog.plan.origin === "factory" ? qsTr("A copy of a factory preset")
                           : importDialog.plan.origin === "custom" ? qsTr("Exported custom preset") : qsTr("Preset file"))
                          + (importDialog.plan.exportedBy ? qsTr(" · CiAYN %1").arg(importDialog.plan.exportedBy) : "")
                }
            }
            Muted {
                objectName: "presetImportError"
                visible: text.length > 0
                text: importDialog.plan.error || ""
                color: Theme.error
            }
            Muted {
                objectName: "presetImportWarnings"
                visible: text.length > 0
                text: (importDialog.plan.warnings || []).join("\n")
                color: Theme.warn
            }
            Muted {
                visible: !importDialog.refused
                text: importDialog.plan.status === "already_present"
                      ? qsTr("This preset is already in your library with the same values. Nothing will be changed.")
                      : importDialog.plan.idConflict
                        ? qsTr("A different preset with the same id exists: this one is imported as a new preset.")
                        : importDialog.plan.migration
                          ? qsTr("Made by an older CiAYN: missing settings get their defaults.") : ""
            }
            Muted {
                objectName: "presetImportSummary"
                visible: !importDialog.refused && (importDialog.plan.summary || []).length > 0
                text: qsTr("Differs from Neutral in: %1").arg((importDialog.plan.summary || []).map(x => x.split(":")[0]).join(", "))
                font.pixelSize: Theme.fontLabel
            }
            RowLayout {
                visible: importDialog.conflict
                Layout.fillWidth: true
                Label { text: qsTr("Import as"); color: Theme.textMuted }
                TextField {
                    id: importName
                    objectName: "presetImportName"
                    enabled: !importDialog.skip
                    text: importDialog.name
                    Layout.fillWidth: true
                    onTextEdited: {
                        importDialog.name = text
                        renameTimer.restart()
                    }
                }
                Timer {
                    id: renameTimer
                    interval: 300
                    onTriggered: importDialog.repreview()
                }
            }
            CheckBox {
                objectName: "presetImportSkip"
                visible: importDialog.conflict
                text: qsTr("Skip: do not import a preset whose name is in use")
                checked: importDialog.skip
                onToggled: {
                    importDialog.skip = checked
                    importDialog.repreview()
                }
            }
        }
        footer: DialogButtonBox {
            background: Item {}
            padding: Theme.s4
            ActionButton {
                objectName: "presetImportCancel"
                text: qsTr("Cancel")
                DialogButtonBox.buttonRole: DialogButtonBox.RejectRole
            }
            ActionButton {
                objectName: "presetImportOk"
                text: importDialog.plan.status === "already_present" || importDialog.skip ? qsTr("Close") : qsTr("Import")
                variant: "primary"
                enabled: !PresetManager.busy && (importDialog.plan.importable === true
                                                 || importDialog.plan.status === "already_present" || importDialog.skip)
                onClicked: {
                    if (importDialog.plan.importable === true)
                        PresetManager.importPreset(importDialog.file, importDialog.conflict ? importDialog.name : "",
                                                   "rename", importDialog.plan.fingerprint)
                    importDialog.close()
                }
            }
        }
    }

    // ---------------------------------------------------------------- restore
    Dialog {
        id: restoreDialog
        objectName: "presetRestoreDialog"

        property string file
        property var plan: ({})
        property bool confirmed: false
        readonly property bool verified: plan.verified === true
        readonly property string mode: modeBox.currentValue || "merge"
        readonly property int removing: (plan.counts || {})["remove"] || 0
        readonly property int overwriting: (plan.counts || {})["replace"] || 0
        readonly property bool destructive: mode === "replace" || overwriting > 0

        function refresh() {
            confirmed = false
            PresetManager.previewRestore(file, mode, conflictBox.currentValue || "keep-local",
                                         startupBox.currentValue || "keep")
        }

        parent: Overlay.overlay
        anchors.centerIn: parent
        width: Math.min(680, (parent ? parent.width : 760) - 80)
        height: Math.min(640, (parent ? parent.height : 700) - 60)
        modal: true
        focus: true
        title: qsTr("Restore presets from a backup")
        background: DialogFrame {}
        header: Heading { text: restoreDialog.title }
        contentItem: ColumnLayout {
            spacing: Theme.s3
            Muted {
                objectName: "presetRestoreIntegrity"
                text: restoreDialog.verified
                      ? qsTr("Backup verified: all %1 checksums match (made %2).").arg(restoreDialog.plan.entries)
                        .arg(restoreDialog.plan.createdAt || "?")
                      : PresetManager.busy ? qsTr("Checking the backup…") : (restoreDialog.plan.message || "")
                color: restoreDialog.verified || PresetManager.busy ? Theme.textMuted : Theme.error
            }
            GridLayout {
                columns: 2
                enabled: restoreDialog.verified && !PresetManager.busy
                Label { text: qsTr("Mode"); color: Theme.textMuted }
                ComboBox {
                    id: modeBox
                    objectName: "presetRestoreMode"
                    textRole: "text"
                    valueRole: "value"
                    model: [{text: qsTr("Merge into my presets"), value: "merge"},
                            {text: qsTr("Replace my presets with the backup"), value: "replace"}]
                    Layout.fillWidth: true
                    onActivated: restoreDialog.refresh()
                }
                Label { text: qsTr("Same preset, different values"); color: Theme.textMuted; visible: conflictBox.visible }
                ComboBox {
                    id: conflictBox
                    objectName: "presetRestoreConflict"
                    visible: restoreDialog.mode === "merge"
                    textRole: "text"
                    valueRole: "value"
                    model: [{text: qsTr("Keep mine"), value: "keep-local"},
                            {text: qsTr("Keep both (restore as a copy)"), value: "keep-both"},
                            {text: qsTr("Use the backup (overwrite mine)"), value: "use-backup"}]
                    Layout.fillWidth: true
                    onActivated: restoreDialog.refresh()
                }
                Label { text: qsTr("Startup preset"); color: Theme.textMuted; visible: startupBox.visible }
                ComboBox {
                    id: startupBox
                    objectName: "presetRestoreStartup"
                    visible: restoreDialog.mode === "merge"
                    textRole: "text"
                    valueRole: "value"
                    model: [{text: qsTr("Keep my startup preset"), value: "keep"},
                            {text: qsTr("Use the backup's startup preset"), value: "backup"}]
                    Layout.fillWidth: true
                    onActivated: restoreDialog.refresh()
                }
            }
            ScrollView {
                visible: restoreDialog.verified
                Layout.fillWidth: true
                Layout.fillHeight: true
                clip: true
                ColumnLayout {
                    objectName: "presetRestoreItems"
                    width: restoreDialog.availableWidth
                    spacing: 2
                    Repeater {
                        model: restoreDialog.plan.items || []
                        delegate: RowLayout {
                            id: itemRow
                            required property var modelData
                            Layout.fillWidth: true
                            Label {
                                text: itemRow.modelData.name || itemRow.modelData.id.substring(0, 8) + "…"
                                color: Theme.text
                                elide: Text.ElideRight
                                Layout.fillWidth: true
                            }
                            Label {
                                text: root.actionText(itemRow.modelData.action)
                                      + (itemRow.modelData.finalName && itemRow.modelData.finalName !== itemRow.modelData.name
                                         ? " → “" + itemRow.modelData.finalName + "”" : "")
                                color: itemRow.modelData.action === "remove" || itemRow.modelData.action === "replace"
                                       ? Theme.warn : itemRow.modelData.action === "omitted" ? Theme.error : Theme.textMuted
                                font.pixelSize: Theme.fontLabel
                            }
                        }
                    }
                }
            }
            Muted {
                objectName: "presetRestoreOmissions"
                visible: restoreDialog.verified && text.length > 0
                color: Theme.warn
                text: {
                    const lines = []
                    for (const o of (restoreDialog.plan.omitted || []))
                        lines.push("• " + (o.name || o.id) + ": " + root.reasonText(o.reason, o.status))
                    for (const n of (restoreDialog.plan.notManaged || []))
                        lines.push("• " + qsTr("%1: unsafe local file, left as it is").arg(n))
                    return lines.length ? qsTr("Omissions — this restore will not be exact:") + "\n" + lines.join("\n") : ""
                }
            }
            Muted {
                objectName: "presetRestoreStartupText"
                visible: restoreDialog.verified
                text: qsTr("Startup preset: %1 → %2").arg(PresetManager.displayName(restoreDialog.plan.startupBefore || "neutral"))
                      .arg(restoreDialog.plan.startupAfter === restoreDialog.plan.startupBefore
                           ? qsTr("unchanged") : (restoreDialog.plan.startupAfter || "neutral"))
                      + ((restoreDialog.plan.planWarnings || []).length ? "\n" + restoreDialog.plan.planWarnings.join("\n") : "")
            }
            CheckBox {
                objectName: "presetRestoreConfirm"
                visible: restoreDialog.verified && restoreDialog.destructive
                checked: restoreDialog.confirmed
                text: (restoreDialog.removing > 0 ? qsTr("Remove %n preset(s) that are not in the backup", "", restoreDialog.removing) : "")
                      + (restoreDialog.removing > 0 && restoreDialog.overwriting > 0 ? qsTr(" and ") : "")
                      + (restoreDialog.overwriting > 0 ? qsTr("overwrite %n preset(s)", "", restoreDialog.overwriting) : "")
                      + (restoreDialog.removing + restoreDialog.overwriting === 0 ? qsTr("Replace my presets with the backup") : "")
                      + qsTr(". A safety copy of the current library is saved first.")
                onToggled: restoreDialog.confirmed = checked
            }
        }
        footer: DialogButtonBox {
            background: Item {}
            padding: Theme.s4
            ActionButton {
                objectName: "presetRestoreCancel"
                text: qsTr("Cancel")
                focus: true
                DialogButtonBox.buttonRole: DialogButtonBox.RejectRole
            }
            ActionButton {
                objectName: "presetRestoreOk"
                text: qsTr("Restore")
                variant: restoreDialog.destructive ? "danger" : "primary"
                enabled: restoreDialog.verified && !PresetManager.busy && (!restoreDialog.destructive || restoreDialog.confirmed)
                onClicked: {
                    PresetManager.restoreBackup(restoreDialog.file, restoreDialog.mode,
                                                conflictBox.currentValue || "keep-local",
                                                startupBox.currentValue || "keep", restoreDialog.plan.fingerprint)
                    restoreDialog.close()
                }
            }
        }
    }
}
