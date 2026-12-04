// SPDX-License-Identifier: AGPL-3.0-or-later

#include "qmdmmtranscript_p.h"

#include "test.h"

#include <QMdmmProtocol>

#include <QFile>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QTest>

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
    QByteArray line;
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
                QVERIFY(writer.append(packet));
            QVERIFY(writer.errorString().isEmpty());
            writer.close();
        }

        TranscriptReaderP reader(path, RecordRead::Sealed);
        QVERIFY(reader.errorString().isEmpty());

        for (const QByteArray &packet : written) {
            QByteArray line;
            QVERIFY(reader.nextLine(line));
            QCOMPARE(line, packet);
        }

        QByteArray extra;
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
            QVERIFY(writer.append(packet));
        }

        // The file holds the ending the writer appended and no other.
        QCOMPARE(contentsOf(path).count('\n'), 1);

        TranscriptReaderP reader(path, RecordRead::Sealed);
        QByteArray line;
        QVERIFY(reader.nextLine(line));
        QCOMPARE(line, packet);

        const Packet back = Packet::fromJson(line);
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

        QVERIFY(writer.append(serialized(Protocol::NotifyGameStart, QJsonObject())));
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
            QVERIFY(writer.append(first));
        }
        {
            TranscriptWriterP writer(path);
            QVERIFY(writer.append(second));
        }

        TranscriptReaderP reader(path, RecordRead::Sealed);
        QByteArray line;
        QVERIFY(reader.nextLine(line));
        QCOMPARE(line, first);
        QVERIFY(reader.nextLine(line));
        QCOMPARE(line, second);
        QVERIFY(!reader.nextLine(line));
    }

    void aLineThatWouldSplitIsRefused()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(u"refused.txt"_s);

        TranscriptWriterP writer(path);

        QVERIFY(!writer.append(QByteArray()));
        QVERIFY(!writer.errorString().isEmpty());

        QVERIFY(!writer.append("a\nb"_ba));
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

            QByteArray line;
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

        QByteArray line;
        QVERIFY(reader.nextLine(line));
        QCOMPARE(line, first);
        QVERIFY(!reader.nextLine(line));

        // Nothing appended yet, so nothing new: the half-written line is still not a line.
        QVERIFY(reader.readMore());
        QVERIFY(!reader.nextLine(line));

        // The writer finishes the line it had begun.
        append(path, QByteArray(1, '\n'));
        QVERIFY(reader.readMore());

        QVERIFY(reader.nextLine(line));
        QCOMPARE(line, second);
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

        QByteArray line;
        QVERIFY(reader.nextLine(line));
        QCOMPARE(line, first);
        QVERIFY(!reader.nextLine(line));
    }

    void aFileThatIsNotThereReportsWhy()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        TranscriptReaderP reader(dir.filePath(u"absent.txt"_s), RecordRead::Sealed);
        QVERIFY(!reader.errorString().isEmpty());

        QByteArray line;
        QVERIFY(!reader.nextLine(line));
    }
};

namespace {
RegisterTestObject<tst_QMdmmTranscript> _;
} // namespace
#include "tst_qmdmmtranscript.moc"

// NOLINTEND
