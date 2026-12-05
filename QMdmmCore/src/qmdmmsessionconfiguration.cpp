// SPDX-License-Identifier: AGPL-3.0-or-later

#include "qmdmmsessionconfiguration.h"

#include <QPair>
#include <QString>

#include <cmath>
#include <limits>
#include <utility>

using namespace Qt::StringLiterals;

/**
 * @file qmdmmsessionconfiguration.h
 * @brief Contains definition of session configuration.
 */

namespace QMdmmCore {

#ifndef DOXYGEN
namespace v0 {
#endif

/**
 * @class SessionConfiguration
 * @ingroup QMdmmCore
 * @brief The size and the timing of a session, as opposed to its rules
 *
 * The counterpart of @c LogicConfiguration for the settings that are not game rules: how long
 * the server waits for a reply, how long a peer may take to sign in, and how many players a room
 * seats. Stored as a @c QJsonObject, one key per field, and parsed on the receiving side by
 * @c SessionConfiguration::deserialize().
 *
 * A client is held to these on the same terms as the server: it counts its request against the
 * deadline the server will give up on, and the room it is in seats as many players as this says.
 * The server reads the same keys from its own @c QMdmmNetworking::ServerConfiguration, which
 * carries them beside the settings that are the server's alone -- the ports, the packet size and
 * the room limit -- and which is not what a client receives.
 *
 * The values are whole numbers. @c requestTimeout is either @c 0, meaning no deadline, or at
 * least 15 seconds; @c signInTimeout is between 2 and 60 seconds; @c playerNumPerRoom is at
 * least 2. A partial object is accepted: an absent key falls back to the value @c defaults()
 * gives it, so an empty object is the default session.
 */

/**
 * @property SessionConfiguration::requestTimeout
 * @brief How long the server waits for a reply, in seconds, @c 0 meaning no deadline
 *
 * A client counts down against this and gives up when it runs out, rather than leaving the
 * request standing until the server does something about it. A deadline and no deadline are not
 * the same wait: read @c 0 as a deadline and a client counts down from zero, giving up on each
 * request the moment it makes it.
 */

/**
 * @fn SessionConfiguration::requestTimeout() const
 * @brief getter of @c SessionConfiguration::requestTimeout
 * @return @c SessionConfiguration::requestTimeout
 */

/**
 * @fn SessionConfiguration::setRequestTimeout(int requestTimeout)
 * @brief setter of @c SessionConfiguration::requestTimeout
 * @param requestTimeout @c SessionConfiguration::requestTimeout
 */

/**
 * @property SessionConfiguration::signInTimeout
 * @brief How long a peer may take to sign in, in seconds
 *
 * The server gives up on a connection that has not signed in by then and releases the seat, so
 * a client that waits for a room to fill is waiting within this bound rather than beside it.
 */

/**
 * @fn SessionConfiguration::signInTimeout() const
 * @brief getter of @c SessionConfiguration::signInTimeout
 * @return @c SessionConfiguration::signInTimeout
 */

/**
 * @fn SessionConfiguration::setSignInTimeout(int signInTimeout)
 * @brief setter of @c SessionConfiguration::signInTimeout
 * @param signInTimeout @c SessionConfiguration::signInTimeout
 */

/**
 * @property SessionConfiguration::playerNumPerRoom
 * @brief How many players a room seats
 *
 * A room is full and starts playing once it has this many players. It is the size of the room a
 * client is in, not a limit on how many rooms the server runs.
 */

/**
 * @fn SessionConfiguration::playerNumPerRoom() const
 * @brief getter of @c SessionConfiguration::playerNumPerRoom
 * @return @c SessionConfiguration::playerNumPerRoom
 */

/**
 * @fn SessionConfiguration::setPlayerNumPerRoom(int playerNumPerRoom)
 * @brief setter of @c SessionConfiguration::playerNumPerRoom
 * @param playerNumPerRoom @c SessionConfiguration::playerNumPerRoom
 */

/**
 * @brief Get default session configuration
 * @return Default session configuration
 *
 * The values a server plays with when nothing is configured: each key keeps the value
 * @c QMdmmNetworking::ServerConfiguration::defaults() holds for the same key, which the
 * networking test suite compares against this one.
 */
const SessionConfiguration &SessionConfiguration::defaults()
{
    // clang-format off
    static const SessionConfiguration defaultInstance {
        std::make_pair(u"requestTimeout"_s, 20),
        std::make_pair(u"signInTimeout"_s, 5),
        std::make_pair(u"playerNumPerRoom"_s, 3),
    };
    // clang-format on

    return defaultInstance;
}

// NOLINTBEGIN(bugprone-macro-parentheses,cppcoreguidelines-macro-usage)

#define CONVERTTOTYPEINT(v) v.toInt()
#define IMPLEMENTATION_CONFIGURATION(type, valueName, ValueName, convertToType, convertToJsonValue) \
    type SessionConfiguration::valueName() const                                                    \
    {                                                                                               \
        if (contains(u"" #valueName ""_s))                                                          \
            return convertToType(value(u"" #valueName ""_s));                                       \
        return convertToType(defaults().value(u"" #valueName ""_s));                                \
    }                                                                                               \
    void SessionConfiguration::set##ValueName(type valueName)                                       \
    {                                                                                               \
        insert(u"" #valueName ""_s, convertToJsonValue(valueName));                                 \
    }

// NOLINTEND(bugprone-macro-parentheses,cppcoreguidelines-macro-usage)

IMPLEMENTATION_CONFIGURATION(int, requestTimeout, RequestTimeout, CONVERTTOTYPEINT, )
IMPLEMENTATION_CONFIGURATION(int, signInTimeout, SignInTimeout, CONVERTTOTYPEINT, )
IMPLEMENTATION_CONFIGURATION(int, playerNumPerRoom, PlayerNumPerRoom, CONVERTTOTYPEINT, )

#undef IMPLEMENTATION_CONFIGURATION
#undef CONVERTTOTYPEINT

/**
 * @brief deserialize @c QJsonValue to @c SessionConfiguration
 * @param value the value to be deserialized
 * @return if the deserialize succeeded.
 * @note It is possible to convert the value to @c QJsonObject and directly assign the value, since this class inherits @c QJsonObject, but the value check in this function will be nonexistent then.
 *
 * The value must be an object. Any absent key falls back to its default value (as returned by
 * @c defaults()), so a partial or empty object is accepted; a present key must still be valid.
 * Each value must be a whole number within the bounds the class describes: @c requestTimeout
 * @c 0 or at least 15, @c signInTimeout between 2 and 60, @c playerNumPerRoom at least 2.
 *
 * These are the same keys, with the same bounds, that
 * @c QMdmmNetworking::ServerConfiguration::deserialize() accepts from the server's own
 * configuration file. @c SessionConfiguration and that type cannot share the check -- the wire
 * type has to live in this module, which the networking one depends on -- so a case in the
 * networking test suite feeds both types the same objects and holds their answers to each other.
 */
bool SessionConfiguration::deserialize(const QJsonValue &value)
{
    if (!value.isObject())
        return false;

    const QJsonObject ob = value.toObject();
    QJsonObject result;

    // A numeric field must be a whole number: JSON numbers are doubles, so reject fractions
    // (e.g. 1.5), NaN, negatives, and values that do not fit in an int, which toInt() would
    // otherwise silently truncate or wrap.
    const auto parseNonNegativeInt = [](const QJsonValue &v, int *out) {
        if (!v.isDouble())
            return false;

        const double d = v.toDouble();
        if (d != std::floor(d) || d < 0.0 || d > static_cast<double>(std::numeric_limits<int>::max()))
            return false;

        *out = static_cast<int>(d);
        return true;
    };

    // requestTimeout: 0 (no deadline) or at least 15 seconds. A deadline shorter than that is
    // shorter than a peer is given to think in, so it would give up on honest play rather than
    // on a peer that has stopped answering; 0 is how "no deadline" is spelled, and a client
    // that shows a countdown has to be able to tell a deadline from no deadline.
    {
        int parsed = 0;
        if (ob.contains(u"requestTimeout"_s)) {
            if (!parseNonNegativeInt(ob.value(u"requestTimeout"_s), &parsed))
                return false;
            if (parsed != 0 && parsed < 15)
                return false;
            result.insert(u"requestTimeout"_s, parsed);
        }
    }

    // signInTimeout: between 2 and 60 seconds. The upper bound is what keeps a peer that
    // connects and never signs in from holding a port and the memory behind it for longer than
    // a handshake could plausibly take; the lower bound only has to outlast the slowest honest
    // handshake, since a deadline shorter than that would give up on a client that is merely
    // slow rather than on one that is never going to sign in at all.
    {
        int parsed = 0;
        if (ob.contains(u"signInTimeout"_s)) {
            if (!parseNonNegativeInt(ob.value(u"signInTimeout"_s), &parsed))
                return false;
            if (parsed < 2 || parsed > 60)
                return false;
            result.insert(u"signInTimeout"_s, parsed);
        }
    }

    // playerNumPerRoom: at least 2, since a game needs two players to be a game.
    {
        int parsed = 0;
        if (ob.contains(u"playerNumPerRoom"_s)) {
            if (!parseNonNegativeInt(ob.value(u"playerNumPerRoom"_s), &parsed))
                return false;
            if (parsed < 2)
                return false;
            result.insert(u"playerNumPerRoom"_s, parsed);
        }
    }

    *this = std::move(result);
    return true;
}

#ifndef DOXYGEN
} // namespace v0
#endif

} // namespace QMdmmCore
