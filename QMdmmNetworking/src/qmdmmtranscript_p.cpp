// SPDX-License-Identifier: AGPL-3.0-or-later

#include "qmdmmtranscript_p.h"

using namespace Qt::StringLiterals;

namespace QMdmmNetworking {
namespace p {

TranscriptWriterP::TranscriptWriterP(const QString &filePath)
    : path(filePath)
{
}

TranscriptWriterP::~TranscriptWriterP()
{
    close();
}

bool TranscriptWriterP::append(const QByteArray &packet)
{
    if (packet.isEmpty()) {
        error = u"a line is a packet, and this one is empty"_s;
        return false;
    }

    // One packet is one line. A raw newline inside would end the line early, and the reader would
    // hand back a packet boundary that was never sent.
    if (packet.contains('\n')) {
        error = u"a line is one packet, and this one holds a newline"_s;
        return false;
    }

    if (!file.isOpen()) {
        file.setFileName(path);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Append)) {
            error = file.errorString();
            return false;
        }
    }

    QByteArray line = packet;
    line.append('\n');
    if (file.write(line) != static_cast<qint64>(line.size())) {
        error = u"only part of the packet reached the file"_s;
        return false;
    }

    // Flushed per packet rather than at close: a game killed mid-way keeps what it had written,
    // and that is the whole point of writing it as it is played.
    if (!file.flush()) {
        error = file.errorString();
        return false;
    }

    return true;
}

void TranscriptWriterP::close()
{
    if (file.isOpen())
        file.close();
}

bool TranscriptWriterP::isOpen() const
{
    return file.isOpen();
}

QString TranscriptWriterP::errorString() const
{
    return error;
}

TranscriptReaderP::TranscriptReaderP(const QString &filePath)
    : next(0)
{
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly)) {
        error = file.errorString();
        return;
    }

    const QByteArray contents = file.readAll();
    if (file.error() != QFileDevice::NoError) {
        error = file.errorString();
        return;
    }

    // An empty file holds no packets. A file whose last line has no ending yet -- the writer was
    // killed between the packet and its newline -- still holds that packet.
    if (contents.isEmpty())
        return;

    lines = contents.split('\n');
    if (contents.endsWith('\n'))
        lines.removeLast();
}

TranscriptReaderP::~TranscriptReaderP() = default;

bool TranscriptReaderP::nextLine(QByteArray &line)
{
    if (next >= lines.size())
        return false;

    line = lines.at(next);
    ++next;
    return true;
}

QString TranscriptReaderP::errorString() const
{
    return error;
}

} // namespace p
} // namespace QMdmmNetworking
