// SPDX-License-Identifier: GPL-3.0-or-later
pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import CiAYN.Gui

// CiAYN Clarity: detector and enhancement bands from the real filters,
// configured boosts and the adaptive control.
ScrollView {
    id: root

    readonly property string title: qsTr("CiAYN Clarity")
    readonly property var info: CiaynController.presetInfo
    readonly property var c: info.effects ? info.effects.clarity : undefined
    function band(name) {
        if (!root.c)
            return undefined
        return root.c.bands.find(b => b.name === name)
    }
    readonly property var lowMid: band("low_mid")
    readonly property var presence: band("presence")
    readonly property var detail: band("detail")

    contentWidth: availableWidth
    padding: Theme.s6
    clip: true

    ColumnLayout {
        width: root.availableWidth
        spacing: Theme.s5

        EffectPageHeader {
            stage: qsTr("Stage 2 of 5")
            title: root.title
            activeInPreset: root.c !== undefined && root.c.active
            switchParam: "clarity.enabled"
            presetEnabled: root.c === undefined || root.c.enabled !== false
            summary: qsTr("Adaptive spectral clarity: presence and detail are lifted only when louder low-mid content masks them. It never attenuates any frequency.")
        }

        Card {
            title: qsTr("Bands")
            subtitle: qsTr("Edges of the band-pass filters at %1 Hz, computed from %2. Heights mark the largest boost at full masking.")
                      .arg(root.info.sample_rate !== undefined ? root.info.sample_rate : "—")
                      .arg(CiaynController.presetInfoLive ? qsTr("the values in effect") : qsTr("the preset's values"))
            Layout.fillWidth: true

            ResponsePlot {
                Layout.fillWidth: true
                implicitHeight: 220
                minDb: -1
                maxDb: Math.max(3, Math.ceil(root.presence ? root.presence.boost_db : 3))
                regions: [root.lowMid, root.presence, root.detail].filter(b => b !== undefined).map(b => ({
                    lo: b.lower_hz, hi: b.upper_hz,
                    label: b.name === "low_mid" ? qsTr("low-mid (detector)") : b.name,
                    color: b.name === "low_mid" ? Theme.info : Theme.accent }))
                markers: [root.presence, root.detail].filter(b => b !== undefined).map(b => ({
                    hz: b.centre_hz, db: b.max_effective_boost_db,
                    label: "≤ " + Theme.fmtSigned(b.max_effective_boost_db, 2) + " dB" }))
            }
        }

        GridLayout {
            Layout.fillWidth: true
            columns: root.availableWidth > 900 ? 2 : 1
            columnSpacing: Theme.s4
            rowSpacing: Theme.s4

            Card {
                title: qsTr("Enhancement")
                Layout.fillWidth: true
                Layout.fillHeight: true
                ParamControl {
                    paramId: "clarity.intensity"
                    label: qsTr("Intensity (0 = exact bypass)")
                    fallbackText: root.c ? Theme.fmt(root.c.intensity, 2) : "—"
                }
                ParamControl {
                    paramId: "clarity.presence_boost_db"
                    label: qsTr("Presence %1 – %2").arg(Theme.fmtHz(root.presence ? root.presence.lower_hz : undefined))
                                                  .arg(Theme.fmtHz(root.presence ? root.presence.upper_hz : undefined))
                    decimals: 1
                    note: root.presence ? qsTr("effective ≤ %1 dB").arg(Theme.fmt(root.presence.max_effective_boost_db, 2)) : ""
                    fallbackText: root.presence ? Theme.fmt(root.presence.boost_db, 1) + " dB" : "—"
                }
                ParamControl {
                    paramId: "clarity.detail_boost_db"
                    label: qsTr("Detail %1 – %2").arg(Theme.fmtHz(root.detail ? root.detail.lower_hz : undefined))
                                                .arg(Theme.fmtHz(root.detail ? root.detail.upper_hz : undefined))
                    decimals: 1
                    note: root.detail ? qsTr("effective ≤ %1 dB").arg(Theme.fmt(root.detail.max_effective_boost_db, 2)) : ""
                    fallbackText: root.detail ? Theme.fmt(root.detail.boost_db, 1) + " dB" : "—"
                }
                ValueRow { label: qsTr("Latency"); value: root.c ? root.c.latency_samples + " samples" : "—" }
            }

            Card {
                title: qsTr("Adaptive control")
                Layout.fillWidth: true
                Layout.fillHeight: true
                ParamControl {
                    paramId: "clarity.masking_sensitivity"
                    label: qsTr("Masking sensitivity")
                    note: root.c ? qsTr("threshold %1 dB").arg(Theme.fmtSigned(root.c.threshold_db, 1)) : ""
                    fallbackText: root.c ? Theme.fmt(root.c.masking_sensitivity, 2) : "—"
                }
                ParamControl {
                    paramId: "clarity.attack_ms"
                    label: qsTr("Attack")
                    decimals: 0
                    fallbackText: root.c ? Theme.fmt(root.c.attack_ms, 0) + " ms" : "—"
                }
                ParamControl {
                    paramId: "clarity.release_ms"
                    label: qsTr("Release")
                    decimals: 0
                    fallbackText: root.c ? Theme.fmt(root.c.release_ms, 0) + " ms" : "—"
                }
                Label {
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    color: Theme.textMuted
                    font.pixelSize: Theme.fontLabel
                    text: qsTr("A stereo-linked detector compares the low-mid energy with the presence and detail energy. "
                             + "When low-mid exceeds a band by more than the threshold, that band's control rises "
                             + "(attack) towards full boost over an 18 dB span; when the masking stops, it falls back "
                             + "(release). Both channels receive the same gains.")
                }
            }
        }

        ControlNote {}
    }
}
