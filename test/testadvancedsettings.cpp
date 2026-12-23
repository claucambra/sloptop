/*
 * SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "advancedsettings.h"

#include "account.h"
#include "accountmanager.h"
#include "configfile.h"
#include "logger.h"
#include "syncenginetestutils.h"

#include <KZip>

#include <QAbstractButton>
#include <QApplication>
#include <QDir>
#include <QFile>
#include <QMessageBox>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>

using namespace Qt::StringLiterals;

namespace OCC
{

class AdvancedSettingsTestAccess
{
public:
    static void setDebugArchiveLocationPicker(AdvancedSettings &settings, AdvancedSettings::DebugArchiveLocationPicker picker)
    {
        settings._debugArchiveLocationPicker = std::move(picker);
    }
};

}

using namespace OCC;

class TestAdvancedSettings : public QObject
{
    Q_OBJECT

    QTemporaryDir _configDir;
    QTemporaryDir _temporaryLogRoot;

    // Closes the next modal dialog once the event loop runs, so a message box cannot block the test.
    void closeNextModalDialog(bool &dialogShown)
    {
        QMetaObject::invokeMethod(
            this,
            [&dialogShown] {
                if (const auto dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget())) {
                    dialogShown = true;
                    dialog->accept();
                }
            },
            Qt::QueuedConnection);
    }

    static void clickCreateDebugArchive(AdvancedSettings &settings)
    {
        const auto button = settings.findChild<QAbstractButton *>(u"debugArchiveButton"_s);
        QVERIFY(button);
        button->click();
    }

private Q_SLOTS:
    void initTestCase()
    {
        Q_INIT_RESOURCE(resources);
        QStandardPaths::setTestModeEnabled(true);
        QCoreApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
        QVERIFY(_configDir.isValid());
        ConfigFile::setConfDir(_configDir.path());
        QVERIFY(_temporaryLogRoot.isValid());
        QVERIFY(qputenv("TMPDIR", QFile::encodeName(_temporaryLogRoot.path())));
        QVERIFY(qputenv("TMP", QFile::encodeName(_temporaryLogRoot.path())));
        QCOMPARE(QDir::temp().canonicalPath(), QDir(_temporaryLogRoot.path()).canonicalPath());
    }

    void keepsPollIntervalVisibleForMixedAccounts()
    {
        const auto manager = AccountManager::instance();
        QVERIFY(manager->accounts().isEmpty());
        AdvancedSettings settings;
        const auto interval = settings.findChild<QWidget *>(u"horizontalLayoutWidget_remotePollInterval"_s);
        const auto separator = settings.findChild<QWidget *>(u"remotePollIntervalSeparator"_s);
        QVERIFY(interval);
        QVERIFY(separator);
        QVERIFY(!interval->isHidden());
        QVERIFY(!separator->isHidden());

        const auto makeAccount = [](const QString &host) {
            const auto network = new FakeQNAM({});
            network->setOverride([network](QNetworkAccessManager::Operation operation, const QNetworkRequest &request, QIODevice *) {
                return new FakeErrorReply(operation, request, network, 503);
            });
            const auto account = Account::create();
            account->setUrl(QUrl(u"https://"_s + host));
            account->setDavUser(u"alice"_s);
            account->setCredentials(new FakeCredentials(network));
            return account;
        };

        auto *polling = manager->addAccount(makeAccount(u"polling.example.invalid"_s));
        const auto removePolling = qScopeGuard([manager, &polling] {
            if (polling) {
                manager->removeAccountState(polling);
            }
        });
        QVERIFY(polling);
        QVERIFY(!interval->isHidden());
        QVERIFY(!separator->isHidden());

        const auto pushAccount = makeAccount(u"push.example.invalid"_s);
        pushAccount->setCapabilities({{u"notify_push"_s, QVariantMap{{u"type"_s, QStringList{u"files"_s}}}}});
        QVERIFY(pushAccount->capabilities().availablePushNotifications().testFlag(PushNotificationType::Files));
        auto *push = manager->addAccount(pushAccount);
        const auto removePush = qScopeGuard([manager, &push] {
            if (push) {
                manager->removeAccountState(push);
            }
        });
        QVERIFY(push);
        QVERIFY(!interval->isHidden());
        QVERIFY(!separator->isHidden());

        manager->removeAccountState(polling);
        polling = nullptr;
        QVERIFY(interval->isHidden());
        QVERIFY(separator->isHidden());

        manager->removeAccountState(push);
        push = nullptr;
        QVERIFY(!interval->isHidden());
        QVERIFY(!separator->isHidden());
    }

    void chosenLocationReceivesTheArchive()
    {
        QTemporaryDir destinationDir;
        QVERIFY(destinationDir.isValid());
        const auto destination = destinationDir.filePath(u"debug.zip"_s);

        AdvancedSettings settings;
        AdvancedSettingsTestAccess::setDebugArchiveLocationPicker(settings, [&destination](const auto &completion) {
            completion(destination);
        });

        auto confirmationShown = false;
        closeNextModalDialog(confirmationShown);
        clickCreateDebugArchive(settings);

        QVERIFY(confirmationShown);
        KZip zip(destination);
        QVERIFY(zip.open(QIODevice::ReadOnly));
        QVERIFY(zip.directory()->entry(u"_client_parameters.txt"_s));
        QVERIFY(zip.directory()->entry(u"_client_buildinfo.txt"_s));
    }

    // Like the macOS sandbox, which grants access to the chosen file only, nothing may be created or removed next to it.
    void archiveIsWrittenWhenOnlyTheChosenFileIsWritable()
    {
        QTemporaryDir destinationDir;
        QVERIFY(destinationDir.isValid());
        const auto destination = destinationDir.filePath(u"debug.zip"_s);
        QFile existingFile(destination);
        QVERIFY(existingFile.open(QIODevice::WriteOnly));
        existingFile.close();
        QVERIFY(QFile::setPermissions(destinationDir.path(), QFileDevice::ReadOwner | QFileDevice::ExeOwner));
        const auto restorePermissions = qScopeGuard([&destinationDir] {
            QFile::setPermissions(destinationDir.path(), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        });
        if (QFile probe(destinationDir.filePath(u"probe"_s)); probe.open(QIODevice::WriteOnly)) {
            probe.remove();
            QSKIP("Directory permissions are not enforced here, for example on Windows or as root.");
        }

        AdvancedSettings settings;
        AdvancedSettingsTestAccess::setDebugArchiveLocationPicker(settings, [&destination](const auto &completion) {
            completion(destination);
        });

        auto dialogShown = false;
        closeNextModalDialog(dialogShown);
        clickCreateDebugArchive(settings);

        KZip zip(destination);
        QVERIFY(zip.open(QIODevice::ReadOnly));
        QVERIFY(zip.directory()->entry(u"_client_parameters.txt"_s));
        QCOMPARE(QDir(destinationDir.path()).entryList(QDir::Files | QDir::Hidden), QStringList{u"debug.zip"_s});
    }

    void archiveOverwrittenInTheLogFolderLeavesItselfOut()
    {
        QTemporaryDir logDir;
        QVERIFY(logDir.isValid());
        QFile logFile(logDir.filePath(u"client.log"_s));
        QVERIFY(logFile.open(QIODevice::WriteOnly));
        logFile.write("log");
        logFile.close();
        const auto destination = logDir.filePath(u"debug.zip"_s);
        QFile previousArchive(destination);
        QVERIFY(previousArchive.open(QIODevice::WriteOnly));
        previousArchive.write("previous archive");
        previousArchive.close();
        const auto previousLogDir = Logger::instance()->logDir();
        Logger::instance()->setLogDir(logDir.path());
        const auto restoreLogDir = qScopeGuard([&previousLogDir] {
            Logger::instance()->setLogDir(previousLogDir);
        });

        AdvancedSettings settings;
        AdvancedSettingsTestAccess::setDebugArchiveLocationPicker(settings, [&destination](const auto &completion) {
            completion(destination);
        });

        auto dialogShown = false;
        closeNextModalDialog(dialogShown);
        clickCreateDebugArchive(settings);

        KZip zip(destination);
        QVERIFY(zip.open(QIODevice::ReadOnly));
        QVERIFY(zip.directory()->entry(u"logs/client.log"_s));
        QVERIFY(!zip.directory()->entry(u"logs/debug.zip"_s));
    }

    void cancellingCreatesNoArchive()
    {
        QTemporaryDir destinationDir;
        QVERIFY(destinationDir.isValid());

        AdvancedSettings settings;
        AdvancedSettingsTestAccess::setDebugArchiveLocationPicker(settings, [](const auto &completion) {
            completion({});
        });

        auto dialogShown = false;
        closeNextModalDialog(dialogShown);
        clickCreateDebugArchive(settings);
        QCoreApplication::sendPostedEvents(this, QEvent::MetaCall);

        QVERIFY(!dialogShown);
        QVERIFY(QDir(destinationDir.path()).isEmpty());
    }

    void completionAfterSettingsAreGoneIsIgnored()
    {
        QTemporaryDir destinationDir;
        QVERIFY(destinationDir.isValid());
        const auto destination = destinationDir.filePath(u"debug.zip"_s);

        std::function<void(const QString &)> pendingCompletion;
        {
            AdvancedSettings settings;
            AdvancedSettingsTestAccess::setDebugArchiveLocationPicker(settings, [&pendingCompletion](auto completion) {
                pendingCompletion = std::move(completion);
            });
            clickCreateDebugArchive(settings);
        }
        QVERIFY(pendingCompletion);

        auto dialogShown = false;
        closeNextModalDialog(dialogShown);
        pendingCompletion(destination);
        QCoreApplication::sendPostedEvents(this, QEvent::MetaCall);

        QVERIFY(!dialogShown);
        QVERIFY(!QFile::exists(destination));
    }

    void archivePreservesTemporaryCapture_data()
    {
        QTest::addColumn<bool>("restoreRegularLogging");
        QTest::newRow("active temporary logging") << false;
        QTest::newRow("regular logging restored") << true;
    }

    void archivePreservesTemporaryCapture()
    {
        QFETCH(bool, restoreRegularLogging);
        constexpr int retentionHours = 24;
        QTemporaryDir destinationDir;
        QVERIFY(destinationDir.isValid());
        const auto regularLogDir = destinationDir.filePath(u"regular"_s);
        auto logger = Logger::instance();
        const auto closeLogs = qScopeGuard([logger] {
            logger->configureLogOutput({}, {}, retentionHours, false);
        });
        logger->configureLogOutput({}, regularLogDir, retentionHours, true);
        QCOMPARE(logger->logDir(), logger->temporaryFolderLogDirPath());

        const auto temporaryDir = QDir(logger->logDir());
        const auto fileName = u"capture_nextcloud.log.0"_s;
        const auto temporaryContents = QByteArray("temporary capture");
        QFile temporaryFile(temporaryDir.filePath(fileName));
        QVERIFY(temporaryFile.open(QIODevice::WriteOnly));
        QCOMPARE(temporaryFile.write(temporaryContents), temporaryContents.size());
        temporaryFile.close();

        QFile auditLog(temporaryDir.filePath(u"capture_permanent_delete.log.0"_s));
        QVERIFY(auditLog.open(QIODevice::WriteOnly));
        QVERIFY(auditLog.write("deletion audit") > 0);
        auditLog.close();

        QFile oldArchive(temporaryDir.filePath(u"old-debug.zip"_s));
        QVERIFY(oldArchive.open(QIODevice::WriteOnly));
        oldArchive.close();

        const auto regularContents = QByteArray("regular capture");
        if (restoreRegularLogging) {
            logger->configureLogOutput({}, regularLogDir, retentionHours, false);
            QCOMPARE(logger->logDir(), regularLogDir);
            QFile regularFile(QDir(regularLogDir).filePath(fileName));
            QVERIFY(regularFile.open(QIODevice::WriteOnly));
            QCOMPARE(regularFile.write(regularContents), regularContents.size());
        }

        const auto destination = destinationDir.filePath(u"debug.zip"_s);
        AdvancedSettings settings;
        AdvancedSettingsTestAccess::setDebugArchiveLocationPicker(settings, [&destination](const auto &completion) {
            completion(destination);
        });
        auto confirmationShown = false;
        closeNextModalDialog(confirmationShown);
        clickCreateDebugArchive(settings);
        QVERIFY(confirmationShown);

        KZip zip(destination);
        QVERIFY(zip.open(QIODevice::ReadOnly));
        const auto activeLog = zip.directory()->file(u"logs/"_s + fileName);
        QVERIFY(activeLog);
        QCOMPARE(activeLog->data(), restoreRegularLogging ? regularContents : temporaryContents);
        if (restoreRegularLogging) {
            const auto temporaryLog = zip.directory()->file(u"temporary-logs/"_s + fileName);
            QVERIFY(temporaryLog);
            QCOMPARE(temporaryLog->data(), temporaryContents);
            QVERIFY(zip.directory()->entry(u"temporary-logs/capture_permanent_delete.log.0"_s));
            QVERIFY(!zip.directory()->entry(u"temporary-logs/old-debug.zip"_s));
        } else {
            QVERIFY(zip.directory()->entry(u"logs/old-debug.zip"_s));
            QVERIFY(!zip.directory()->entry(u"temporary-logs"_s));
        }
    }
};

QTEST_MAIN(TestAdvancedSettings)
#include "testadvancedsettings.moc"
