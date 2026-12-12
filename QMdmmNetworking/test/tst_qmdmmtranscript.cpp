// SPDX-License-Identifier: AGPL-3.0-or-later

#include "qmdmmtranscript_p.h"

#include "test.h"

#include <QMdmmProtocol>

#include <QFile>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QTest>

#include <cstdint>

// NOLINTBEGIN
// Exempt from clang-tidy by policy; see AGENTS.md.

using namespace QMdmmNetworking::p;
using namespace QMdmmCore;
using namespace Qt::StringLiterals;

namespace {

// The bytes a writer is handed, taken the way the wire takes them: through the packet itself.
QByteArray serialized(Protocol::NotifyId id, const QJsonValue &value)
{
    return Packet(id, value).serialize();
}

QByteArray contentsOf(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};

    return file.readAll();
}

void write(const QString &path, const QByteArray &contents)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return;

    file.write(contents);
}

void append(const QString &path, const QByteArray &contents)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Append))
        return;

    file.write(contents);
}

qsizetype countOf(TranscriptReaderP &reader)
{
    qsizetype count = 0;
    RecordLine line;
    while (reader.nextLine(line))
        ++count;

    return count;
}

} // namespace

class tst_QMdmmTranscript : public QObject
{
    Q_OBJECT

public:
    Q_INVOKABLE tst_QMdmmTranscript() = default;

private slots:

    void thePacketsComeBackAsTheyWentIn()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(u"one-game.txt"_s);

        const QJsonObject spoken {{u"playerName"_s, u"carol"_s}, {u"content"_s, u"played"_s}};
        const QList<QByteArray> written {
            serialized(Protocol::NotifyPlayerAdded, QJsonObject {{u"playerName"_s, u"alice"_s}, {u"screenName"_s, u"Alice"_s}, {u"agentState"_s, 3}}), //
            serialized(Protocol::NotifyGameStart, QJsonObject()), //
            serialized(Protocol::NotifySpoken, spoken), //
        };

        {
            TranscriptWriterP writer(path);
            for (const QByteArray &packet : written)
                QVERIFY(writer.append(packet, RecordDirection::Out));
            QVERIFY(writer.errorString().isEmpty());
            writer.close();
        }

        TranscriptReaderP reader(path, RecordRead::Sealed);
        QVERIFY(reader.errorString().isEmpty());

        for (const QByteArray &packet : written) {
            RecordLine line;
            QVERIFY(reader.nextLine(line));
            QCOMPARE(line.packet, packet);
        }

