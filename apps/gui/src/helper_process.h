// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Asynchronous runner for one helper subprocess at a time (Milestone 14).
//
// - The program and its arguments are passed separately to QProcess: no
//   shell, no string interpolation.
// - start() never blocks; the result arrives through finished().
// - At most one process per HelperProcess: start() refuses while busy, which
//   is how the controller prevents overlapping status requests.
// - Every failure is reported: failed to start (e.g. missing helper),
//   crashed, timed out, or a non-zero exit code with its stderr.

#include <QByteArray>
#include <QObject>
#include <QProcess>
#include <QString>
#include <QStringList>
#include <QTimer>

namespace ciayn::gui {

struct HelperResult {
    enum class Outcome { Finished, FailedToStart, Crashed, TimedOut };

    Outcome outcome{Outcome::Finished};
    int exitCode{0};
    QByteArray standardOutput;
    QByteArray standardError;
    QString errorText;   // human-readable description for non-Finished outcomes

    bool ok() const noexcept { return outcome == Outcome::Finished && exitCode == 0; }
    // A readable message for any failure (empty when ok()).
    QString describeFailure(const QString& what) const;
};

class HelperProcess final : public QObject {
    Q_OBJECT

public:
    explicit HelperProcess(QObject* parent = nullptr);
    ~HelperProcess() override;

    HelperProcess(const HelperProcess&) = delete;
    HelperProcess& operator=(const HelperProcess&) = delete;

    bool isRunning() const noexcept { return process_ != nullptr; }

    // Starts program with arguments; returns false (and starts nothing) if
    // a process is still running.
    bool start(const QString& program, const QStringList& arguments, int timeoutMs);

    // Number of processes started so far (used by tests).
    int startCount() const noexcept { return starts_; }

signals:
    void finished(const ciayn::gui::HelperResult& result);

private:
    void onFinished(int exitCode, QProcess::ExitStatus status);
    void onError(QProcess::ProcessError error);
    void onTimeout();
    void complete(HelperResult result);

    QProcess* process_{nullptr};
    QTimer timer_;
    QString program_;
    bool timedOut_{false};
    int starts_{0};
};

} // namespace ciayn::gui
