// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtQuick.Controls
import CiAYN.Gui

// The state of a parameter change (M16): only what the engine reported.
Label {
    id: root

    property string ui: "idle"
    property string message
    property bool stale: false

    readonly property string kind: stale ? "off"
        : ui === "applied" ? "ok"
        : ui === "rejected" || ui === "invalid" ? "error"
        : ui === "pending" || ui === "sending" || ui === "queued" || ui === "waiting" ? "info"
        : ui === "staged" ? "accent"
        : ui === "idle" ? "off" : "warn"

    visible: stale || (ui !== "idle" && message.length > 0)
    text: stale ? qsTr("Stale: not connected") : message
    color: Theme.stateColor(kind)
    font.pixelSize: Theme.fontSmall
    wrapMode: Text.WordWrap
    Accessible.role: Accessible.StaticText
    Accessible.name: text
}
