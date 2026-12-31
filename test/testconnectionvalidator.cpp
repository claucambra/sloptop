/*
 * SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "account.h"
#include "gui/connectionvalidator.h"
#include "gui/localnetworkpermission.h"
#include "testhelper.h"
#include "syncenginetestutils.h"

#include <QScopeGuard>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTest>

using namespace OCC;

namespace OCC {

class ConnectionValidatorTestAccess
{
public:
    static void setLocalNetworkPermissionDenied(ConnectionValidator &validator, bool denied)
    {
        validator._localNetworkPermissionCheck = [denied](const QUrl &, QObject *, std::function<void(bool)> callback) {
            callback(denied);
        };
    }

    static void checkServerCapabilities(ConnectionValidator &validator)
    {
        validator.checkServerCapabilities();
    }

    static void reportTimeout(ConnectionValidator &validator, const QUrl &url)
    {
        validator.slotJobTimeout(url);
    }
};

}

class TestConnectionValidator : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        QStandardPaths::setTestModeEnabled(true);
    }

    void capabilitiesResponse_data()
    {
        QTest::addColumn<bool>("cachedCapabilities");
        QTest::addColumn<bool>("failedRequest");
        QTest::newRow("failure without cached capabilities") << false << true;
        QTest::newRow("failure with cached capabilities") << true << true;
        QTest::newRow("successful empty capabilities") << true << false;
    }

    void capabilitiesResponse()
    {
        QFETCH(bool, cachedCapabilities);
        QFETCH(bool, failedRequest);

        const auto account = Account::create();
        account->setUrl(QUrl(QStringLiteral("https://cloud.example")));
        auto *const qnam = new FakeQNAM(FileInfo{});
        account->setCredentials(new FakeCredentials(qnam));
        constexpr qint64 cachedMaxChunkSize = 123456;
        const auto expectedMaxChunkSize = cachedCapabilities ? cachedMaxChunkSize : 0;
        if (cachedCapabilities) {
            const QVariantMap chunkedUpload{{QStringLiteral("max_size"), cachedMaxChunkSize}};
            const QVariantMap fileCapabilities{{QStringLiteral("chunked_upload"), chunkedUpload}};
            account->setCapabilities({{QStringLiteral("files"), fileCapabilities}});
        }
        QCOMPARE(account->capabilities().maxChunkSize(), expectedMaxChunkSize);

        int capabilitiesRequests = 0;
        int termsRequests = 0;
        int unexpectedRequests = 0;
        const auto clearOverride = qScopeGuard([qnam] { qnam->setOverride({}); });
        qnam->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (request.url().path().endsWith(QLatin1String("/ocs/v1.php/cloud/capabilities"))) {
                ++capabilitiesRequests;
                if (failedRequest) {
                    auto *reply = new FakeErrorReply(op, request, qnam, 0);
                    reply->setError(QNetworkReply::UnknownNetworkError, QStringLiteral("Fake network error"));
                    return reply;
                }
                const auto response = QByteArrayLiteral(R"({"ocs":{"meta":{"statuscode":100},"data":{"capabilities":{}}}})");
                return new FakePayloadReply(op, request, response, qnam);
            }

            if (request.url().path().endsWith(QLatin1String("/ocs/v2.php/apps/terms_of_service/terms"))) {
                ++termsRequests;
            } else {
                ++unexpectedRequests;
            }
            // Never advance to fetching user info or initialising encryption in this test.
            return new FakePayloadReply(op, request, QByteArray(), 60000, qnam);
        });

        const auto accountState = AccountStatePtr(new FakeAccountState(account));
        QObject validatorOwner;
        auto *const validator = new ConnectionValidator(accountState, {}, &validatorOwner);
        QSignalSpy resultSpy(validator, &ConnectionValidator::connectionResult);
        QSignalSpy capabilitiesSpy(account.data(), &Account::capabilitiesChanged);

        ConnectionValidatorTestAccess::checkServerCapabilities(*validator);
        QTRY_VERIFY(!resultSpy.isEmpty() || !capabilitiesSpy.isEmpty());
        QCOMPARE(capabilitiesRequests, 1);
        QCOMPARE(unexpectedRequests, 0);

        if (failedRequest) {
            QCOMPARE(resultSpy.count(), 1);
            const auto result = resultSpy.takeFirst();
            QCOMPARE(result.at(0).value<ConnectionValidator::Status>(), ConnectionValidator::Timeout);
            QVERIFY(!result.at(1).toStringList().isEmpty());
            QCOMPARE(capabilitiesSpy.count(), 0);
            QCOMPARE(account->capabilities().maxChunkSize(), expectedMaxChunkSize);
            QCOMPARE(termsRequests, 0);
        } else {
            QCOMPARE(capabilitiesSpy.count(), 1);
            QCOMPARE(account->capabilities().maxChunkSize(), qint64(0));
            QCOMPARE(termsRequests, 1);
            QVERIFY(resultSpy.isEmpty());
        }
    }

    void localNetworkPermissionFailureReplacesTimeout()
    {
        const auto account = Account::create();
        account->setUrl(QUrl(QStringLiteral("https://cloud.example")));
        const auto accountState = AccountStatePtr(new FakeAccountState(account));
        ConnectionValidator validator(accountState, {});
        ConnectionValidatorTestAccess::setLocalNetworkPermissionDenied(validator, true);
        QSignalSpy resultSpy(&validator, &ConnectionValidator::connectionResult);

        ConnectionValidatorTestAccess::reportTimeout(validator, account->url());

        QCOMPARE(resultSpy.count(), 1);
        const auto result = resultSpy.takeFirst();
        QCOMPARE(result.at(0).value<ConnectionValidator::Status>(), ConnectionValidator::Timeout);
        QCOMPARE(result.at(1).toStringList(), QStringList({LocalNetworkPermission::deniedError()}));
    }
};

QTEST_MAIN(TestConnectionValidator)
#include "testconnectionvalidator.moc"
