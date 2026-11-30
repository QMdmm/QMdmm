// SPDX-License-Identifier: AGPL-3.0-or-later

#ifndef QMDMMNETWORKING_QMDMMTRANSCRIPT_P_H
#define QMDMMNETWORKING_QMDMMTRANSCRIPT_P_H

#include "qmdmmnetworkingglobal.h"

#include <QByteArray>
#include <QFile>
#include <QList>
#include <QString>

namespace QMdmmNetworking {
namespace p {

// A game's packet stream as it went over the wire: one packet per line, nothing added.
//
// The file is the record -- its lines are the serialized packets in the order they were sent or
// received, and the reader hands them back byte for byte. There is no header line and no closing
// line: a wrapper of our own would be another description of the game to keep in step with the
// packets, and the packets already say everything the game did.
//
// One packet really is one line, because a packet serializes to compact JSON (Packet::serialize())
// and a string in it carries its newlines escaped. The writer refuses a line that holds a raw
// newline rather than write a file that cannot be split back, and the reader splits on the newline
// alone without translating line endings, so what it hands out is what was written.
//
// The writer opens the file on the first append rather than on construction: a connection that
// never gets a packet leaves nothing behind. It appends rather than truncates, so pointing it at a
// path that already holds a game cannot destroy that game; making the name unique is the caller's
// part (a game's start instant and the viewing player's name).
class QMDMMNETWORKING_PRIVATE_EXPORT TranscriptWriterP final
{
    Q_DISABLE_COPY_MOVE(TranscriptWriterP)

public:
    explicit TranscriptWriterP(const QString &filePath);
    ~TranscriptWriterP();

    // Appends one packet as one line. A false return says the file has stopped growing and why
    // (errorString()); it is not a verdict on the game, which has to go on whether or not the
    // transcript could be written.
    bool append(const QByteArray &packet);

    // Closes the file. Every packet is flushed as it is written, so a game killed mid-way keeps
    // the lines it had; this is the orderly end, not the only one.
    void close();

    [[nodiscard]] bool isOpen() const;
    [[nodiscard]] QString errorString() const;

private:
    QString path;
    QFile file;
    QString error;
};

// The reading side of the same file, held whole rather than streamed: a game's packets are a few
// hundred kilobytes, and a reader that owns its lines cannot be left half-way through a file whose
// writer is gone.
class QMDMMNETWORKING_PRIVATE_EXPORT TranscriptReaderP final
{
    Q_DISABLE_COPY_MOVE(TranscriptReaderP)

public:
    explicit TranscriptReaderP(const QString &filePath);
    ~TranscriptReaderP();

    // Hands out the lines in the order they were written. False once there is none left.
    bool nextLine(QByteArray &line);

    // Empty when the file was read; the reason when it could not be, in which case no line comes.
    [[nodiscard]] QString errorString() const;

private:
    QList<QByteArray> lines;
    qsizetype next;
    QString error;
};

} // namespace p
} // namespace QMdmmNetworking

#endif
