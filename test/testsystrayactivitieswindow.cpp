/*
 * SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors
 * SPDX-License-Identifier: CC0-1.0
 *
 * This software is in the public domain, furnished "as is", without technical
 * support, and with no warranty, express or implied, as to its usefulness for
 * any purpose.
 */

#include <QtTest>

#include <QGuiApplication>
#include <QQuickWindow>
#include <QScopeGuard>
#include <QSignalBlocker>

#include "activity/activitylistmodel.h"
#include "activity/sortedactivitylistmodel.h"
#include "activity/syncstatussummary.h"
#include "connectionvalidator.h"
#include "systray.h"
#include "theme.h"
#include "tray/usermodel.h"

#include "syncenginetestutils.h"
#include "systraysynccontroltesthelper.h"

using namespace OCC;

class TestSystrayActivitiesWindow : public QObject
{
    Q_OBJECT

    SystraySyncControlTestHelper _helper;

    static QList<QQuickWindow *> activitiesWindows()
    {
        auto windows = QList<QQuickWindow *>{};
        const auto topLevelWindows = QGuiApplication::topLevelWindows();
        for (const auto window : topLevelWindows) {
            const auto quickWindow = qobject_cast<QQuickWindow *>(window);
            if (quickWindow && quickWindow->property("activityModel").isValid()) {
                windows.append(quickWindow);
            }
        }
        return windows;
    }

    static QQuickWindow *visibleActivitiesWindow()
    {
        const auto windows = activitiesWindows();
        for (const auto window : windows) {
            if (window->isVisible()) {
                return window;
            }
        }
        return nullptr;
    }

    static QQuickWindow *activitiesWindowForUser(const int userId)
    {
        const auto activityModel = UserModel::instance()->user(userId)->getActivityModel();
        const auto windows = activitiesWindows();
        for (const auto window : windows) {
            if (window->property("activityModel").value<ActivityListModel *>() == activityModel) {
                return window;
            }
        }
        return nullptr;
    }

private Q_SLOTS:
    void initTestCase()
    {
        Q_INIT_RESOURCE(resources);
        Q_INIT_RESOURCE(theme);
        qmlRegisterType<SortedActivityListModel>("com.nextcloud.desktopclient", 1, 0, "SortedActivityListModel");
        qmlRegisterType<SyncStatusSummary>("com.nextcloud.desktopclient", 1, 0, "SyncStatusSummary");
        qmlRegisterSingletonInstance("com.nextcloud.desktopclient", 1, 0, "UserModel", UserModel::instance());
        qmlRegisterSingletonInstance("com.nextcloud.desktopclient", 1, 0, "Theme", Theme::instance());
        qmlRegisterSingletonInstance("com.nextcloud.desktopclient", 1, 0, "Systray", Systray::instance());

        QVERIFY(_helper.initialize());
        QVERIFY(_helper.addClassicFolders());
        Systray::instance()->createTrayEngine();
    }

    void cleanupTestCase()
    {
        _helper.cleanup();
    }

    void cleanup()
    {
        const auto windows = activitiesWindows();
        for (const auto window : windows) {
            window->hide();
        }
        UserModel::instance()->setCurrentUserId(0);
    }

#ifndef Q_OS_MACOS
    void testConnectedSummaryKeepsPausedFolderStatus()
    {
        using namespace Qt::StringLiterals;

        const QTemporaryDir syncRoot;
        QVERIFY(syncRoot.isValid());
        const auto network = new FakeQNAM({});
        network->setOverride([network](QNetworkAccessManager::Operation operation, const QNetworkRequest &request, QIODevice *) {
            return new FakeErrorReply(operation, request, network, 503);
        });
        auto account = Account::create();
        account->setUrl(QUrl(u"https://paused-summary.example.invalid"_s));
        account->setDavUser(u"paused-summary"_s);
        account->setCredentials(new FakeCredentials(network));

        const auto manager = AccountManager::instance();
        const auto trayAccountCount = UserModel::instance()->count();
        const auto state = [&] {
            // This account belongs to the summary fixture, not the tray singleton.
            const QSignalBlocker blockAccountAdded(manager);
            return manager->addAccount(account);
        }();
        QVERIFY(state);
        const auto removeAccount = qScopeGuard([manager, state] { manager->removeAccountState(state); });
        QCOMPARE(UserModel::instance()->count(), trayAccountCount);
        const auto ownedState = manager->account(account->displayName());
        QCOMPARE(ownedState.data(), state);
        const auto deliverValidation = [state](ConnectionValidator::Status status) {
            return QMetaObject::invokeMethod(state, "slotConnectionValidatorResult", Qt::DirectConnection,
                Q_ARG(OCC::ConnectionValidator::Status, status), Q_ARG(QStringList, QStringList{}));
        };

        auto definition = folderDefinition(syncRoot.path());
        definition.paused = true;
        const auto folderMan = FolderMan::instance();
        connect(state, &AccountState::stateChanged, folderMan, &FolderMan::slotAccountStateChanged);
        const auto folder = folderMan->addFolder(state, definition);
        QVERIFY(folder);
        const auto removeFolder = qScopeGuard([folderMan, folder] { folderMan->removeFolder(folder); });

        QVERIFY(deliverValidation(ConnectionValidator::Connected));
        QVERIFY(state->isConnected());
        QVERIFY(folder->syncPaused());
        QVERIFY(!folderMan->scheduleQueue().contains(folder));

        // Load once, as an already open Activities summary does. Do not reload it on reconnect.
        SyncStatusSummary summary;
        summary.loadForAccount(ownedState);
        const auto paused = SyncStatusSummary::tr("Sync paused");
        QCOMPARE(summary.syncStatusString(), paused);

        QVERIFY(deliverValidation(ConnectionValidator::Timeout));
        QVERIFY(!state->isConnected());
        QCOMPARE(summary.syncStatusString(), SyncStatusSummary::tr("Offline"));

        QVERIFY(deliverValidation(ConnectionValidator::Connected));
        QVERIFY(state->isConnected());
        QVERIFY(folder->syncPaused());
        QCOMPARE(folder->syncResult().status(), SyncResult::Paused);
        QVERIFY(!folder->canSync());
        QVERIFY(!folderMan->scheduleQueue().contains(folder));
        QVERIFY(!folder->isSyncRunning());
        QCOMPARE(summary.syncStatusString(), paused);
    }
#endif

