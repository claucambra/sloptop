/*
 * SPDX-FileCopyrightText: 2025 Nextcloud GmbH and Nextcloud contributors
 * SPDX-License-Identifier: CC0-1.0
 *
 * This software is in the public domain, furnished "as is", without technical
 * support, and with no warranty, express or implied, as to its usefulness for
 * any purpose.
 */

#include <QApplication>
#include <QScopeGuard>
#include <QtTest>
#include <QTemporaryDir>

#include <algorithm>
#include <utility>

#include "accountstate.h"
#include "common/vfs.h"
#include "folder.h"

#include "account.h"
#include "accountmanager.h"
#include "logger.h"
#include "progressdispatcher.h"
#include "theme.h"

using namespace Qt::StringLiterals;

using namespace OCC;

class TestFolder: public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        OCC::Logger::instance()->setLogFlush(true);
        OCC::Logger::instance()->setLogDebug(true);

        QStandardPaths::setTestModeEnabled(true);
    }

#ifdef Q_OS_MACOS
    void test_reauthorizationPathMatching()
    {
        const auto composedPath = u"/Users/test/sciebo - \u00DCser, Name (user@example.org)@sciebo.example.org/"_s;
        const auto decomposedPath = u"/Users/test/sciebo - U\u0308ser, Name (user@example.org)@sciebo.example.org"_s;

        QVERIFY(FolderDefinition::localPathsMatch(composedPath, composedPath));
        QVERIFY(FolderDefinition::localPathsMatch(composedPath, decomposedPath));
        QVERIFY(FolderDefinition::localPathsMatch(decomposedPath, composedPath));
        QVERIFY(!FolderDefinition::localPathsMatch(composedPath, decomposedPath + u"-other"_s));
        QVERIFY(!FolderDefinition::localPathsMatch(composedPath, decomposedPath.toLower()));
    }
