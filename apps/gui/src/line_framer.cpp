// SPDX-License-Identifier: GPL-3.0-or-later
#include "line_framer.h"

namespace ciayn::gui {

bool LineFramer::append(const QByteArray& data)
{
    buffer_.append(data);
    // The unterminated tail must stay within the limit; complete lines are
    // checked as they are taken.
    const qsizetype lastNewline = buffer_.lastIndexOf('\n');
    const qsizetype tail = buffer_.size() - (lastNewline + 1);
    if (tail > maxLine)
        return false;
    if (lastNewline >= 0) {
        qsizetype start = 0;
        for (;;) {
            const qsizetype nl = buffer_.indexOf('\n', start);
            if (nl < 0)
                break;
            if (nl - start > maxLine)
                return false;
            start = nl + 1;
        }
    }
    return true;
}

bool LineFramer::takeLine(QByteArray& line)
{
    const qsizetype nl = buffer_.indexOf('\n');
    if (nl < 0)
        return false;
    line = buffer_.left(nl);
    if (line.endsWith('\r'))
        line.chop(1);
    buffer_.remove(0, nl + 1);
    return true;
}

} // namespace ciayn::gui
