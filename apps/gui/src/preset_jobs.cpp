// SPDX-License-Identifier: GPL-3.0-or-later
#include "preset_jobs.h"

#include <QMetaObject>
#include <QPointer>

namespace ciayn::gui {

PresetJobs::PresetJobs(QObject* parent) : QObject(parent)
{
    thread_.setObjectName(QStringLiteral("ciayn-preset-jobs"));
    context_ = new QObject;
    context_->moveToThread(&thread_);
    connect(&thread_, &QThread::finished, context_, &QObject::deleteLater);
    thread_.start(QThread::LowPriority);
}

PresetJobs::~PresetJobs()
{
    // A running job finishes (a restore is never abandoned half-way), then
    // the thread ends.
    cancel_.store(true);
    thread_.quit();
    thread_.wait();
}

bool PresetJobs::start(const QString& kind, Work work)
{
    if (running_)
        return false;
    running_ = true;
    kind_ = kind;
    cancel_.store(false);
    QPointer<PresetJobs> self(this);
    QMetaObject::invokeMethod(
        context_,
        [self, this, kind, work = std::move(work)] {
            using Clock = std::chrono::steady_clock;
            auto last = Clock::now() - std::chrono::seconds(1);
            const presets::Progress report = [&](presets::Stage stage, std::size_t done, std::size_t total) {
                const auto now = Clock::now();
                if (now - last >= std::chrono::milliseconds(50) || done == total) {
                    last = now;
                    const QString s = QString::fromLatin1(presets::to_string(stage));
                    QMetaObject::invokeMethod(
                        this, [this, self, kind, s, done, total] {
                            if (self)
                                emit this->progress(kind, s, static_cast<qint64>(done), static_cast<qint64>(total));
                        },
                        Qt::QueuedConnection);
                }
                return !cancel_.load();
            };
            const QVariantMap result = work(report);
            QMetaObject::invokeMethod(
                this, [this, self, kind, result] {
                    if (!self)
                        return;
                    running_ = false;
                    emit finished(kind, result);
                },
                Qt::QueuedConnection);
        },
        Qt::QueuedConnection);
    return true;
}

} // namespace ciayn::gui
