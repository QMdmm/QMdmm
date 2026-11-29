// SPDX-License-Identifier: AGPL-3.0-or-later

#ifndef QMDMMSESSIONCONFIGURATION_H
#define QMDMMSESSIONCONFIGURATION_H

#include "qmdmmcoreglobal.h"

#include <QJsonObject>

QMDMM_EXPORT_NAME(QMdmmSessionConfiguration)

namespace QMdmmCore {

#ifndef DOXYGEN
namespace v0 {
#endif

class QMDMMCORE_EXPORT SessionConfiguration final : public QJsonObject
{
    Q_GADGET

    Q_PROPERTY(int requestTimeout READ requestTimeout WRITE setRequestTimeout DESIGNABLE false FINAL)
    Q_PROPERTY(int signInTimeout READ signInTimeout WRITE setSignInTimeout DESIGNABLE false FINAL)
    Q_PROPERTY(int playerNumPerRoom READ playerNumPerRoom WRITE setPlayerNumPerRoom DESIGNABLE false FINAL)

public:
    // The enclosing class carries QMDMMCORE_EXPORT, which is what exports this one; MSVC rejects the second marking (C2487).
    static const SessionConfiguration &defaults();

#ifdef Q_MOC_RUN
    Q_INVOKABLE QMdmmSessionConfiguration();
    Q_INVOKABLE QMdmmSessionConfiguration(const QMdmmSessionConfiguration &);
#else
    using QJsonObject::QJsonObject;
#endif

    [[nodiscard]] int requestTimeout() const;
    void setRequestTimeout(int requestTimeout);
    [[nodiscard]] int signInTimeout() const;
    void setSignInTimeout(int signInTimeout);
    [[nodiscard]] int playerNumPerRoom() const;
    void setPlayerNumPerRoom(int playerNumPerRoom);

    bool deserialize(const QJsonValue &value);

#ifndef DOXYGEN
private:
    using QJsonObject::operator=;
#endif
};

#ifndef DOXYGEN
} // namespace v0
inline namespace v1 {
using v0::SessionConfiguration;
} // namespace v1
#endif

} // namespace QMdmmCore

#endif // QMDMMSESSIONCONFIGURATION_H
