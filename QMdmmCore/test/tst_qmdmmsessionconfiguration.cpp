#include "test.h"

#include <QMdmmCore/QMdmmSessionConfiguration>

#include <QJsonObject>
#include <QTest>

#include <limits>

using namespace Qt::StringLiterals;

// NOLINTBEGIN
// Exempt from clang-tidy by policy; see AGENTS.md.

using namespace QMdmmCore;

class tst_QMdmmSessionConfiguration : public QObject
{
    Q_OBJECT

public:
    Q_INVOKABLE tst_QMdmmSessionConfiguration() = default;

private slots:

#define TEST_CONFIGURATION(valueName, ValueName, defaultValue, value)  \
    void QMdmmSessionConfiguration##valueName()                        \
    {                                                                  \
        {                                                              \
            SessionConfiguration c;                                    \
            QCOMPARE(c.valueName(), (defaultValue));                   \
        }                                                              \
        {                                                              \
            SessionConfiguration c = SessionConfiguration::defaults(); \
            QCOMPARE(c.valueName(), (defaultValue));                   \
            c.set##ValueName(value);                                   \
            QCOMPARE(c.valueName(), (value));                          \
        }                                                              \
    }

    TEST_CONFIGURATION(requestTimeout, RequestTimeout, 20, 45)
    TEST_CONFIGURATION(signInTimeout, SignInTimeout, 5, 30)
    TEST_CONFIGURATION(playerNumPerRoom, PlayerNumPerRoom, 3, 6)

#undef TEST_CONFIGURATION

    void QMdmmSessionConfigurationdeserialize_data()
    {
        QTest::addColumn<QJsonValue>("value");
        QTest::addColumn<bool>("result");

        struct ConfigurationTestTriplet
        {
            QString key;
            QJsonValue validValue;
            QJsonValue invalidValue;
        };

        static const QList<ConfigurationTestTriplet> testTriplets {
            {u"requestTimeout"_s, 20, u"what?"_s},
            {u"signInTimeout"_s, 5, u"what?"_s},
            {u"playerNumPerRoom"_s, 3, u"what?"_s},
        };

        QJsonObject ob;

        for (const ConfigurationTestTriplet &t : std::as_const(testTriplets)) {
            ob.insert(t.key, t.invalidValue);
            QTest::newRow((t.key + u"-invalid"_s).toUtf8().constData()) << QJsonValue(ob) << false;
            ob.insert(t.key, t.validValue);
        }

        QTest::newRow("valid") << QJsonValue(ob) << true;
        QTest::newRow("notObject") << QJsonValue(QJsonValue::Null) << false;

        // Value-level validation (defensive programming): a value must be a whole number, so a
        // negative, a fraction and NaN are all refused, one row per shape.
        {
            QJsonObject negativeOb = ob;
            negativeOb.insert(u"requestTimeout"_s, -1);
            QTest::newRow("negative") << QJsonValue(negativeOb) << false;
        }
        {
            QJsonObject fractionOb = ob;
            fractionOb.insert(u"signInTimeout"_s, 1.5);
            QTest::newRow("fraction") << QJsonValue(fractionOb) << false;
        }
        {
            QJsonObject nanOb = ob;
            nanOb.insert(u"playerNumPerRoom"_s, std::numeric_limits<double>::quiet_NaN());
            QTest::newRow("nan") << QJsonValue(nanOb) << false;
        }

        // Each value has bounds of its own, and each bound is checked for what it refuses as
        // well as for what it accepts: a bound that has gone missing accepts what it should
        // refuse, and one that has crept inward refuses an honest configuration. The rows are
        // the edges and one value inside them.
        struct ValueProbe
        {
            QString key;
            QList<std::pair<int, bool>> candidates;
        };

        static const QList<ValueProbe> probes {
            {u"requestTimeout"_s, {{0, true}, {14, false}, {15, true}, {86400, true}}},
            {u"signInTimeout"_s, {{1, false}, {2, true}, {60, true}, {61, false}}},
            {u"playerNumPerRoom"_s, {{1, false}, {2, true}, {12, true}}},
        };

        for (const ValueProbe &probe : std::as_const(probes)) {
            for (const std::pair<int, bool> &candidate : probe.candidates) {
                const QJsonObject probeOb {
                    {probe.key, candidate.first},
                };
                QTest::newRow(u"%1:%2"_s.arg(probe.key).arg(candidate.first).toUtf8().constData()) << QJsonValue(probeOb) << candidate.second;
            }
        }
    }
    void QMdmmSessionConfigurationdeserialize()
    {
        QFETCH(QJsonValue, value);
        QFETCH(bool, result);

        SessionConfiguration conf;
        bool r = conf.deserialize(value);
        QCOMPARE(r, result);
        if (r) {
            QCOMPARE(QJsonValue(QJsonObject(conf)), value);
        }
    }

    void QMdmmSessionConfigurationdeserializeAbsentKeysFallBackToDefaults()
    {
        // An empty object is a valid configuration: every absent key falls back to its default
        // value, and the deserialization does not materialize the absent keys.
        const QJsonObject emptyOb;
        SessionConfiguration conf;
        QVERIFY(conf.deserialize(QJsonValue(emptyOb)));
        QCOMPARE(QJsonValue(QJsonObject(conf)), QJsonValue(emptyOb));

        const SessionConfiguration &defaults = SessionConfiguration::defaults();
        QCOMPARE(conf.requestTimeout(), defaults.requestTimeout());
        QCOMPARE(conf.signInTimeout(), defaults.signInTimeout());
        QCOMPARE(conf.playerNumPerRoom(), defaults.playerNumPerRoom());
    }

    void QMdmmSessionConfigurationdeserializePresentKeysWinOverDefaults()
    {
        // Present keys take effect, absent ones still fall back to their default value.
        const QJsonObject partialOb {
            {u"requestTimeout"_s, 45},
        };

        SessionConfiguration conf;
        QVERIFY(conf.deserialize(QJsonValue(partialOb)));
        QCOMPARE(QJsonValue(QJsonObject(conf)), QJsonValue(partialOb));

        QCOMPARE(conf.requestTimeout(), 45);

        const SessionConfiguration &defaults = SessionConfiguration::defaults();
        QCOMPARE(conf.signInTimeout(), defaults.signInTimeout());
        QCOMPARE(conf.playerNumPerRoom(), defaults.playerNumPerRoom());
    }
};

namespace {
// Not _a: the void ** parameter moc gives the qt_static_metacall() it generates is named _a,
// and MSVC's /W4 reports that parameter as hiding this global (C4459).
RegisterTestObject<tst_QMdmmSessionConfiguration> _;
} // namespace
#include "tst_qmdmmsessionconfiguration.moc"

// NOLINTEND
