// SPDX-License-Identifier: AGPL-3.0-or-later

#include "qmdmmtranscript_p.h"

#include <QMdmmCoreGlobal>

#include <QDateTime>
#include <QDir>
#include <QRegularExpression>
#include <QUrl>

using namespace Qt::StringLiterals;

namespace QMdmmNetworking {
namespace p {

namespace {
// The instant a record began, in the shape it is written in and read back out of. Fixed width is
// what makes the view the rest of the name: nothing after the stamp is looked at to find where the
// stamp ends.
constexpr char recordStampFormat[] = "yyyyMMdd-HHmmss-zzz";

// Counted off the format above rather than measured: "yyyyMMdd" + '-' + "HHmmss" + '-' + "zzz".
constexpr qsizetype recordStampLength = 19;

constexpr char recordSuffix[] = ".txt";

// Whether the opening of a name is a stamp: digits where the format has digits and the format's own
// separators where it has those. A file whose name merely ends in the suffix is not a record.
bool startsWithAStamp(const QString &text)
{
    static const QRegularExpression shape(uR"(^\d{8}-\d{6}-\d{3}$)"_s);
    return shape.match(text).hasMatch();
}
} // namespace

QString recordsDirectory()
{
    const QString directory = QMdmmCore::Global::runtimeDataDirectory() + u"/transcript"_s;
    QDir().mkpath(directory);
    return directory;
}

QString recordFileName(const QString &view)
{
    const QString stamp = QDateTime::currentDateTime().toString(QString::fromLatin1(recordStampFormat));
    const QString encoded = QString::fromLatin1(QUrl::toPercentEncoding(view));
    return stamp + u'-' + encoded + QString::fromLatin1(recordSuffix);
}

QString recordView(const QString &fileName)
{
    const QString suffix = QString::fromLatin1(recordSuffix);
    if (!fileName.endsWith(suffix))
        return {};

    const QString stem = fileName.chopped(suffix.size());
    if (stem.size() <= recordStampLength + 1 || stem.at(recordStampLength) != u'-')
        return {};
    if (!startsWithAStamp(stem.left(recordStampLength)))
        return {};

    // The view is in the same encoding the writer put it in, which is over the bytes of the name
    // rather than over the QString: an encoded name spells its bytes, so a name that never had to be
    // encoded comes back as it went in.
    return QUrl::fromPercentEncoding(stem.mid(recordStampLength + 1).toUtf8());
}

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

TranscriptReaderP::TranscriptReaderP(const QString &filePath, RecordRead read)
    : path(filePath)
    , mode(read)
    , next(0)
    , readOffset(0)
    , readWhole(false)
{
    readMore();
}

TranscriptReaderP::~TranscriptReaderP() = default;

bool TranscriptReaderP::readMore()
{
    // A sealed record is the whole game: the first read is all of it, and a second one would be
    // reading a file nothing may append to -- the bytes it stepped over are gone from its view.
    if (mode == RecordRead::Sealed && readWhole)
        return true;

    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        error = file.errorString();
        return false;
    }

    if (readOffset > 0 && !file.seek(readOffset)) {
        error = file.errorString();
        return false;
    }

    const QByteArray contents = file.readAll();
    if (file.error() != QFileDevice::NoError) {
        error = file.errorString();
        return false;
    }

    readWhole = true;

    // An empty file holds no packets.
    if (contents.isEmpty())
        return true;

    // Only what has an ending is a line. The bytes after the last ending are a line its writer has
    // not finished: a growing read stops in front of them, so that the ending, when it comes, hands
    // the packet out once; a sealed one steps over them, because a writer that stopped between a
    // packet and its newline leaves a packet no line can be made of.
    const qsizetype ending = contents.lastIndexOf('\n');
    if (mode == RecordRead::Sealed)
        readOffset += contents.size();
    else if (ending >= 0)
        readOffset += ending + 1;

    if (ending < 0)
        return true;

    QList<QByteArray> complete = contents.left(ending + 1).split('\n');
    complete.removeLast(); // the ending of the last line leaves nothing after it
    lines << complete;
    return true;
}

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
