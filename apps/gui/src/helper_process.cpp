// SPDX-License-Identifier: GPL-3.0-or-later
#include "helper_process.h"

namespace ciayn::gui {

QString HelperResult::describeFailure(const QString& what) const
{
    switch (outcome) {
    case Outcome::FailedToStart:
    case Outcome::Crashed:
    case Outcome::TimedOut:
        return what + QStringLiteral(": ") + errorText;
    case Outcome::Finished:
        break;
    }
    if (exitCode == 0)
        return {};
    QString detail = QString::fromUtf8(standardError).trimmed();
    if (detail.isEmpty())
        detail = QString::fromUtf8(standardOutput).trimmed();
    if (detail.size() > 400)
        detail = detail.left(400) + QStringLiteral("…");
    return what + QStringLiteral(" failed (exit code %1)").arg(exitCode)
           + (detail.isEmpty() ? QString() : QStringLiteral(": ") + detail);
}

HelperProcess::HelperProcess(QObject* parent)
    : QObject(parent)
{
    timer_.setSingleShot(true);
    connect(&timer_, &QTimer::timeout, this, &HelperProcess::onTimeout);
}

HelperProcess::~HelperProcess()
{
    if (process_ != nullptr) {
        // Application shutdown only: do not leave an orphaned helper behind.
        process_->disconnect(this);
        process_->kill();
        process_->waitForFinished(500);
        delete process_;
        process_ = nullptr;
    }
}

bool HelperProcess::start(const QString& program, const QStringList& arguments, int timeoutMs)
{
    if (process_ != nullptr)
        return false;
    ++starts_;
    timedOut_ = false;
    program_ = program;
    process_ = new QProcess(this);
    process_->setProgram(program);
    process_->setArguments(arguments);
    process_->setProcessChannelMode(QProcess::SeparateChannels);
    connect(process_, &QProcess::finished, this, &HelperProcess::onFinished);
    connect(process_, &QProcess::errorOccurred, this, &HelperProcess::onError);
    timer_.start(timeoutMs);
    process_->start(QIODevice::ReadOnly);
    return true;
}

void HelperProcess::onFinished(int exitCode, QProcess::ExitStatus status)
{
    if (process_ == nullptr)
        return;
    HelperResult r;
    r.exitCode = exitCode;
    r.standardOutput = process_->readAllStandardOutput();
    r.standardError = process_->readAllStandardError();
    if (timedOut_) {
        r.outcome = HelperResult::Outcome::TimedOut;
        r.errorText = QStringLiteral("no answer within the time limit; the helper was stopped");
    } else if (status == QProcess::CrashExit) {
        r.outcome = HelperResult::Outcome::Crashed;
        r.errorText = QStringLiteral("the helper process crashed");
    }
    complete(std::move(r));
}

void HelperProcess::onError(QProcess::ProcessError error)
{
    if (process_ == nullptr || error != QProcess::FailedToStart)
        return;   // crashes and timeouts are completed in onFinished()
    HelperResult r;
    r.outcome = HelperResult::Outcome::FailedToStart;
    r.exitCode = -1;
    r.errorText = QStringLiteral("cannot run %1 (%2)").arg(program_, process_->errorString());
    complete(std::move(r));
}

void HelperProcess::onTimeout()
{
    if (process_ == nullptr)
        return;
    timedOut_ = true;
    process_->kill();   // finished() follows asynchronously
}

void HelperProcess::complete(HelperResult result)
{
    timer_.stop();
    QProcess* done = process_;
    process_ = nullptr;
    done->disconnect(this);
    done->deleteLater();
    emit finished(result);
}

} // namespace ciayn::gui
