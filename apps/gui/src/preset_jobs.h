// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// PresetJobs - runs long preset-library work off the GUI thread (M18 §6.1).
//
// Export, import, backup, verification, restore preview, restore and
// recovery read or hash up to 96 MiB and fsync many files: they run one at
// a time on a dedicated QThread, each with its own PresetStore (Qt-free
// library code). Progress is throttled to at most 20 signals a second and
// delivered queued to the GUI thread; the result map arrives once, queued.
// A cancel request is an atomic flag the library polls where it can still
// stop without changing anything. The engine (audio, DSP, RT) is a
// separate process and is not involved.

#include <QObject>
#include <QString>
#include <QThread>
#include <QVariantMap>

#include <atomic>
#include <chrono>
#include <functional>

#include <ciayn/presets/progress.hpp>

namespace ciayn::gui {

class PresetJobs final : public QObject {
    Q_OBJECT

public:
    // The work: runs on the worker thread; `progress` reports and returns
    // false once a cancel was requested.
    using Work = std::function<QVariantMap(const presets::Progress& progress)>;

    explicit PresetJobs(QObject* parent = nullptr);
    ~PresetJobs() override;

    // False if a job is already running.
    bool start(const QString& kind, Work work);
    void cancel() noexcept { cancel_.store(true); }
    [[nodiscard]] bool running() const noexcept { return running_; }
    [[nodiscard]] QString kind() const { return kind_; }

signals:
    void progress(const QString& kind, const QString& stage, qint64 done, qint64 total);
    void finished(const QString& kind, const QVariantMap& result);

private:
    QThread thread_;
    QObject* context_{nullptr};   // lives on thread_
    std::atomic<bool> cancel_{false};
    bool running_{false};          // GUI thread only
    QString kind_;
};

} // namespace ciayn::gui