#endif

    void test_sidebarDisplayName()
    {
        const auto createAccount = [](const QString &url, const QString &displayName) -> AccountState * {
            auto account = Account::create();
            account->setUrl(QUrl(url));
            account->setDavDisplayName(displayName);
            return AccountManager::instance()->addAccount(account);
        };

        const auto createFolder = [](AccountState * const accountState, const QString &targetPath, const QString &alias) -> Folder {
            FolderDefinition definition;
            definition.localPath = QTemporaryDir().path(); // for these tests the local folder path doesn't matter
            definition.targetPath = targetPath; // also known as the remote path
            definition.alias = alias;

            return Folder(definition, accountState, createVfsFromPlugin(Vfs::Off));
        };

        const auto appName = Theme::instance()->appNameGUI();

        // at this stage only one account is created
        const auto account1 = createAccount("http://admin:admin@nextcloud.local"_L1, "Admin"_L1);
        QVERIFY(account1);

        // when syncing the root folder it should return the (branded) app name
        auto folder1 = createFolder(account1, "/"_L1, "1"_L1);
        QCOMPARE(folder1.sidebarDisplayName(), appName);

        // when syncing subfolders it should return the remote folder path without the leading slash
        auto folder2 = createFolder(account1, "/Documents"_L1, "2"_L1);
        QCOMPARE(folder2.sidebarDisplayName(), "Documents"_L1);
        auto folder3 = createFolder(account1, "/Photos/to_sort"_L1, "3"_L1);
        QCOMPARE(folder3.sidebarDisplayName(), "Photos/to_sort"_L1);

        // so far we only had one account, let's add another one!
        const auto account2 = createAccount("http://testuser:testuser@stable31.local"_L1, "Test user"_L1);
        const auto folder4 = createFolder(account2, "/"_L1, "1"_L1);

        const auto expectedSuffixAccount1 = " - nextcloud.local - Admin"_L1;
        const auto expectedSuffixAccount2 = " - stable31.local - Test user"_L1;

        // now the account-specific suffixes should be added
        QCOMPARE(folder1.sidebarDisplayName(), appName + expectedSuffixAccount1);
        QCOMPARE(folder2.sidebarDisplayName(), "Documents"_L1 + expectedSuffixAccount1);
        QCOMPARE(folder3.sidebarDisplayName(), "Photos/to_sort"_L1 + expectedSuffixAccount1);
        QCOMPARE(folder4.sidebarDisplayName(), appName + expectedSuffixAccount2);
    }

    void test_hydrationFailureBurstDoesNotOpenWindows()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        auto account = Account::create();
        account->setUrl(QUrl(u"https://example.invalid"_s));
        auto *accountState = AccountManager::instance()->addAccount(account);
        QVERIFY(accountState);

        FolderDefinition definition;
        // The nonexistent child keeps Folder construction from starting a VFS provider.
        definition.localPath = tempDir.filePath(u"unused"_s);
        definition.targetPath = u"/"_s;
        definition.alias = u"hydration-failure-test"_s;
        definition.virtualFilesMode = Vfs::Off;
        auto vfs = createVfsFromPlugin(Vfs::Off);
        QVERIFY(vfs);
        Folder folder(definition, accountState, std::move(vfs));

        const auto existingWindows = QApplication::topLevelWidgets();
        const auto closeUnexpectedWindows = qScopeGuard([&existingWindows] {
            for (auto *window : QApplication::topLevelWidgets()) {
                if (!existingWindows.contains(window)) {
                    window->close();
                }
            }
        });
        QSignalSpy focusChanges(qGuiApp, &QGuiApplication::focusWindowChanged);
        QVERIFY(focusChanges.isValid());

        auto *dispatcher = ProgressDispatcher::instance();
        QSignalSpy fileErrors(dispatcher, &ProgressDispatcher::addErrorToGui);
        QVERIFY(fileErrors.isValid());
        const auto initialErrorCount = folder.syncResult().errorStrings().size();

        const auto firstFile = u"first/desktop.ini"_s;
        const auto secondFile = u"second/desktop.ini"_s;
        const auto firstError = u"synthetic missing file"_s;
        const auto firstRetryError = u"synthetic retry unavailable"_s;
        const auto secondError = u"synthetic service unavailable"_s;
        for (int attempt = 0; attempt < 8; ++attempt) {
            const auto retryError = attempt == 0 ? firstError : firstRetryError;
            QVERIFY(QMetaObject::invokeMethod(&folder, "slotHydrationFailed", Qt::DirectConnection,
                Q_ARG(int, 203), Q_ARG(int, 404), Q_ARG(QString, retryError), Q_ARG(QString, firstFile)));
            QVERIFY(QMetaObject::invokeMethod(&folder, "slotHydrationFailed", Qt::DirectConnection,
                Q_ARG(int, 403), Q_ARG(int, 503), Q_ARG(QString, secondError), Q_ARG(QString, secondFile)));
        }
        // The hydration slot, its Activity signal, and QWidget visibility are synchronous here.
        // Do not run pending account connection checks for the credential-free fixture
        // accounts in this test and the sidebar test.

        const auto windows = QApplication::topLevelWidgets();
        QVERIFY(std::ranges::none_of(windows, [&existingWindows](QWidget *window) {
            return window->isVisible() && !existingWindows.contains(window);
        }));
        QVERIFY(focusChanges.isEmpty());
        QCOMPARE(folder.syncResult().status(), SyncResult::Error);

        QCOMPARE(folder.syncResult().errorStrings().size(), initialErrorCount + 1);
        const auto hasActivityDetails = [&fileErrors, &definition](
                                            const QString &file, int code, int httpStatus, const QString &error) {
            return std::ranges::any_of(fileErrors, [&](const QList<QVariant> &event) {
                const auto details = event.at(2).toString();
                return event.at(0).toString() == definition.alias
                    && event.at(1).value<SyncFileItem::Status>() == SyncFileItem::NormalError
                    && event.at(3).toString() == file
                    && event.at(4).value<ErrorCategory>() == ErrorCategory::VirtualFileDownload
                    && details.contains(QString::number(code))
                    && details.contains(QString::number(httpStatus))
                    && details.contains(error);
            });
        };
        QVERIFY(hasActivityDetails(firstFile, 203, 404, firstError));
        QVERIFY(hasActivityDetails(firstFile, 203, 404, firstRetryError));
        QVERIFY(hasActivityDetails(secondFile, 403, 503, secondError));
    }

};

QTEST_MAIN(TestFolder)
#include "testfolder.moc"
