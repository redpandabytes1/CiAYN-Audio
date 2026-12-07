// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Newline-delimited JSON framing for the runtime control protocol
// (Milestone 16). Pure and unit-tested: bytes in, complete lines out.

#include <QByteArray>

namespace ciayn::gui {

class LineFramer {
public:
    // Longest accepted line (the engine's responses are far smaller).
    static constexpr qsizetype maxLine = qsizetype{1} << 20;

    // Appends received bytes. Returns false if the line being assembled
    // exceeds maxLine (a protocol error: the caller drops the connection).
    bool append(const QByteArray& data);

    // Takes the next complete line (without the '\n'). False if none.
    bool takeLine(QByteArray& line);

    void clear() { buffer_.clear(); }
    [[nodiscard]] qsizetype buffered() const noexcept { return buffer_.size(); }

private:
    QByteArray buffer_;
};

} // namespace ciayn::gui
