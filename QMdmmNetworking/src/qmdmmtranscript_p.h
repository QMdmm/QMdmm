// SPDX-License-Identifier: AGPL-3.0-or-later

#ifndef QMDMMNETWORKING_QMDMMTRANSCRIPT_P_H
#define QMDMMNETWORKING_QMDMMTRANSCRIPT_P_H

#include "qmdmmnetworkingglobal.h"

#include <QMdmmPacket>

#include <QByteArray>
#include <QFile>
#include <QList>
#include <QString>

#include <cstdint>
#include <optional>

namespace QMdmmNetworking {
namespace p {

// Which way a packet was going, relative to the end that recorded it.
//
// Each end of a game records its own view, so the same packet is a `>` in one file and a `<` in the
// other. That is why this is named after the writer's socket end rather than after the program: a
// direction that said "server" or "client" would be read backwards at one of the ends.
enum class RecordDirection : std::uint8_t
{
    Out, // the packet left the recording end
    In // the packet arrived at the recording end
};

// A game's packet stream as it went over the wire: one packet per line, with which way it was going
// and when it was written in front of it.
//
// The file is the record -- its lines hold the serialized packets in the order they were sent or
// received, and the reader hands each packet back byte for byte. The envelope in front of a line
// (`d` for the direction, `t` for the instant, `p` for the packet) is everything this unit adds: a
// packet stream with no timeline cannot be played back at the pace it was played, and the direction
// cannot be recovered from the packet -- the same notify goes both ways.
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

// Milliseconds since this process began recording, off one monotonic clock shared by every writer in
// the process. The views of one game are written by separate writers; an instant that each of them
// counted from its own start would put the same event minutes apart in the files, and nothing could
// line them up against each other.
//
// The clock belongs to the process, so an instant compares with another instant that same process
// stamped. A client records its own view of a game alongside the server and counts from its own
// start: the instants in its files are not on the server's timeline, and an instant read from a
// client file does not order against an instant read from a server file.
QMDMMNETWORKING_PRIVATE_EXPORT std::int64_t recordMilliseconds();

class QMDMMNETWORKING_PRIVATE_EXPORT TranscriptWriterP final
{
    Q_DISABLE_COPY_MOVE(TranscriptWriterP)

public:
    explicit TranscriptWriterP(const QString &filePath);
    ~TranscriptWriterP();

    // Appends one packet as one line, stamped with the direction it was going and the instant it is
    // written. The direction is the caller's to give: the writer cannot tell a packet it is handed
    // from one going the other way, and a guess would be written into the file as a fact. A false
    // return says the file has stopped growing and why (errorString()); it is not a verdict on the
    // game, which has to go on whether or not the transcript could be written.
    bool append(const QByteArray &packet, RecordDirection direction);

    // Closes the file. Every packet is flushed as it is written, so a game killed mid-way keeps
    // the lines it had; this is the orderly end, not the only one.
    void close();

    // The file this writer keeps, which is where a reader of the same record has to look. The name
    // is not one to spell again later: it carries the instant the first line was written at, and
    // asking for a name after that instant spells a different file.
    [[nodiscard]] QString filePath() const;

    [[nodiscard]] bool isOpen() const;
    [[nodiscard]] QString errorString() const;

private:
    QString path;
    QFile file;
    QString error;
};

// Whether the file a reader is given has stopped growing, which is what decides what the bytes after
// the last line ending are.
//
// A record is written line by line while the game is played, so its last bytes may be a line whose
// ending has not been written yet. A writer that stopped there was killed between a packet and its
// newline: those bytes spell a packet that never became a line of this game, and a sealed read drops
// them. A writer that is still going will finish the line, and a read that dropped it would lose the
// packet for good -- it advances past the bytes and no later read can bring them back -- so a
// growing read leaves them in the file and hands the packet out when the ending arrives.
enum class RecordRead : std::uint8_t
{
    Sealed, // the writer has stopped: the file is the whole game
    Growing // the writer is still appending: the file is the game so far
};

// One line of a record, read back: the packet it holds and what the envelope in front of that packet
// says about it.
struct RecordLine
{
    // The packet, byte for byte as it was written -- or, for a line written before the envelope was
    // there, the line itself.
    QByteArray packet;