    void testToggleShowsAndClosesTheWindow()
    {
        const auto systray = Systray::instance();
        QVERIFY(!visibleActivitiesWindow());

        systray->toggleActivitiesWindow();
        const auto window = visibleActivitiesWindow();
        QVERIFY(window);
        QVERIFY(systray->isActivitySurfaceVisible());

        QObject connectionContext;
        auto closingCount = 0;
        connect(window, &QQuickWindow::closing, &connectionContext, [&closingCount] {
            ++closingCount;
        });

        systray->toggleActivitiesWindow();
        QCOMPARE(closingCount, 1);
        QVERIFY(!window->isVisible());
        QVERIFY(!systray->isActivitySurfaceVisible());

        systray->toggleActivitiesWindow();
        QCOMPARE(visibleActivitiesWindow(), window);
        QCOMPARE(activitiesWindows().size(), 1);
    }

    void testToggleHidesAWindowOpenedElsewhere()
    {
        const auto systray = Systray::instance();
        systray->showActivitiesWindow();
        const auto window = visibleActivitiesWindow();
        QVERIFY(window);

        systray->toggleActivitiesWindow();
        QVERIFY(!window->isVisible());
    }

    void testToggleRestoresAMinimizedWindow()
    {
        const auto systray = Systray::instance();
        systray->showActivitiesWindow();
        const auto window = visibleActivitiesWindow();
        QVERIFY(window);
        window->setWindowStates(Qt::WindowMinimized);

        systray->toggleActivitiesWindow();
        QVERIFY(window->isVisible());
        QVERIFY(!window->windowStates().testFlag(Qt::WindowMinimized));
    }

    void testToggleOnlyAffectsTheCurrentUsersWindow()
    {
        const auto systray = Systray::instance();
        const auto userModel = UserModel::instance();
        QCOMPARE(userModel->count(), 2);

        systray->showActivitiesWindow(0);
        const auto firstUserWindow = activitiesWindowForUser(0);
        QVERIFY(firstUserWindow);
        QVERIFY(firstUserWindow->isVisible());

        userModel->setCurrentUserId(1);
        systray->toggleActivitiesWindow();
        const auto secondUserWindow = activitiesWindowForUser(1);
        QVERIFY(secondUserWindow);
        QVERIFY(secondUserWindow != firstUserWindow);
        QVERIFY(secondUserWindow->isVisible());
        QVERIFY(firstUserWindow->isVisible());

        systray->toggleActivitiesWindow();
        QVERIFY(!secondUserWindow->isVisible());
        QVERIFY(firstUserWindow->isVisible());

        userModel->setCurrentUserId(0);
        systray->toggleActivitiesWindow();
        QVERIFY(!firstUserWindow->isVisible());
        QVERIFY(!secondUserWindow->isVisible());
    }

    void testToggleWithoutCurrentUserOpensNoWindow()
    {
        const auto systray = Systray::instance();
        UserModel::instance()->setCurrentUserId(-1);

        systray->toggleActivitiesWindow();
        QVERIFY(!visibleActivitiesWindow());
    }
};

QTEST_MAIN(TestSystrayActivitiesWindow)
#include "testsystrayactivitieswindow.moc"
