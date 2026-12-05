#pragma once

// Self-tests of the live controls (Milestone 16), run by ciayn-audio-gui:
//
// --self-test-controls       Against ciayn-control-sim (CTest): every
//                            control of every effect page is set through
//                            keyboard input on the real UI, each change waits
//                            for the engine's "Applied" and is verified
//                            independently with ciayn-ctl; EQ bands are added
//                            and removed, the reconfiguration dialog is
//                            cancelled and then accepted, a preset is loaded
//                            live, and the disconnect banner must appear when
//                            the engine stops ($CIAYN_TEST_SIM_PID).
// --self-test-live-controls  Against the real engine on a ciayn-test-* sink:
//                            a scripted sequence of live changes through the
//                            UI, each held while tests/gui/live_gui_controls.py
//                            measures the audio. Prints "[live-controls]"
//                            markers with the engine values.

#include <QObject>
#include <QStringList>

namespace ciayn::gui {

class CiaynController;
class EngineControl;

int runControlsSelfTest(QObject* root, CiaynController& controller, EngineControl& engine,
                        const QStringList& warnings);
int runLiveControlsSelfTest(QObject* root, CiaynController& controller, EngineControl& engine,
                            const QStringList& warnings);

} // namespace ciayn::gui