    // Which way the packet was going, and the instant it was written in milliseconds
    // (recordMilliseconds()). Neither has a value for a line that carries no envelope: a record
    // written before this unit put one in front of each line says nothing about either.
    std::optional<RecordDirection> direction;
    std::optional<std::int64_t> milliseconds;
};

// Splits one line into what it holds. True for a line this unit wrote and for a bare line written
// before it wrote envelopes; false when the line carries a packet under `p` and the rest of the
// envelope does not hold up, in which case errorString says what is wrong with it.
//
// A line is judged by its shape rather than by trying the envelope and falling back on the bare
// reading: a line that names a packet under `p` is an envelope or it is broken, and reading a broken
// one as though the whole line were a packet would report the fault against the packet instead of
// against the envelope it was written in.
QMDMMNETWORKING_PRIVATE_EXPORT bool parseRecordLine(const QByteArray &line, RecordLine &parsed, QString &errorString);

// Reads the packet a record line holds and says whether that line is one handed over as a seat's
// view: a notification that came from an agent and left the recording end. An up-link line is the
// peer's own packet, and a line that is not a notify is a request or a reply, which the room asked
// and answered in its own time and which neither a catch-up nor an observer is handed. On false,
// @p packet is left as it was.
QMDMMNETWORKING_PRIVATE_EXPORT bool handedOverPacket(const RecordLine &recordLine, QMdmmCore::Packet *packet);

// The reading side of the same file, held whole rather than streamed: a game's packets are a few
// hundred kilobytes, and a reader that owns its lines cannot be left half-way through a file whose
// writer is gone. A growing read keeps the offset it has read up to, so that asking it again adds
// what was appended and hands nothing out twice.
class QMDMMNETWORKING_PRIVATE_EXPORT TranscriptReaderP final
{
    Q_DISABLE_COPY_MOVE(TranscriptReaderP)

public:
    TranscriptReaderP(const QString &filePath, RecordRead read);
    ~TranscriptReaderP();

    // Hands out what the lines hold, in the order they were written. False once there is none left,
    // and also on a line that is not a record line, which errorString() then speaks for.
    bool nextLine(RecordLine &line);

    // Reads what the file holds from where the last read stopped: the whole of it on the first call,
    // what has been appended since on the ones after. A sealed record is the whole game, so its
    // first read is all there will ever be and a later one finds nothing; a growing record picks up
    // whatever the writer has added since. False when the file cannot be read, in which case
    // errorString() says why and no line comes.
    bool readMore();

    // Empty while the file reads; the reason it does not, whether that is the file or a line in it.
    [[nodiscard]] QString errorString() const;

private:
    QString path;
    RecordRead mode;
    QList<QByteArray> lines;
    qsizetype next;
    qsizetype readOffset;
    bool readWhole;
    QString error;
};

// Where a game's records are kept: the runtime data directory, beside the logs, as data a run
// produced rather than something an operator configures. The server writes one file per connection
// here; this end's own record of a game it played goes under `client/` inside it, so that the two
// ends of a game played on one machine do not write into the same directory -- the writer appends
// rather than truncates, and a shared name there would mean one end went on writing into the record
// the other one had begun.
//
// Created if it does not exist, so that a caller which only wants to say where records live does not
// have to remember to make the directory first.
QMDMMNETWORKING_PRIVATE_EXPORT QString recordsDirectory();

// The name a record of @p view is written under: the instant the record began, then the player whose
// view it is, then the suffix. The view is percent-encoded -- it comes from the wire, and a name
// holding a path separator, or a character a platform forbids in a file name, would otherwise land
// the file outside the directory or fail to open it at all, while the encoding leaves no name
// unrepresentable and maps no two names to the same file. Two records of one game begin at the same
// instant, so the view is what tells them apart.
QMDMMNETWORKING_PRIVATE_EXPORT QString recordFileName(const QString &view);

// The view a record of that name holds, or an empty string when the name is not one recordFileName()
// writes.
//
// Which view a record is of is not in its bytes: every line of it is a packet, and the game those
// packets make carries no notion of the seat it is being watched from. The name is where it is
// written, so the name is where it is read back. The instant in it is fixed width, which is what
// lets the rest be taken as the view whatever it spells.
QMDMMNETWORKING_PRIVATE_EXPORT QString recordView(const QString &fileName);

} // namespace p
} // namespace QMdmmNetworking

#endif
