// SPDX-License-Identifier: AGPL-3.0-or-later

#include "qmdmmtranscript_p.h"

#include <QMdmmCoreGlobal>
#include <QMdmmPacket>

#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QUrl>

#include <cmath>
#include <cstdint>
#include <limits>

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

// The keys the envelope in front of a line is spelled with: the direction, the instant, the packet.
// Pointers to the literals rather than arrays of chars: an array passed to `QByteArray` or `QString`
// decays to a pointer first, and the length is then looked for again by scanning for the terminator
// -- which for a key spelled as one character is what the callers want anyway.
constexpr const char *directionKey = "d";
constexpr const char *millisecondsKey = "t";
constexpr const char *packetKey = "p";

// Whether the opening of a name is a stamp: digits where the format has digits and the format's own
// separators where it has those. A file whose name merely ends in the suffix is not a record.
bool startsWithAStamp(const QString &text)
{
    static const QRegularExpression shape(uR"(^\d{8}-\d{6}-\d{3}$)"_s);
    return shape.match(text).hasMatch();
}

// The line a packet is written as: the direction and the instant in front of the packet, with the
// packet spliced in as it stands rather than run through a serialization of its own. What goes in is
// what comes back out, byte for byte.
QByteArray lineOf(RecordDirection direction, std::int64_t milliseconds, const QByteArray &packet)
{
    QByteArray line = "{\"" + QByteArray(directionKey) + "\":\"";
    line.append(direction == RecordDirection::Out ? '>' : '<');
    line.append("\",\"" + QByteArray(millisecondsKey) + "\":");
    line.append(QByteArray::number(milliseconds));
    line.append(",\"" + QByteArray(packetKey) + "\":");
    line.append(packet);
    line.append('}');
    return line;
}
} // namespace

std::int64_t recordMilliseconds()
{
    // One clock for this process, started the first time anything in it asks for the time. Every
    // writer here reads this one, so the instants the views of a game carry are the same instants.
    // A program in another process keeps a clock of its own, whose stamps are not on this timeline.
    static const QElapsedTimer clock = [] {
        QElapsedTimer started;
        started.start();
        return started;
    }();

    return clock.elapsed();
}

bool parseRecordLine(const QByteArray &line, RecordLine &parsed, QString &errorString)
{
    parsed = {};

    const QJsonDocument document = QJsonDocument::fromJson(line);
    if (!document.isObject()) {
        // Nothing here says the line was written with an envelope, so it is handed over as it stands
        // and the packet reader says what it makes of it.
        parsed.packet = line;
        return true;
    }

    const QJsonObject envelope = document.object();
    if (!envelope.contains(QString::fromLatin1(packetKey))) {
        parsed.packet = line;
        return true;
    }

    // A line that names a packet is an envelope or it is broken. There is no bare reading to fall
    // back on: the line as a whole is not a packet, and reporting it as one would name the wrong
    // fault.
    const QJsonValue payload = envelope.value(QString::fromLatin1(packetKey));
    const QJsonValue stamp = envelope.value(QString::fromLatin1(millisecondsKey));
    const QJsonValue way = envelope.value(QString::fromLatin1(directionKey));

    if (!payload.isObject()) {
        errorString = u"the packet under `p` is not an object"_s;
        return false;
    }

    if (!stamp.isDouble()) {
        errorString = u"the line carries a packet but no instant for it under `t`"_s;
        return false;
    }

    const double milliseconds = stamp.toDouble();
    if (milliseconds < 0) {
        errorString = u"the instant under `t` is before the record could have begun"_s;
        return false;
    }

    // A whole number of milliseconds, and one the count holds: JSON numbers are doubles, so a cast
    // straight to the count would truncate a fraction into an instant nobody recorded, and a value
    // past what the count holds would wrap rather than being a wrong number -- undefined behaviour
    // rather than a misread. The bound is written as `>=` rather than `>` because casting the
    // largest value a std::int64_t holds to a double rounds it up, so a value equal to that rounded
    // bound is already past the largest instant the count carries.
    if (milliseconds != std::floor(milliseconds)) {
        errorString = u"the instant under `t` is not a whole number of milliseconds"_s;
        return false;
    }

    if (milliseconds >= static_cast<double>(std::numeric_limits<std::int64_t>::max())) {
        errorString = u"the instant under `t` is past what a millisecond count holds"_s;
        return false;
    }

    if (!way.isString() || (way.toString() != u">"_s && way.toString() != u"<"_s)) {
        errorString = u"the line carries a packet but no direction for it under `d`"_s;
        return false;
    }

    // Read back through the parser rather than sliced out of the line: the packet is what the object
    // under `p` says it is, and a compact re-serialization of it is the bytes that object was
    // written as.
    parsed.packet = QJsonDocument(payload.toObject()).toJson(QJsonDocument::Compact);
    parsed.direction = way.toString() == u">"_s ? RecordDirection::Out : RecordDirection::In;
    parsed.milliseconds = static_cast<std::int64_t>(milliseconds);
    return true;
}

bool handedOverPacket(const RecordLine &recordLine, QMdmmCore::Packet *packet)
{
    if (!recordLine.direction.has_value() || *recordLine.direction != RecordDirection::Out)
        return false;

    const QMdmmCore::Packet parsed = QMdmmCore::Packet::fromJson(recordLine.packet);
    if (parsed.type() != QMdmmCore::Protocol::TypeNotify)
        return false;
    if ((parsed.notifyId() & QMdmmCore::Protocol::NotifyFromAgentMask) == 0)
        return false;

    *packet = parsed;
    return true;
}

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

bool TranscriptWriterP::append(const QByteArray &packet, RecordDirection direction)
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

    QByteArray line = lineOf(direction, recordMilliseconds(), packet);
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

QString TranscriptWriterP::filePath() const
{
    return path;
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

bool TranscriptReaderP::nextLine(RecordLine &line)
{
    if (next >= lines.size())
        return false;

    const QByteArray &written = lines.at(next);
    ++next;

    QString errorString;
    if (parseRecordLine(written, line, errorString))
        return true;

    // A line the reader cannot make a record line of stops the read: a record with a line nobody can
    // place is one whose game cannot be rebuilt, and handing out the lines after it would build a
    // room out of a stream with a hole in it.
    error = u"line "_s + QString::number(next) + u" is not a record line: "_s + errorString;
    return false;
}

QString TranscriptReaderP::errorString() const
{
    return error;
}

} // namespace p
} // namespace QMdmmNetworking