        RecordLine extra;
        QVERIFY(!reader.nextLine(extra));
    }

    // A packet's payload can carry a newline -- a spoken line is the obvious one -- and it must
    // not end the line the packet is on.
    void aNewlineInAPayloadStaysInsideItsLine()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(u"spoken.txt"_s);

        const QJsonObject spoken {{u"playerName"_s, u"carol"_s}, {u"content"_s, u"first line\nsecond line"_s}};
        const QByteArray packet = serialized(Protocol::NotifySpoken, spoken);

        // The serialized form is compact JSON, so the payload's newline is escaped and this is
        // one line: the check below is what makes that a fact about the bytes, not a belief about
        // the serializer.
        QVERIFY(!packet.contains('\n'));

        {
            TranscriptWriterP writer(path);
            QVERIFY(writer.append(packet, RecordDirection::Out));
        }

        // The file holds the ending the writer appended and no other.
        QCOMPARE(contentsOf(path).count('\n'), 1);

        TranscriptReaderP reader(path, RecordRead::Sealed);
        RecordLine line;
        QVERIFY(reader.nextLine(line));
        QCOMPARE(line.packet, packet);

        const Packet back = Packet::fromJson(line.packet);
        QVERIFY(!back.hasError());
        QCOMPARE(back.value().toObject(), spoken);
    }

    void theFileOpensOnTheFirstPacket()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(u"later.txt"_s);

        TranscriptWriterP writer(path);
        QVERIFY(!writer.isOpen());
        QVERIFY(!QFile::exists(path));

        QVERIFY(writer.append(serialized(Protocol::NotifyGameStart, QJsonObject()), RecordDirection::Out));
        QVERIFY(writer.isOpen());
        QVERIFY(QFile::exists(path));
    }

    // Appending rather than truncating: a path that already holds a game keeps it.
    void aSecondWriterAddsToTheFile()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(u"twice.txt"_s);

        const QByteArray first = serialized(Protocol::NotifyGameStart, QJsonObject());
        const QByteArray second = serialized(Protocol::NotifyRoundStart, QJsonObject());

        {
            TranscriptWriterP writer(path);
            QVERIFY(writer.append(first, RecordDirection::Out));
        }
        {
            TranscriptWriterP writer(path);
            QVERIFY(writer.append(second, RecordDirection::In));
        }

        TranscriptReaderP reader(path, RecordRead::Sealed);
        RecordLine line;
        QVERIFY(reader.nextLine(line));
        QCOMPARE(line.packet, first);
        QVERIFY(line.direction.has_value() && *line.direction == RecordDirection::Out);
        QVERIFY(reader.nextLine(line));
        QCOMPARE(line.packet, second);
        QVERIFY(line.direction.has_value() && *line.direction == RecordDirection::In);
        QVERIFY(!reader.nextLine(line));
    }

    void aLineThatWouldSplitIsRefused()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(u"refused.txt"_s);

        TranscriptWriterP writer(path);

        QVERIFY(!writer.append(QByteArray(), RecordDirection::Out));
        QVERIFY(!writer.errorString().isEmpty());

        QVERIFY(!writer.append("a\nb"_ba, RecordDirection::In));
        QVERIFY(!writer.errorString().isEmpty());

        // Refused before anything was written, so there is no file left half a packet in.
        QVERIFY(!writer.isOpen());
        QVERIFY(!QFile::exists(path));
    }

    void anEmptyFileHoldsNoPackets()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(u"empty.txt"_s);
        write(path, QByteArray());

        for (const RecordRead read : {RecordRead::Sealed, RecordRead::Growing}) {
            TranscriptReaderP reader(path, read);
            QVERIFY(reader.errorString().isEmpty());

            RecordLine line;
            QVERIFY(!reader.nextLine(line));
        }
    }

    // A writer killed between a packet and its newline leaves bytes no line can be made of. A sealed
    // record is one whose writer has stopped, so it drops them: the record of a game does not end in
    // a packet that was never finished being written.
    void aSealedRecordDropsTheLineItsWriterNeverFinished()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(u"unfinished.txt"_s);

        const QByteArray first = serialized(Protocol::NotifyGameStart, QJsonObject());
        const QByteArray second = serialized(Protocol::NotifyRoundStart, QJsonObject());
        write(path, first + '\n' + second);

        TranscriptReaderP reader(path, RecordRead::Sealed);
        QVERIFY(reader.errorString().isEmpty());
        QCOMPARE(countOf(reader), 1);

        // Asking again reads nothing more: a sealed record was read whole the first time, and the
        // bytes it did not take are ones it will not take later either.
        QVERIFY(reader.readMore());
        QCOMPARE(countOf(reader), 0);

        // Not even once the writer would have finished the line: the sealed read took the file
        // whole, which is what separates it from a growing one over the same bytes.
        append(path, QByteArray(1, '\n'));
        QVERIFY(reader.readMore());
        QCOMPARE(countOf(reader), 0);
    }

    // The same bytes on a record still being written are a line whose ending has not arrived. A read
    // that dropped them would lose that packet for good -- it has stepped past them, and no later
    // read can bring them back -- so it leaves them in the file and hands the packet out once the
    // ending is there.
    void aGrowingRecordKeepsTheLineUntilItsWriterFinishesIt()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(u"stillbeingwritten.txt"_s);

        const QByteArray first = serialized(Protocol::NotifyGameStart, QJsonObject());
        const QByteArray second = serialized(Protocol::NotifyRoundStart, QJsonObject());
        write(path, first + '\n' + second);

        TranscriptReaderP reader(path, RecordRead::Growing);
        QVERIFY(reader.errorString().isEmpty());

        RecordLine line;
        QVERIFY(reader.nextLine(line));
        QCOMPARE(line.packet, first);
        QVERIFY(!reader.nextLine(line));

        // Nothing appended yet, so nothing new: the half-written line is still not a line.
        QVERIFY(reader.readMore());
        QVERIFY(!reader.nextLine(line));

        // The writer finishes the line it had begun.
        append(path, QByteArray(1, '\n'));
        QVERIFY(reader.readMore());

        QVERIFY(reader.nextLine(line));
        QCOMPARE(line.packet, second);
        QVERIFY(!reader.nextLine(line));

        // Read once, handed out once: the ending that arrived did not bring the first line back.
        QVERIFY(reader.readMore());
        QCOMPARE(countOf(reader), 0);
    }

    // A record whose only line has no ending: a sealed read says the file holds nothing it can hand
    // out, and a growing one holds the bytes until the writer puts the ending on.
    void aSingleLineThatHasNoEndingYet()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(u"oneline.txt"_s);

        const QByteArray first = serialized(Protocol::NotifyGameStart, QJsonObject());
        write(path, first);

        {
            TranscriptReaderP reader(path, RecordRead::Sealed);
            QVERIFY(reader.errorString().isEmpty());
            QCOMPARE(countOf(reader), 0);
        }

        TranscriptReaderP reader(path, RecordRead::Growing);
        QVERIFY(reader.errorString().isEmpty());
        QCOMPARE(countOf(reader), 0);

        append(path, QByteArray(1, '\n'));
        QVERIFY(reader.readMore());

        RecordLine line;
        QVERIFY(reader.nextLine(line));
        QCOMPARE(line.packet, first);
        QVERIFY(!reader.nextLine(line));
    }

    // The envelope in front of a line is what makes a record a timeline: which way the packet was
    // going and when. It is the only thing this unit adds to the packets, and it comes back out as
    // it went in.
    void aLineCarriesTheDirectionAndTheInstantItWasWritten()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(u"envelope.txt"_s);

        const QByteArray out = serialized(Protocol::NotifyGameStart, QJsonObject());
        const QJsonObject spoken {{u"playerName"_s, u"carol"_s}, {u"content"_s, u"first line\nsecond line"_s}};
        const QByteArray in = serialized(Protocol::NotifySpoken, spoken);

        const std::int64_t before = recordMilliseconds();
        {
            TranscriptWriterP writer(path);
            QVERIFY(writer.append(out, RecordDirection::Out));
            QVERIFY(writer.append(in, RecordDirection::In));
        }

        // The envelope is really in the line, and the packet is spliced in as it stands rather than
        // run through a serialization of its own.
        const QList<QByteArray> lines = contentsOf(path).split('\n');
        QVERIFY(lines.size() >= 2);
        QVERIFY(lines.at(0).startsWith("{\"d\":\">\",\"t\":"));
        QVERIFY(lines.at(0).endsWith(out + '}'));
        QVERIFY(lines.at(1).startsWith("{\"d\":\"<\",\"t\":"));

        TranscriptReaderP reader(path, RecordRead::Sealed);
        RecordLine line;
        QVERIFY(reader.nextLine(line));
        QCOMPARE(line.packet, out);
        QVERIFY(line.direction.has_value() && *line.direction == RecordDirection::Out);
        QVERIFY(line.milliseconds.has_value() && *line.milliseconds >= before);

        QVERIFY(reader.nextLine(line));
        QCOMPARE(line.packet, in);
        QVERIFY(line.direction.has_value() && *line.direction == RecordDirection::In);
        QVERIFY(line.milliseconds.has_value() && *line.milliseconds >= before);

        // An instant the file already holds is read back as it stands: the start of the record and a
        // moment a long way into it are ordinary values, and the reader hands each back as the
        // number it was written as rather than turning it down.
        const QString stamps = dir.filePath(u"stamps.txt"_s);
        write(stamps, "{\"d\":\">\",\"t\":0,\"p\":" + out + "}\n" + "{\"d\":\">\",\"t\":3600400,\"p\":" + out + "}\n");

        TranscriptReaderP stamped(stamps, RecordRead::Sealed);
        QVERIFY(stamped.nextLine(line));
        QCOMPARE(line.packet, out);
        QVERIFY(line.milliseconds.has_value() && *line.milliseconds == 0);

        QVERIFY(stamped.nextLine(line));
        QCOMPARE(line.packet, out);
        QVERIFY(line.milliseconds.has_value() && *line.milliseconds == 3600400);

        QVERIFY(!stamped.nextLine(line));
    }

    // A record written before this unit put an envelope in front of each line is still a record: its
    // lines are the packets, and it says nothing about direction or instant.
    void aRecordWithoutTheEnvelopeIsReadAsItIs()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(u"bare.txt"_s);

        const QByteArray first = serialized(Protocol::NotifyGameStart, QJsonObject());
        const QByteArray second = serialized(Protocol::NotifyRoundStart, QJsonObject());
        write(path, first + '\n' + second + '\n');

        TranscriptReaderP reader(path, RecordRead::Sealed);
        QVERIFY(reader.errorString().isEmpty());

        RecordLine line;
        QVERIFY(reader.nextLine(line));
        QCOMPARE(line.packet, first);
        QVERIFY(!line.direction.has_value() && !line.milliseconds.has_value());

        QVERIFY(reader.nextLine(line));
        QCOMPARE(line.packet, second);
        QVERIFY(!line.direction.has_value() && !line.milliseconds.has_value());
        QVERIFY(!reader.nextLine(line));
    }

    // A line that names a packet under `p` is an envelope or it is broken. Nothing reads it as
    // though the whole line were the packet: that would report the fault against the packet, which
    // is the one part of the line that is not suspect. Each report names the key its fault is under,
    // so a reader that stopped on the wrong part of the line is caught here as well.
    void aLineWhoseEnvelopeDoesNotHoldUpStopsTheRead()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(u"broken.txt"_s);

        struct Broken
        {
            QByteArray line;
            QByteArray underKey;
        };

        const QList<Broken> broken {
            {"{\"p\":{}}", "`t`"},
            {"{\"d\":\">\",\"p\":{}}", "`t`"},
            {"{\"p\":{},\"t\":12}", "`d`"},
            {"{\"d\":\">\",\"t\":\"soon\",\"p\":{}}", "`t`"},
            {"{\"d\":\">\",\"t\":-1,\"p\":{}}", "`t`"},
            // A fraction of a millisecond, and an instant past what a millisecond count holds: the
            // cast would truncate the fraction into an instant nobody recorded, and wrap the value
            // past what the count holds.
            {"{\"d\":\">\",\"t\":1.5,\"p\":{}}", "`t`"},
            {"{\"d\":\">\",\"t\":1e300,\"p\":{}}", "`t`"},
            {"{\"d\":\"both\",\"t\":12,\"p\":{}}", "`d`"},
            {"{\"p\":\"not an object\"}", "`p`"},
        };

        for (const Broken &entry : broken) {
            write(path, entry.line + '\n');

            TranscriptReaderP reader(path, RecordRead::Sealed);
            RecordLine parsed;
            QVERIFY2(!reader.nextLine(parsed), qPrintable(u"%1 was read as a record line"_s.arg(QString::fromUtf8(entry.line))));
            QVERIFY2(!reader.errorString().isEmpty(), qPrintable(u"%1 stopped the read without saying why"_s.arg(QString::fromUtf8(entry.line))));
            QVERIFY2(reader.errorString().contains(QString::fromUtf8(entry.underKey)),
                     qPrintable(u"%1 was reported as something wrong with %2"_s.arg(QString::fromUtf8(entry.line), QString::fromUtf8(entry.underKey))));
        }
    }

    // One clock for the process rather than one per writer: the views of a game this process writes
    // are stamped where the appends are, so they line up against each other. A writer in another
    // process counts from its own start -- what it stamps is not on this timeline, and this case
    // does not speak for it.
    void theTwoViewsOfAGameInOneProcessAreStampedOffOneClock()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        const QByteArray packet = serialized(Protocol::NotifyRoundStart, QJsonObject());

        // The writer into `before.txt` is made, and the process clock runs on for a while before the
        // one into `after.txt` is: a clock of its own would leave that stamp much older, while the
        // shared one puts the stamps where the appends are.
        TranscriptWriterP before(dir.filePath(u"before.txt"_s));
        QTest::qWait(200);
        TranscriptWriterP after(dir.filePath(u"after.txt"_s));

        QVERIFY(before.append(packet, RecordDirection::Out));
        QVERIFY(after.append(packet, RecordDirection::In));

        auto stampIn = [&dir](const QString &name) {
            TranscriptReaderP reader(dir.filePath(name), RecordRead::Sealed);
            RecordLine line;
            // The sentinel carries the record's own type: on an LP64 Linux
            // std::int64_t is `long` while qint64 is `long long`, and a lambda
            // whose returns mix the two is one the compiler turns down there
            // while a macOS build of it stays green.
            if (!reader.nextLine(line) || !line.milliseconds.has_value())
                return std::int64_t(-1);
            return *line.milliseconds;
        };

        const std::int64_t firstStamp = stampIn(u"before.txt"_s);
        const std::int64_t secondStamp = stampIn(u"after.txt"_s);
        QVERIFY(firstStamp >= 0);
        QVERIFY(secondStamp >= 0);

        // One monotonic clock cannot stamp the append that came first later than the one that came
        // after it. A clock of its own would: the wait above would have `before.txt` counting from
        // that much earlier, so its stamp would land past the one `after.txt` takes.
        QVERIFY2(secondStamp >= firstStamp, qPrintable(u"the append written first is stamped %1 ms and the one written after it %2 ms"_s.arg(firstStamp).arg(secondStamp)));
    }

    void aFileThatIsNotThereReportsWhy()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        TranscriptReaderP reader(dir.filePath(u"absent.txt"_s), RecordRead::Sealed);
        QVERIFY(!reader.errorString().isEmpty());

        RecordLine line;
        QVERIFY(!reader.nextLine(line));
    }
};

namespace {
RegisterTestObject<tst_QMdmmTranscript> _;
} // namespace
#include "tst_qmdmmtranscript.moc"

// NOLINTEND
