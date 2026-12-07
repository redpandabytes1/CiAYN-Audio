// SPDX-License-Identifier: GPL-3.0-or-later
pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import CiAYN.Gui

ApplicationWindow {
    id: window

    property int currentPage: 0
    // Runtime control (M16): an engine was connected and is gone (its socket
    // may have disappeared with it). "No control socket at all" is explained
    // on the pages instead.
    readonly property bool engineLost: CiaynController.routingRunning && !EngineControl.connected
                                       && (EngineControl.available || EngineControl.instanceId.length > 0)
    readonly property int pageCount: 6
    readonly property var effects: CiaynController.presetInfo.effects

    title: qsTr("CiAYN Audio")
    width: 1240
    height: 820
    minimumWidth: 980
    minimumHeight: 640
    visible: true
    color: Theme.background

    onCurrentPageChanged: AppSettings.currentPage = currentPage

    Component.onCompleted: {
        const g = AppSettings.windowGeometry
        if (g.width > 0 && g.height > 0) {
            x = g.x
            y = g.y
            width = Math.max(minimumWidth, g.width)
            height = Math.max(minimumHeight, g.height)
        }
        currentPage = Math.max(0, Math.min(pageCount - 1, AppSettings.currentPage))
        if (AppSettings.windowMaximized)
            showMaximized()
    }

    // Closing the window leaves routing as it is (only "Stop routing" stops it).
    onClosing: {
        AppSettings.windowMaximized = window.visibility === Window.Maximized
        if (window.visibility === Window.Windowed)
            AppSettings.windowGeometry = Qt.rect(window.x, window.y, window.width, window.height)
        AppSettings.sync()
    }

    Shortcut { sequence: "Ctrl+1"; onActivated: window.currentPage = 0 }
    Shortcut { sequence: "Ctrl+2"; onActivated: window.currentPage = 1 }
    Shortcut { sequence: "Ctrl+3"; onActivated: window.currentPage = 2 }
    Shortcut { sequence: "Ctrl+4"; onActivated: window.currentPage = 3 }
    Shortcut { sequence: "Ctrl+5"; onActivated: window.currentPage = 4 }
    Shortcut { sequence: "Ctrl+6"; onActivated: window.currentPage = 5 }
    Shortcut { sequences: [StandardKey.Refresh]; onActivated: CiaynController.refresh() }

    function effectKind(key) {
        if (!window.effects || !window.effects[key])
            return ""
        return window.effects[key].active ? "ok" : "off"
    }

    Connections {
        target: CiaynController
        function onPresetConfirmationRequested(preset) {
            presetDialog.preset = preset
            presetDialog.open()
        }
    }

    // Reconfiguration (parameter or preset) through runtime control (M16).
    Connections {
        target: EngineControl
        function onConfirmationRequested(details) {
            reconfigureDialog.details = details
            reconfigureDialog.open()
        }
    }

    RowLayout {
        anchors.fill: parent
        spacing: 0

        // ------------------------------------------------------------ sidebar
        Rectangle {
            Layout.fillHeight: true
            Layout.preferredWidth: 236
            color: Theme.sidebar

            Rectangle {
                anchors.right: parent.right
                width: 1
                height: parent.height
                color: Theme.border
            }

            ColumnLayout {
                anchors.fill: parent
                anchors.margins: Theme.s4
                spacing: Theme.s2

                RowLayout {
                    spacing: Theme.s3
                    Layout.bottomMargin: Theme.s4
                    Rectangle {
                        Layout.preferredWidth: 34
                        Layout.preferredHeight: 34
                        radius: 8
                        color: Theme.surfaceRaised
                        border.color: Theme.border
                        Label {
                            anchors.centerIn: parent
                            text: "∿"
                            color: Theme.accent
                            font.pixelSize: 20
                        }
                    }
                    ColumnLayout {
                        spacing: 0
                        Label {
                            text: "CiAYN Audio"
                            color: Theme.text
                            font.pixelSize: Theme.fontValue
                            font.weight: Font.DemiBold
                        }
                        Label {
                            text: qsTr("version %1").arg(CiaynController.version)
                            color: Theme.textFaint
                            font.pixelSize: Theme.fontSmall
                        }
                    }
                }

                SectionHeader { text: qsTr("Overview") }

                ButtonGroup { id: navGroup }

                NavButton {
                    objectName: "nav0"
                    text: qsTr("Dashboard")
                    glyph: "◎"
                    shortcutHint: "Ctrl+1"
                    stateKind: CiaynController.routingState === CiaynController.RoutingActive ? "ok"
                             : CiaynController.routingState === CiaynController.RoutingBypassed ? "warn"
                             : CiaynController.routingState === CiaynController.RoutingFailed
                               || CiaynController.routingState === CiaynController.RoutingGuardLost ? "error" : ""
                    checked: window.currentPage === 0
                    ButtonGroup.group: navGroup
                    Layout.fillWidth: true
                    onClicked: window.currentPage = 0
                }

                SectionHeader { text: qsTr("Signal chain") }

                Repeater {
                    model: [
                        { title: qsTr("FIR Equalizer"), glyph: "≋", key: "equalizer" },
                        { title: qsTr("CiAYN Clarity"), glyph: "✧", key: "clarity" },
                        { title: qsTr("Differential Surround"), glyph: "◐", key: "surround" },
                        { title: qsTr("Stereo Reverberation"), glyph: "≈", key: "reverb" },
                        { title: qsTr("Master Limiter"), glyph: "⊓", key: "limiter" }
                    ]
                    delegate: NavButton {
                        required property var modelData
                        required property int index
                        objectName: "nav" + (index + 1)
                        text: modelData.title
                        glyph: modelData.glyph
                        shortcutHint: "Ctrl+" + (index + 2)
                        stateKind: window.effectKind(modelData.key)
                        checked: window.currentPage === index + 1
                        ButtonGroup.group: navGroup
                        Layout.fillWidth: true
                        onClicked: window.currentPage = index + 1
                    }
                }

                Item { Layout.fillHeight: true }

                // Routing state at a glance.
                Rectangle {
                    Layout.fillWidth: true
                    implicitHeight: glance.implicitHeight + 2 * Theme.s3
                    radius: Theme.radius
                    color: Theme.surface
                    border.color: Theme.border
                    ColumnLayout {
                        id: glance
                        anchors.fill: parent
                        anchors.margins: Theme.s3
                        spacing: 6
                        RowLayout {
                            Label {
                                text: qsTr("Routing")
                                color: Theme.textMuted
                                font.pixelSize: Theme.fontSmall
                                Layout.fillWidth: true
                            }
                            StatusPill {
                                text: CiaynController.routingStateText
                                kind: Theme.routingKind(CiaynController.routingState)
                            }
                        }
                        Label {
                            text: Theme.routedOutputText().length > 0
                                  ? "→ " + Theme.routedOutputText() : qsTr("No output detected")
                            color: Theme.textMuted
                            font.pixelSize: Theme.fontSmall
                            elide: Text.ElideRight
                            Layout.fillWidth: true
                        }
                    }
                }

                // Display preferences (stored with QSettings).
                SectionHeader { text: qsTr("Display") }
                RowLayout {
                    spacing: 6
                    Label {
                        text: qsTr("Latency")
                        color: Theme.textMuted
                        font.pixelSize: Theme.fontSmall
                        Layout.fillWidth: true
                    }
                    Repeater {
                        model: [{ v: "ms", t: "ms" }, { v: "samples", t: qsTr("samples") }]
                        delegate: ActionButton {
                            required property var modelData
                            text: modelData.t
                            implicitHeight: 26
                            leftPadding: 8
                            rightPadding: 8
                            variant: AppSettings.latencyUnit === modelData.v ? "primary" : "neutral"
                            onClicked: AppSettings.latencyUnit = modelData.v
                        }
                    }
                }
                RowLayout {
                    spacing: 6
                    Label {
                        text: qsTr("Accent")
                        color: Theme.textMuted
                        font.pixelSize: Theme.fontSmall
                        Layout.fillWidth: true
                    }
                    Repeater {
                        model: [{ v: "teal", c: "#2fc8b4" }, { v: "amber", c: "#f2a93b" }, { v: "violet", c: "#a48bf5" }]
                        delegate: AbstractButton {
                            id: swatch
                            required property var modelData
                            implicitWidth: 22
                            implicitHeight: 22
                            focusPolicy: Qt.StrongFocus
                            Accessible.name: qsTr("Accent %1").arg(modelData.v)
                            onClicked: AppSettings.accent = modelData.v
                            background: Rectangle {
                                radius: 11
                                color: swatch.modelData.c
                                border.width: AppSettings.accent === swatch.modelData.v || swatch.visualFocus ? 2 : 0
                                border.color: Theme.text
                            }
                        }
                    }
                }
                RowLayout {
                    Label {
                        text: qsTr("Compact spacing")
                        color: Theme.textMuted
                        font.pixelSize: Theme.fontSmall
                        Layout.fillWidth: true
                    }
                    ActionButton {
                        text: AppSettings.compact ? qsTr("On") : qsTr("Off")
                        implicitHeight: 26
                        leftPadding: 10
                        rightPadding: 10
                        variant: AppSettings.compact ? "primary" : "neutral"
                        onClicked: AppSettings.compact = !AppSettings.compact
                    }
                }
            }
        }

        // ------------------------------------------------------------ content
        ColumnLayout {
            Layout.fillWidth: true
            Layout.fillHeight: true
            spacing: 0

            // Global notices: PipeWire / helper problems and the last error.
            ColumnLayout {
                Layout.fillWidth: true
                Layout.margins: Theme.s4
                Layout.bottomMargin: 0
                spacing: Theme.s2
                visible: notices.count > 0 || CiaynController.lastError.length > 0 || window.engineLost
                         || EngineControl.notice.length > 0

                Repeater {
                    id: notices
                    model: {
                        const n = []
                        if (!CiaynController.helperAvailable)
                            n.push(qsTr("The routing helper is missing (%1). Routing status and control are unavailable.").arg(CiaynController.helperPath))
                        else if (CiaynController.pipewireState === CiaynController.PipeWireUnavailable)
                            n.push(qsTr("PipeWire is not available: %1. Start PipeWire (systemctl --user start pipewire wireplumber); this window updates automatically.").arg(CiaynController.pipewireError))
                        if (CiaynController.routingState === CiaynController.RoutingFailed)
                            n.push(qsTr("CiAYN routing failed — audio is muted, never played unprocessed (%1). Use Retry, or Stop routing to play unprocessed.").arg(CiaynController.failureText))
                        else if (CiaynController.routingState === CiaynController.RoutingGuardLost)
                            n.push(qsTr("The CiAYN gate guard is no longer active (the audio session manager was restarted outside CiAYN) — audio is muted. Use Retry, or Stop routing to play unprocessed."))
                        return n
                    }
                    delegate: Rectangle {
                        id: notice
                        required property string modelData
                        Layout.fillWidth: true
                        implicitHeight: noticeText.implicitHeight + 2 * Theme.s3
                        radius: Theme.radius
                        color: Qt.rgba(Theme.error.r, Theme.error.g, Theme.error.b, 0.10)
                        border.color: Qt.rgba(Theme.error.r, Theme.error.g, Theme.error.b, 0.5)
                        Label {
                            id: noticeText
                            anchors.fill: parent
                            anchors.margins: Theme.s3
                            text: notice.modelData
                            color: Theme.text
                            wrapMode: Text.WordWrap
                            font.pixelSize: Theme.fontBody
                        }
                    }
                }

                Rectangle {
                    Layout.fillWidth: true
                    visible: CiaynController.lastError.length > 0
                    implicitHeight: errorRow.implicitHeight + 2 * Theme.s3
                    radius: Theme.radius
                    color: Qt.rgba(Theme.warn.r, Theme.warn.g, Theme.warn.b, 0.08)
                    border.color: Qt.rgba(Theme.warn.r, Theme.warn.g, Theme.warn.b, 0.45)
                    RowLayout {
                        id: errorRow
                        anchors.fill: parent
                        anchors.margins: Theme.s3
                        spacing: Theme.s3
                        Label {
                            text: "⚠  " + CiaynController.lastError
                            color: Theme.text
                            wrapMode: Text.WordWrap
                            font.pixelSize: Theme.fontBody
                            Layout.fillWidth: true
                        }
                        ActionButton {
                            text: qsTr("Dismiss")
                            implicitHeight: 28
                            onClicked: CiaynController.clearError()
                        }
                    }
                }

                // Runtime control (M16): lost connection and results.
                Rectangle {
                    objectName: "engineBanner"
                    Layout.fillWidth: true
                    visible: window.engineLost
                    implicitHeight: bannerText.implicitHeight + 2 * Theme.s3
                    radius: Theme.radius
                    color: Qt.rgba(Theme.warn.r, Theme.warn.g, Theme.warn.b, 0.08)
                    border.color: Qt.rgba(Theme.warn.r, Theme.warn.g, Theme.warn.b, 0.45)
                    Label {
                        id: bannerText
                        anchors.fill: parent
                        anchors.margins: Theme.s3
                        text: "⚠  " + qsTr("Not connected to the audio engine: %1. Controls are disabled and show the last known values; they update automatically after reconnecting.").arg(EngineControl.connectionText)
                        color: Theme.text
                        wrapMode: Text.WordWrap
                        font.pixelSize: Theme.fontBody
                    }
                }
                Rectangle {
                    objectName: "engineNotice"
                    Layout.fillWidth: true
                    visible: EngineControl.notice.length > 0
                    readonly property color tone: EngineControl.noticeIsError ? Theme.error : Theme.info
                    implicitHeight: noticeRow.implicitHeight + 2 * Theme.s3
                    radius: Theme.radius
                    color: Qt.rgba(tone.r, tone.g, tone.b, 0.08)
                    border.color: Qt.rgba(tone.r, tone.g, tone.b, 0.45)
                    RowLayout {
                        id: noticeRow
                        anchors.fill: parent
                        anchors.margins: Theme.s3
                        spacing: Theme.s3
                        Label {
                            text: EngineControl.notice
                            color: Theme.text
                            wrapMode: Text.WordWrap
                            font.pixelSize: Theme.fontBody
                            Layout.fillWidth: true
                        }
                        ActionButton {
                            text: qsTr("Dismiss")
                            implicitHeight: 28
                            onClicked: EngineControl.clearNotice()
                        }
                    }
                }
            }

            StackLayout {
                id: pages
                Layout.fillWidth: true
                Layout.fillHeight: true
                currentIndex: window.currentPage

                DashboardPage {
                    objectName: "page0"
                    onNavigate: (page) => window.currentPage = page
                }
                EqualizerPage { objectName: "page1" }
                ClarityPage { objectName: "page2" }
                SurroundPage { objectName: "page3" }
                ReverbPage { objectName: "page4" }
                LimiterPage { objectName: "page5" }
            }
        }
    }

    Connections {
        target: CiaynController
        function onStartConfirmationRequested() { startDialog.open() }
        function onGuardInstallRequested() { guardDialog.open() }
    }

    // First start (M19): what turning routing on does, confirmed once.
    Dialog {
        id: startDialog
        objectName: "startDialog"

        anchors.centerIn: Overlay.overlay
        width: Math.min(560, window.width - 80)
        modal: true
        focus: true
        title: qsTr("Turn on CiAYN routing?")
        onAccepted: CiaynController.confirmStart()

        background: Rectangle {
            color: Theme.surfaceRaised
            radius: Theme.radius
            border.color: Theme.borderStrong
        }
        header: Label {
            text: startDialog.title
            color: Theme.text
            font.pixelSize: Theme.fontValue
            font.weight: Font.DemiBold
            padding: Theme.s5
            bottomPadding: 0
        }
        contentItem: Label {
            text: qsTr("Applications will play through CiAYN. To make sure nothing is ever played around it "
                     + "unprocessed, turning it on:\n\n"
                     + "•  mutes applications for a moment and restarts the audio session manager "
                     + "(WirePlumber) once — Bluetooth audio devices may reconnect;\n"
                     + "•  keeps applications muted whenever CiAYN is not ready or fails, until you retry or "
                     + "stop routing;\n"
                     + "•  holds applications that are set to play to another specific output silent while "
                     + "it is on (they are listed here).\n\n"
                     + "Your default output is not changed. Stop routing at any time to play unprocessed.")
            color: Theme.textMuted
            wrapMode: Text.WordWrap
            font.pixelSize: Theme.fontBody
        }
        footer: DialogButtonBox {
            background: Item {}
            padding: Theme.s4
            ActionButton {
                text: qsTr("Cancel")
                DialogButtonBox.buttonRole: DialogButtonBox.RejectRole
            }
            ActionButton {
                objectName: "startDialogAccept"
                text: qsTr("Turn on")
                variant: "primary"
                DialogButtonBox.buttonRole: DialogButtonBox.AcceptRole
            }
        }
    }

    // The WirePlumber gate guard is missing (M19): installed only on request.
    Dialog {
        id: guardDialog
        objectName: "guardDialog"

        anchors.centerIn: Overlay.overlay
        width: Math.min(560, window.width - 80)
        modal: true
        focus: true
        title: qsTr("Install the CiAYN gate guard?")
        onAccepted: CiaynController.installGuard()

        background: Rectangle {
            color: Theme.surfaceRaised
            radius: Theme.radius
            border.color: Theme.borderStrong
        }
        header: Label {
            text: guardDialog.title
            color: Theme.text
            font.pixelSize: Theme.fontValue
            font.weight: Font.DemiBold
            padding: Theme.s5
            bottomPadding: 0
        }
        contentItem: Label {
            text: qsTr("CiAYN routing needs its gate guard: a small WirePlumber script that keeps applications "
                     + "from being linked around CiAYN while it is on. Two files are added to your user "
                     + "configuration (~/.local/share/wireplumber/scripts/ciayn/gate-guard.lua and "
                     + "~/.config/wireplumber/wireplumber.conf.d/90-ciayn-gate-guard.conf); no system files "
                     + "are changed. While CiAYN routing is off the guard does nothing. "
                     + "`ciayn-routing guard uninstall` removes it.")
            color: Theme.textMuted
            wrapMode: Text.WordWrap
            font.pixelSize: Theme.fontBody
        }
        footer: DialogButtonBox {
            background: Item {}
            padding: Theme.s4
            ActionButton {
                text: qsTr("Cancel")
                DialogButtonBox.buttonRole: DialogButtonBox.RejectRole
            }
            ActionButton {
                objectName: "guardDialogAccept"
                text: qsTr("Install and continue")
                variant: "primary"
                DialogButtonBox.buttonRole: DialogButtonBox.AcceptRole
            }
        }
    }

    // Preset switch while routing runs: explicit confirmation (restart).
    Dialog {
        id: presetDialog

        property string preset

        anchors.centerIn: Overlay.overlay
        width: Math.min(520, window.width - 80)
        modal: true
        focus: true
        readonly property string presetName: PresetManager.displayName(preset)
        title: qsTr("Switch to the %1 preset?").arg(presetName)
        onAccepted: CiaynController.confirmPresetChange()
        onRejected: CiaynController.cancelPresetChange()

        background: Rectangle {
            color: Theme.surfaceRaised
            radius: Theme.radius
            border.color: Theme.borderStrong
        }
        header: Label {
            text: presetDialog.title
            color: Theme.text
            font.pixelSize: Theme.fontValue
            font.weight: Font.DemiBold
            padding: Theme.s5
            bottomPadding: 0
        }
        contentItem: Label {
            text: qsTr("Live runtime control is not available, so switching restarts the CiAYN engine "
                     + "with the %1 preset.\n\nDuring the restart (about 1–2 seconds) applications are "
                     + "muted; they are never played unprocessed. Your default output is not changed. "
                     + "A routing bypass, if set, is cleared by the restart.").arg(presetDialog.presetName)
            color: Theme.textMuted
            wrapMode: Text.WordWrap
            font.pixelSize: Theme.fontBody
        }
        footer: DialogButtonBox {
            background: Item {}
            padding: Theme.s4
            ActionButton {
                text: qsTr("Cancel")
                DialogButtonBox.buttonRole: DialogButtonBox.RejectRole
            }
            ActionButton {
                text: qsTr("Restart with %1").arg(presetDialog.presetName)
                variant: "primary"
                DialogButtonBox.buttonRole: DialogButtonBox.AcceptRole
            }
        }
    }

    // A change that needs a short reconfiguration of the running engine.
    Dialog {
        id: reconfigureDialog
        objectName: "reconfigureDialog"

        property var details: ({})
        readonly property bool isPreset: details.kind === "preset"

        function valueText(v, unit) {
            if (v === undefined || v === null)
                return "—"
            return (typeof v === "number" ? String(Math.round(v * 1000) / 1000) : JSON.stringify(v))
                   + (unit && unit.length > 0 ? " " + unit : "")
        }

        anchors.centerIn: Overlay.overlay
        width: Math.min(560, window.width - 80)
        modal: true
        focus: true
        title: isPreset ? qsTr("Load the %1 preset?").arg(details.preset)
                        : qsTr("Apply %1?").arg(details.param)
        onAccepted: EngineControl.confirm()
        onRejected: EngineControl.cancelConfirmation()

        background: Rectangle {
            color: Theme.surfaceRaised
            radius: Theme.radius
            border.color: Theme.borderStrong
        }
        header: Label {
            text: reconfigureDialog.title
            color: Theme.text
            font.pixelSize: Theme.fontValue
            font.weight: Font.DemiBold
            padding: Theme.s5
            bottomPadding: 0
        }
        contentItem: Label {
            text: (reconfigureDialog.isPreset
                   ? qsTr("The %1 preset changes parameters that need a short reconfiguration: %2.")
                         .arg(reconfigureDialog.details.preset)
                         .arg((reconfigureDialog.details.params || []).join(", "))
                   : qsTr("%1: %2 → %3.").arg(reconfigureDialog.details.param)
                         .arg(reconfigureDialog.valueText(reconfigureDialog.details.from, reconfigureDialog.details.unit))
                         .arg(reconfigureDialog.valueText(reconfigureDialog.details.to, reconfigureDialog.details.unit)))
                  + "\n\n"
                  + qsTr("Applying this briefly interrupts audio: the effect chain is rebuilt in the same process "
                       + "(typically one audio cycle of silence, plus the new processing delay). The engine is not "
                       + "restarted and routing is unchanged. The processing delay (latency) may change; the new "
                       + "value is reported when it has been applied.")
            color: Theme.textMuted
            wrapMode: Text.WordWrap
            font.pixelSize: Theme.fontBody
        }
        footer: DialogButtonBox {
            background: Item {}
            padding: Theme.s4
            ActionButton {
                objectName: "reconfigureCancel"
                text: qsTr("Cancel")
                DialogButtonBox.buttonRole: DialogButtonBox.RejectRole
            }
            ActionButton {
                objectName: "reconfigureApply"
                text: qsTr("Apply")
                variant: "primary"
                DialogButtonBox.buttonRole: DialogButtonBox.AcceptRole
            }
        }
    }
}
