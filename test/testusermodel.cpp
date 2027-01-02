/*
 * SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "account.h"
#include "accountmanager.h"
#include "activitylistmodeltestutils.h"
#include "configfile.h"
#include "foldermantestutils.h"
#include "syncenginetestutils.h"
#include "systray.h"
#include "testhelper.h"
#include "tray/usermodel.h"

#include <QApplication>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>
#include <QSignalSpy>

using namespace OCC;
using namespace Qt::StringLiterals;

class TestUserModel : public QObject
{
    Q_OBJECT

    QTemporaryDir _configDir;
    FolderManTestHelper _folderManHelper;
    AccountState *_accountState = nullptr;

private Q_SLOTS:
    void initTestCase()
    {
        Q_INIT_RESOURCE(resources);
        Q_INIT_RESOURCE(theme);
        QStandardPaths::setTestModeEnabled(true);
        QVERIFY(_configDir.isValid());
        ConfigFile::setConfDir(_configDir.path());
        Systray::instance()->create();
        auto account = Account::create();
        account->setUrl(QUrl(u"https://cloud.example.com"_s));
        account->setDavUser(u"alice"_s);
        account->setCapabilities({{u"activity"_s, QVariantMap{}}});
        const auto network = new FakeQNAM({});
        network->setOverride([network](QNetworkAccessManager::Operation operation, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            return new FakeErrorReply(operation, request, network, 404);
        });
        account->setCredentials(new FakeCredentials(network));
        _accountState = AccountManager::instance()->addAccount(account);
        QVERIFY(_accountState);
        Q_EMIT AccountManager::instance()->accountListInitialized();
        QCOMPARE(UserModel::instance()->rowCount(), 1);
    }

    void cleanupTestCase()
    {
        AccountManager::instance()->removeAccountState(_accountState);
        _accountState = nullptr;
    }

#ifndef Q_OS_MACOS
    void removedFolderClearsOnlyItsPendingConflicts()
    {
        const QTemporaryDir firstRoot;
        const QTemporaryDir secondRoot;
        QVERIFY(firstRoot.isValid());
        QVERIFY(secondRoot.isValid());

        const auto folderMan = FolderMan::instance();
        auto firstDefinition = folderDefinition(firstRoot.path());
        firstDefinition.paused = true;
        auto firstFolder = folderMan->addFolder(_accountState, firstDefinition);
        QVERIFY(firstFolder);
        const auto removeFirst = qScopeGuard([&] {
            if (firstFolder) {
                folderMan->removeFolder(firstFolder);
            }
        });
        auto secondDefinition = folderDefinition(secondRoot.path());
        secondDefinition.paused = true;
        auto secondFolder = folderMan->addFolder(_accountState, secondDefinition);
        QVERIFY(secondFolder);
        const auto removeSecond = qScopeGuard([&] {
            if (secondFolder) {
                folderMan->removeFolder(secondFolder);
            }
        });

        const auto user = UserModel::instance()->findUserForAccount(_accountState);
        QVERIFY(user);
        const auto model = user->getActivityModel();
        const auto accountName = _accountState->account()->displayName();
        auto firstConflict = ActivityListModelTestUtils::exampleSyncFileItemActivity(accountName, {}, 101);
        firstConflict._folder = firstFolder->alias();
        firstConflict._syncFileItemStatus = SyncFileItem::Conflict;
        // Conflicts at the same relative path in separate folders can have the same ID.
        auto secondConflict = firstConflict;
        secondConflict._folder = secondFolder->alias();
        auto history = ActivityListModelTestUtils::exampleSyncFileItemActivity(accountName, {}, 102);
        history._folder = firstConflict._folder;
        const auto removeFixtureActivities = qScopeGuard([&] {
            model->removeActivitiesFromActivityList({firstConflict, secondConflict, history});
        });

        model->addErrorToActivityList(firstConflict, ActivityListModel::ErrorType::SyncError);
        model->addErrorToActivityList(secondConflict, ActivityListModel::ErrorType::SyncError);
        model->addSyncFileItemToActivityList(history);
        QCOMPARE(model->allConflicts().size(), 2);
        const auto conflictsTitle = User::tr("Sync conflicts");
        const auto alertTitle = [user] { return user->accountAlert().value(u"title"_s).toString(); };
        QCOMPARE(alertTitle(), conflictsTitle);

        folderMan->removeFolder(firstFolder);
        firstFolder = nullptr;
        const auto remainingConflicts = model->allConflicts();
        QCOMPARE(remainingConflicts.size(), 1);
        QCOMPARE(remainingConflicts.first()._folder, secondConflict._folder);
        QCOMPARE(alertTitle(), conflictsTitle);

        folderMan->removeFolder(secondFolder);
        secondFolder = nullptr;
        QVERIFY(model->allConflicts().isEmpty());
        QVERIFY(!model->hasSyncConflicts());
        QVERIFY(alertTitle() != conflictsTitle);
        QVERIFY(model->activityList().contains(history));
    }
#endif

    void accountAlertTracksIssueChangesAndClearing()
    {
        const auto user = UserModel::instance()->findUserForAccount(_accountState);
        QVERIFY(user);
        const auto model = user->getActivityModel();
        const auto accountName = _accountState->account()->displayName();

        auto success = ActivityListModelTestUtils::exampleSyncFileItemActivity(accountName, {}, 10001);
        auto warning = ActivityListModelTestUtils::exampleSyncFileItemActivity(accountName, {}, 10002);
        warning._syncFileItemStatus = SyncFileItem::SoftError;
        auto error = ActivityListModelTestUtils::exampleSyncFileItemActivity(accountName, {}, 10003);
        error._syncFileItemStatus = SyncFileItem::NormalError;
        const auto summary = ActivityListModelTestUtils::exampleSyncResultErrorActivity(accountName, 10004);
        const auto cleanupActivities = qScopeGuard([&] {
            model->removeActivitiesFromActivityList({success, warning, error, summary});
        });

        const auto alertTitle = [user] { return user->accountAlert().value(u"title"_s).toString(); };
        const auto warningTitle = QCoreApplication::translate("OCC::SyncStatusSummary", "Some files could not be synced!");
        const auto errorTitle = QCoreApplication::translate("OCC::SyncStatusSummary", "Some files couldn't be synced!");

        QVERIFY(user->accountAlert().isEmpty());
        model->addSyncFileItemToActivityList(success);
        QVERIFY(user->accountAlert().isEmpty());

        model->addSyncFileItemToActivityList(warning);
        QCOMPARE(alertTitle(), warningTitle);
        model->addSyncFileItemToActivityList(error);
        QCOMPARE(alertTitle(), errorTitle);
        model->removeActivityFromActivityList(error);
        QCOMPARE(alertTitle(), warningTitle);

        model->addSyncFileItemToActivityList(summary);
        QCOMPARE(alertTitle(), errorTitle);
        model->removeActivityFromActivityList(summary);
        QCOMPARE(alertTitle(), warningTitle);
        model->removeActivityFromActivityList(warning);
        QVERIFY(user->accountAlert().isEmpty());

        model->addSyncFileItemToActivityList(summary);
        QCOMPARE(alertTitle(), errorTitle);
        model->slotRemoveAccount();
        QVERIFY(user->accountAlert().isEmpty());
    }

    void ignoredFileItemDoesNotRaiseAccountAlert()
    {
        auto user = UserModel::instance()->findUserForAccount(_accountState);
        QVERIFY(user);
        const auto modelIndex = UserModel::instance()->index(0);
        QVERIFY(UserModel::instance()->data(modelIndex, UserModel::AccountAlertRole).toMap().isEmpty());

        user->getActivityModel()->addSyncFileItemToActivityList(ActivityListModelTestUtils::exampleFileIgnoredActivity(u"alice"_s));
        QVERIFY(!user->getActivityModel()->activityList().isEmpty());
        QVERIFY(UserModel::instance()->data(modelIndex, UserModel::AccountAlertRole).toMap().isEmpty());

        auto softErrorActivity = Activity{};
        softErrorActivity._id = 99;
        softErrorActivity._type = Activity::SyncFileItemType;
        softErrorActivity._syncFileItemStatus = SyncFileItem::SoftError;
        softErrorActivity._dateTime = QDateTime::currentDateTime();
        softErrorActivity._subject = u"Sample soft error"_s;
        softErrorActivity._accName = u"alice"_s;
        softErrorActivity._folder = u"thingy"_s;
        user->getActivityModel()->addSyncFileItemToActivityList(softErrorActivity);

        const auto alert = UserModel::instance()->data(modelIndex, UserModel::AccountAlertRole).toMap();
        QCOMPARE(alert.value(QStringLiteral("title")).toString(), QCoreApplication::translate("OCC::SyncStatusSummary", "Some files could not be synced!"));
    }

    void remembersDifferentAccountSelectedAtSameRow()
    {
        const auto model = UserModel::instance();
        const auto row = model->currentUserId();
        const auto user = model->currentUser();
        QVERIFY(user);
        const auto accountId = user->account()->id().toUInt();
        const auto removedAccountId = accountId == 0 ? 1u : 0u;
        ConfigFile config;
        config.setLastSelectedAccount(removedAccountId);
        QCOMPARE(config.lastSelectedAccount(), removedAccountId);

        // Removing the selected row leaves the new occupant at that index not yet selected.
        user->setCurrentUser(false);
        QSignalSpy selectionChanged(model, &UserModel::currentUserChanged);
        model->setCurrentUserId(row);

        QCOMPARE(model->currentUserId(), row);
        QVERIFY(user->isCurrentUser());
        QCOMPARE(config.lastSelectedAccount(), accountId);
        QCOMPARE(selectionChanged.count(), 1);

        model->setCurrentUserId(row);
        QCOMPARE(selectionChanged.count(), 1);
    }
};

QTEST_MAIN(TestUserModel)
#include "testusermodel.moc"
