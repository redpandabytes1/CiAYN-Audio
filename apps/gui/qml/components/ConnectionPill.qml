// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtQuick.Controls
import CiAYN.Gui

// Runtime control connection state (M16).
StatusPill {
    text: {
        switch (EngineControl.connection) {
        case EngineControl.Connected: return EngineControl.connected ? qsTr("Live control") : qsTr("Connecting…")
        case EngineControl.Connecting: return qsTr("Connecting…")
        case EngineControl.Disconnected: return qsTr("Engine disconnected")
        case EngineControl.Unsupported: return qsTr("Unsupported engine")
        default: return CiaynController.routingRunning ? qsTr("No live control") : qsTr("Engine not running")
        }
    }
    kind: EngineControl.connected ? "ok"
          : EngineControl.connection === EngineControl.Connecting ? "info"
          : EngineControl.connection === EngineControl.Disconnected
            || EngineControl.connection === EngineControl.Unsupported ? "warn" : "off"
    ToolTip.visible: hover.hovered
    ToolTip.text: EngineControl.connectionText
    HoverHandler { id: hover }
}
