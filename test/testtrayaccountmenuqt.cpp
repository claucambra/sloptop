/*
 * SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "account.h"
#include "accountmanager.h"
#include "activity/activitydata.h"
#include "activity/activitylistmodel.h"
#include "configfile.h"
#include "folder.h"
#include "foldermantestutils.h"
#include "logger.h"
#include "syncengine.h"
#include "syncenginetestutils.h"
#include "systray.h"
#include "tray/usermodel.h"

#include <QAction>
#include <QApplication>
#include <QDateTime>
#include <QDir>
#include <QFont>
#include <QIcon>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMenu>
#include <QPalette>
#include <QPixmap>
#include <QPointer>
#include <QProxyStyle>
#include <QScopeGuard>
#include <QScreen>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>

using namespace OCC;
using namespace Qt::StringLiterals;

/// A style whose small icons are twice as large as those of the application style.
class DoubleSmallIconStyle : public QProxyStyle
{
public:
    int pixelMetric(PixelMetric metric, const QStyleOption *option, const QWidget *widget) const override
    {
        const auto size = QProxyStyle::pixelMetric(metric, option, widget);
        return metric == PM_SmallIconSize ? 2 * size : size;
    }
};

class TestTrayAccountMenuQt : public QObject
{
    Q_OBJECT

    QTemporaryDir _configDir;
    FolderManTestHelper _folderManHelper;
    AccountState *_accountState = nullptr;
    AccountState *_secondAccountState = nullptr;
    int _activityRequestCount = 0;

    bool setConnectionStatus(const ConnectionValidator::Status status, AccountState *accountState = nullptr)
    {
        return QMetaObject::invokeMethod(accountState ? accountState : _accountState,
                                         "slotConnectionValidatorResult",
                                         Q_ARG(OCC::ConnectionValidator::Status, status),
                                         Q_ARG(QStringList, QStringList{}));
    }

    static QMenu *accountMenu(const QMenu &menu)
    {
        return menu.actions().isEmpty() ? nullptr : menu.actions().first()->menu();
    }

private Q_SLOTS:
    void initTestCase()
    {
        QApplication::setStyle(u"Fusion"_s);
        QApplication::setLayoutDirection(Qt::LeftToRight);
        QApplication::setEffectEnabled(Qt::UI_AnimateMenu, false);
        QApplication::setEffectEnabled(Qt::UI_FadeMenu, false);
        constexpr auto testFontPixelSize = 12;
        auto font = QApplication::font();
        font.setPixelSize(testFontPixelSize);
        QApplication::setFont(font);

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
        _activityRequestCount = 0;
        const auto network = new FakeQNAM({});
        network->setOverride([this, network](QNetworkAccessManager::Operation operation, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (request.url().path().endsWith(u"/apps/activity/api/v2/activity"_s)) {
                ++_activityRequestCount;
            }
            return new FakeErrorReply(operation, request, network, 404);
        });
        account->setCredentials(new FakeCredentials(network));
        _accountState = AccountManager::instance()->addAccount(account);
        QVERIFY(_accountState);

        auto secondAccount = Account::create();
        secondAccount->setUrl(QUrl(u"https://second.example.com"_s));
        secondAccount->setDavUser(u"bob"_s);
        const auto secondNetwork = new FakeQNAM({});
        secondNetwork->setOverride([secondNetwork](QNetworkAccessManager::Operation operation, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            return new FakeErrorReply(operation, request, secondNetwork, 404);
        });
        secondAccount->setCredentials(new FakeCredentials(secondNetwork));
        _secondAccountState = AccountManager::instance()->addAccount(secondAccount);
        QVERIFY(_secondAccountState);

        Q_EMIT AccountManager::instance()->accountListInitialized();
        QCOMPARE(UserModel::instance()->rowCount(), 2);
    }

    void init()
    {
        _activityRequestCount = 0;
        QVERIFY(setConnectionStatus(ConnectionValidator::Timeout));
        QVERIFY(setConnectionStatus(ConnectionValidator::Timeout, _secondAccountState));
        QVERIFY(!UserModel::instance()->data(UserModel::instance()->index(0), UserModel::IsConnectedRole).toBool());
    }

    void cleanup()
    {
        Systray::instance()->setTrayContextMenuVisible(false);
    }

    void cleanupTestCase()
    {
        AccountManager::instance()->removeAccountState(_secondAccountState);
        _secondAccountState = nullptr;
        AccountManager::instance()->removeAccountState(_accountState);
        _accountState = nullptr;
    }

    void chatNotificationPreferenceFiltersOnlyTheBatchPopup_data()
    {
        QTest::addColumn<bool>("showChat");
        QTest::addColumn<int>("chatCount");
        QTest::addColumn<int>("otherCount");
        QTest::addColumn<QString>("popupSubject");

        QTest::newRow("muted chats") << false << 2 << 0 << QString();
        QTest::newRow("mixed with one ordinary alert") << false << 2 << 1 << u"Ordinary alert 0"_s;
        QTest::newRow("mixed with two ordinary alerts") << false << 1 << 2 << User::tr("%n notification(s)", nullptr, 2);
        QTest::newRow("enabled chat keeps full summary") << true << 2 << 1 << User::tr("%n notification(s)", nullptr, 3);
    }

    void chatNotificationPreferenceFiltersOnlyTheBatchPopup()
    {
        QFETCH(bool, showChat);
        QFETCH(int, chatCount);
        QFETCH(int, otherCount);
        QFETCH(QString, popupSubject);

        ConfigFile cfg;
        const auto previousOptional = cfg.optionalServerNotifications();
        const auto previousChat = cfg.showChatNotifications();
        const auto restorePreferences = qScopeGuard([&cfg, previousOptional, previousChat] {
            cfg.setOptionalServerNotifications(previousOptional);
            cfg.setShowChatNotifications(previousChat);
        });
        cfg.setOptionalServerNotifications(true);
        cfg.setShowChatNotifications(showChat);

        auto account = Account::create();
        account->setUrl(QUrl(u"https://toast.example.invalid"_s));
        account->setCredentials(new FakeCredentials(new FakeQNAM({})));
        auto state = AccountStatePtr(new AccountState(account));
        User user(state);
        const auto activity = [](qint64 id, const QString &type, const QString &subject) {
            Activity result;
            result._type = Activity::NotificationType;
            result._id = id;
            result._objectType = type;
            result._subject = subject;
            result._accName = u"Test account"_s;
            result._shouldNotify = true;
            return result;
        };

        // A real singleton popup initializes User's existing notification timer.
        user.slotBuildNotificationDisplay({activity(1, u"announcement"_s, u"Warm up"_s)});
        auto *model = user.getActivityModel();
        QCOMPARE(model->rowCount(), 0);
        QSignalSpy popup(Logger::instance(), &Logger::guiLog);
        QVERIFY(popup.isValid());

        ActivityList notices;
        for (auto i = 0; i < chatCount; ++i) {
            notices.append(activity(10 + i, u"chat"_s, u"Chat %1"_s.arg(i)));
        }
        for (auto i = 0; i < otherCount; ++i) {
            notices.append(activity(20 + i, u"announcement"_s, u"Ordinary alert %1"_s.arg(i)));
        }
        user.slotBuildNotificationDisplay(notices);
        QCOMPARE(popup.size(), popupSubject.isEmpty() ? 0 : 1);
        if (!popupSubject.isEmpty()) {
            QCOMPARE(popup.constFirst().first().toString(), popupSubject);
            if (!showChat && otherCount == 1) {
                QCOMPARE(popup.constFirst().at(1).toString(), u"Test account"_s);
            }
        }
        QCOMPARE(model->rowCount(), chatCount + otherCount);

        popup.clear();
        // Turning chat popups back on must not replay already recorded notification IDs.
        cfg.setShowChatNotifications(true);
        user.slotBuildNotificationDisplay(notices);
        QVERIFY(popup.isEmpty());
        QCOMPARE(model->rowCount(), chatCount + otherCount);
    }

    void disconnectedSubmenuDoesNotDuplicateActions()
    {
        auto menu = QMenu{};
        setupQtTrayContextMenu(&menu, Systray::instance());
        QVERIFY(QMetaObject::invokeMethod(&menu, "aboutToShow"));
        const auto submenu = accountMenu(menu);
        QVERIFY(submenu);
        QCOMPARE(submenu->actions().size(), 3);
        QCOMPARE(submenu->actions().at(0)->text(), QCoreApplication::translate("TrayFoldersMenuButton", "Local folder"));
        QVERIFY(submenu->actions().at(1)->isSeparator());
        QCOMPARE(submenu->actions().at(2)->text(), QCoreApplication::translate("OCC::AccountSettings", "Log in"));

        const auto initialActions = submenu->actions();
        const auto openingSignal = QSignalSpy(submenu, &QMenu::aboutToShow);
        constexpr auto openingCount = 3;
        for (auto opening = 0; opening < openingCount; ++opening) {
            submenu->popup(QPoint{});
            QCOMPARE(openingSignal.count(), opening + 1);
            QCOMPARE(submenu->actions().size(), initialActions.size());
            QCOMPARE(submenu->actions(), initialActions);
            submenu->hide();
        }
        QCOMPARE(_activityRequestCount, 0);
    }

    void openingPreservesPrepopulatedActions_data()
    {
        QTest::addColumn<bool>("connected");
        QTest::newRow("disconnected") << false;
        QTest::newRow("connected") << true;
    }

    void openingPreservesPrepopulatedActions()
    {
        QFETCH(bool, connected);
        if (connected) {
            QVERIFY(setConnectionStatus(ConnectionValidator::Connected));
            QVERIFY(UserModel::instance()->data(UserModel::instance()->index(0), UserModel::IsConnectedRole).toBool());
        }

        auto menu = QMenu{};
        setupQtTrayContextMenu(&menu, Systray::instance());
        QVERIFY(QMetaObject::invokeMethod(&menu, "aboutToShow"));
        const auto submenu = accountMenu(menu);
        QVERIFY(submenu);
        // AppIndicator needs contents before aboutToShow and reports the submenu as hidden.
        QVERIFY(!submenu->isEmpty());
        QVERIFY(!submenu->isVisible());
        const auto initialActions = submenu->actions();
        const auto firstAction = QPointer<QAction>(initialActions.first());
        const auto destroyed = QSignalSpy(firstAction.data(), &QObject::destroyed);

        QVERIFY(QMetaObject::invokeMethod(submenu, "aboutToShow"));
        QVERIFY(firstAction);
        QCOMPARE(destroyed.count(), 0);
        QCOMPARE(submenu->actions(), initialActions);
        QCOMPARE(_activityRequestCount, connected ? 1 : 0);
    }

    void submenusStayConnected_data()
    {
        QTest::addColumn<bool>("openToLeft");
        QTest::addColumn<bool>("wideStyle");
        QTest::newRow("compact-right") << false << false;
        QTest::newRow("compact-left") << true << false;
        QTest::newRow("wide-style-right") << false << true;
        QTest::newRow("wide-style-left") << true << true;
    }

    void submenusStayConnected()
    {
        QFETCH(bool, openToLeft);
        QFETCH(bool, wideStyle);

        auto menu = QMenu{};
        setupQtTrayContextMenu(&menu, Systray::instance());
        if (wideStyle) {
            constexpr auto rootItemPadding = 80;
            menu.setStyleSheet(u"QMenu::item { padding: 0px %1px; }"_s.arg(rootItemPadding));
        }

        constexpr auto screenEdgeMargin = 10;
        constexpr auto popupTopMargin = 50;
        const auto screen = QApplication::primaryScreen();
        QVERIFY(screen);
        const auto availableGeometry = screen->availableGeometry();
        const auto popupX = openToLeft ? availableGeometry.right() - menu.sizeHint().width() - screenEdgeMargin : availableGeometry.left() + screenEdgeMargin;
        menu.popup(QPoint{popupX, availableGeometry.top() + popupTopMargin});
        QTRY_VERIFY(menu.isVisible());

        const auto submenu = accountMenu(menu);
        QVERIFY(submenu);
        if (wideStyle) {
            constexpr auto submenuItemPadding = 140;
            submenu->setStyleSheet(u"QMenu::item { padding: 0px %1px; }"_s.arg(submenuItemPadding));
        }
        QVERIFY(menu.sizeHint().width() + submenu->sizeHint().width() + 2 * screenEdgeMargin < availableGeometry.width());
        menu.setActiveAction(submenu->menuAction());
        QTest::keyClick(&menu, Qt::Key_Right);
        QTRY_VERIFY(submenu->isVisible());

        const auto parentGeometry = menu.geometry();
        const auto submenuGeometry = submenu->geometry();
        const auto gap = openToLeft ? parentGeometry.left() - submenuGeometry.right() - 1 : submenuGeometry.left() - parentGeometry.right() - 1;
        QVERIFY2(gap <= 0, qPrintable(u"Submenu is separated from its parent by %1 pixels."_s.arg(gap)));
        QCOMPARE(submenuGeometry.center().x() < parentGeometry.center().x(), openToLeft);
        QCOMPARE(menu.width(), menu.sizeHint().width());
        QCOMPARE(submenu->width(), submenu->sizeHint().width());

        QTest::keyClick(submenu, Qt::Key_Escape);
        QTRY_VERIFY(!submenu->isVisible());
        QTest::keyClick(&menu, Qt::Key_Escape);
        QTRY_VERIFY(!menu.isVisible());
    }

    void visibleSubmenuStaysOnScreenWhenActivityArrives()
    {
        QVERIFY(setConnectionStatus(ConnectionValidator::Connected));
        const auto userModel = UserModel::instance();
        const auto user = userModel->user(0);
        QVERIFY(user);
        const auto model = user->getActivityModel();
        QVERIFY(model);
        const auto accountIndex = userModel->index(0);
        QVERIFY(userModel->data(accountIndex, UserModel::RecentActivitiesRole).toList().isEmpty());

        auto menu = QMenu{};
        setupQtTrayContextMenu(&menu, Systray::instance());
        const auto screen = QApplication::primaryScreen();
        QVERIFY(screen);
        const auto available = screen->availableGeometry();
        menu.popup(available.topLeft() + QPoint{20, 20});
        QTRY_VERIFY(menu.isVisible());
        const auto submenu = accountMenu(menu);
        QVERIFY(submenu);
        // Give the child menu a position with room to grow only upwards.
        submenu->popup(QPoint{available.center().x(), available.bottom() - 2});
        QTRY_VERIFY(submenu->isVisible());
        QCOMPARE(submenu->screen(), screen);
        const auto initialGeometry = submenu->geometry();
        QVERIFY(initialGeometry.bottom() <= available.bottom());
        const auto hidden = QSignalSpy(submenu, &QMenu::aboutToHide);

        ActivityList activities;
        const auto cleanupActivities = qScopeGuard([&] {
            submenu->hide();
            menu.hide();
            model->removeActivitiesFromActivityList(activities);
        });
        const auto now = QDateTime::currentDateTimeUtc();
        constexpr auto activityCount = 4;
        for (auto index = 0; index < activityCount; ++index) {
            auto activity = Activity{};
            activity._type = Activity::SyncFileItemType;
            activity._id = index + 1;
            activity._file = u"fixture%1.txt"_s.arg(index);
            activity._message = u"Synced fixture %1"_s.arg(index);
            activity._dateTime = now.addSecs(index);
            activity._accName = _accountState->account()->displayName();
            activity._syncFileItemStatus = SyncFileItem::Success;
            activities.append(activity);
            model->addSyncFileItemToActivityList(activity);
        }
        QTRY_COMPARE(userModel->data(accountIndex, UserModel::RecentActivitiesRole).toList().size(), activities.size());
        QTRY_VERIFY(submenu->height() > initialGeometry.height());
        // Guard against passing without actually exercising a bottom overflow.
        const auto unclampedGeometry = QRect{initialGeometry.topLeft(), submenu->size()};
        QVERIFY(unclampedGeometry.bottom() > available.bottom());
        QTRY_VERIFY(submenu->geometry().bottom() <= available.bottom());
        QVERIFY(submenu->geometry().top() >= available.top());
        QVERIFY(submenu->isVisible());
        QCOMPARE(hidden.count(), 0);
        QCOMPARE(submenu->geometry().x(), initialGeometry.x());
        QCOMPARE(submenu->screen(), screen);
    }

    void connectionChangesRefreshOnlyVisibleSubmenus()
    {
        auto menu = QMenu{};
        setupQtTrayContextMenu(&menu, Systray::instance());
        QVERIFY(QMetaObject::invokeMethod(&menu, "aboutToShow"));
        const auto submenu = accountMenu(menu);
        QVERIFY(submenu);
        const auto initialActions = submenu->actions();
        const auto firstAction = QPointer<QAction>(initialActions.first());

        QVERIFY(setConnectionStatus(ConnectionValidator::Connected));
        QVERIFY(firstAction);
        QCOMPARE(submenu->actions(), initialActions);
        QVERIFY(QMetaObject::invokeMethod(submenu, "aboutToShow"));
        QCOMPARE(submenu->actions(), initialActions);

        submenu->popup(QPoint{});
        QVERIFY(submenu->isVisible());
        QVERIFY(setConnectionStatus(ConnectionValidator::Timeout));
        QVERIFY(!firstAction);
        QCOMPARE(submenu->actions().size(), 3);
        QCOMPARE(submenu->actions().last()->text(), QCoreApplication::translate("OCC::AccountSettings", "Log in"));

        QVERIFY(setConnectionStatus(ConnectionValidator::Connected));
        const auto searchText = QCoreApplication::translate("TrayAccountPopup", "Search");
        const auto loginText = QCoreApplication::translate("OCC::AccountSettings", "Log in");
        auto hasSearch = false;
        for (const auto action : submenu->actions()) {
            QVERIFY(action->text() != loginText);
            hasSearch |= action->text() == searchText;
        }
        QVERIFY(hasSearch);
    }

    void existingOversizedFolderShowsCurrentSyncChoice_data()
    {
        QTest::addColumn<bool>("stopAutomatically");
        QTest::newRow("automatic stop") << true;
        QTest::newRow("notification only") << false;
    }

    void existingOversizedFolderShowsCurrentSyncChoice()
    {
        QFETCH(bool, stopAutomatically);
        ConfigFile config;
        const auto previous = config.stopSyncingExistingFoldersOverLimit();
        const auto restore = qScopeGuard([&config, previous] {
            config.setStopSyncingExistingFoldersOverLimit(previous);
        });
        config.setStopSyncingExistingFoldersOverLimit(stopAutomatically);

        const QTemporaryDir localRoot;
        QVERIFY(localRoot.isValid());
        const auto manager = _folderManHelper.fm;
        manager->setSyncEnabled(false);
        const auto resumeScheduling = qScopeGuard([manager] { manager->setSyncEnabled(true); });
        auto definition = FolderDefinition{};
        definition.alias = u"Oversized activity fixture"_s;
        definition.localPath = FolderDefinition::prepareLocalPath(localRoot.path());
        definition.targetPath = u"/"_s;
        definition.virtualFilesMode = Vfs::Off;
        const auto folder = manager->addFolder(_accountState, definition);
        QVERIFY(folder);
        const auto removeFolder = qScopeGuard([manager, folder] { manager->removeFolder(folder); });

        const auto user = UserModel::instance()->findUserForAccount(_accountState);
        QVERIFY(user);
        const auto model = user->getActivityModel();
        const auto child = u"Oversized child"_s;
        const auto expectedFile = folder->cleanPath() + u"/Oversized child/"_s;
        Q_EMIT folder->syncEngine().existingFolderNowBig(child);

        const auto findActivity = [model, &expectedFile] {
            for (auto row = 0; row < model->rowCount(); ++row) {
                const auto activity = model->index(row, 0).data(ActivityListModel::ActivityRole).value<Activity>();
                if (activity._file == expectedFile) {
                    return activity;
                }
            }
            return Activity{};
        };
        QTRY_COMPARE(findActivity()._file, expectedFile);
        const auto activity = findActivity();
        const auto removeActivity = qScopeGuard([model, &activity] { model->removeActivityFromActivityList(activity); });
        QCOMPARE(activity._message, stopAutomatically
                ? Folder::tr("This folder is excluded from syncing because it is over the size limit. Choose Resume syncing to sync it again.")
                : Folder::tr("This folder is still syncing. You can choose to stop syncing it."));
        QCOMPARE(activity._links.size(), stopAutomatically ? 1 : 2);
        QCOMPARE(activity._links.first()._verb, ActivityLink::WhitelistFolderVerb);
        QCOMPARE(activity._links.first()._label, stopAutomatically ? Folder::tr("Resume syncing") : Folder::tr("Keep syncing"));
        if (!stopAutomatically) {
            QCOMPARE(activity._links.last()._verb, ActivityLink::BlacklistFolderVerb);
        }

        const auto journal = folder->journalDb();
        const auto path = u"Oversized child/"_s;
        bool blacklistOk = false;
        bool whitelistOk = false;
        bool undecidedOk = false;
        const auto blacklist = journal->getSelectiveSyncList(SyncJournalDb::SelectiveSyncBlackList, &blacklistOk);
        const auto whitelist = journal->getSelectiveSyncList(SyncJournalDb::SelectiveSyncWhiteList, &whitelistOk);
        const auto undecided = journal->getSelectiveSyncList(SyncJournalDb::SelectiveSyncUndecidedList, &undecidedOk);
        QVERIFY(blacklistOk && whitelistOk && undecidedOk);
        QCOMPARE(blacklist.contains(path), stopAutomatically);
        QCOMPARE(whitelist.contains(path), !stopAutomatically);
        QVERIFY(undecided.contains(path));
    }

    void removingFolderPrunesOnlyItsOversizedFolderActivity()
    {
        ConfigFile config;
        const auto previous = config.stopSyncingExistingFoldersOverLimit();
        const auto restoreSetting = qScopeGuard([&config, previous] {
            config.setStopSyncingExistingFoldersOverLimit(previous);
        });
        config.setStopSyncingExistingFoldersOverLimit(false);

        const QTemporaryDir firstRoot;
        const QTemporaryDir secondRoot;
        QVERIFY(firstRoot.isValid());
        QVERIFY(secondRoot.isValid());

        const auto manager = _folderManHelper.fm;
        const auto addPausedFolder = [&](const QTemporaryDir &root, const QString &alias) {
            auto definition = FolderDefinition{};
            definition.alias = alias;
            definition.localPath = FolderDefinition::prepareLocalPath(root.path());
            definition.targetPath = u"/"_s;
            definition.virtualFilesMode = Vfs::Off;
            definition.paused = true;
            return manager->addFolder(_accountState, definition);
        };
        auto first = addPausedFolder(firstRoot, u"Removed oversized folder"_s);
        QVERIFY(first);
        const auto removeFirst = qScopeGuard([manager, &first] {
            if (first) {
                manager->removeFolder(first);
            }
        });
        const auto second = addPausedFolder(secondRoot, u"Remaining oversized folder"_s);
        QVERIFY(second);
        const auto removeSecond = qScopeGuard([manager, second] { manager->removeFolder(second); });
        const auto firstAlias = first->alias();
        const auto secondAlias = second->alias();
        QVERIFY(firstAlias != secondAlias);

        const auto user = UserModel::instance()->findUserForAccount(_accountState);
        QVERIFY(user);
        const auto model = user->getActivityModel();
        const auto child = u"Oversized child"_s;
        const QString firstFile = first->cleanPath() + u"/Oversized child/"_s;
        const QString secondFile = second->cleanPath() + u"/Oversized child/"_s;
        QVERIFY(firstFile != secondFile);

        auto unrelated = Activity{};
        unrelated._type = Activity::NotificationType;
        unrelated._accName = _accountState->account()->displayName();
        unrelated._folder = firstAlias;
        unrelated._file = first->cleanPath() + u"/Unrelated notification"_s;
        unrelated._id = qHash(unrelated._file);
        unrelated._subject = u"Unrelated folder notification"_s;
        unrelated._dateTime = QDateTime::currentDateTimeUtc();
        const auto findActivity = [model](const QString &file) {
            for (auto row = 0; row < model->rowCount(); ++row) {
                const auto activity = model->index(row, 0).data(ActivityListModel::ActivityRole).value<Activity>();
                if (activity._file == file) {
                    return activity;
                }
            }
            return Activity{};
        };
        const auto removeActivities = qScopeGuard([&] {
            for (const auto &file : {firstFile, secondFile, unrelated._file}) {
                const auto activity = findActivity(file);
                if (!activity._file.isEmpty()) {
                    model->removeActivityFromActivityList(activity);
                }
            }
        });

        Q_EMIT first->syncEngine().existingFolderNowBig(child);
        Q_EMIT second->syncEngine().existingFolderNowBig(child);
        model->addNotificationToActivityList(unrelated);
        QTRY_COMPARE(findActivity(firstFile)._folder, firstAlias);
        QTRY_COMPARE(findActivity(secondFile)._folder, secondAlias);
        QTRY_COMPARE(findActivity(unrelated._file)._subject, unrelated._subject);
        const auto firstNotice = findActivity(firstFile);
        const auto secondNotice = findActivity(secondFile);
        QVERIFY(firstNotice._id != secondNotice._id);
        QVERIFY(firstNotice._id != unrelated._id && secondNotice._id != unrelated._id);
        QCOMPARE(firstNotice._links.size(), 2);
        QCOMPARE(secondNotice._links.size(), 2);
        QCOMPARE(firstNotice._links.first()._verb, ActivityLink::WhitelistFolderVerb);
        QCOMPARE(secondNotice._links.first()._verb, ActivityLink::WhitelistFolderVerb);

        manager->removeFolder(first);
        first = nullptr;
        QVERIFY(!manager->map().contains(firstAlias));
        QCOMPARE(manager->map().value(secondAlias), second);
        QCOMPARE(findActivity(secondFile)._id, secondNotice._id);
        QCOMPARE(findActivity(unrelated._file)._subject, unrelated._subject);
        QTRY_VERIFY(findActivity(firstFile)._file.isEmpty());
        QCOMPARE(findActivity(secondFile)._file, secondFile);
        QCOMPARE(findActivity(unrelated._file)._subject, unrelated._subject);

        // The same local path has the same notification ID, but this is a new connection.
        first = addPausedFolder(firstRoot, u"Re-added oversized folder"_s);
        QVERIFY(first);
        QVERIFY(first->alias() != firstAlias);
        QVERIFY(first->alias() != secondAlias);
        QCOMPARE(QString(first->cleanPath() + u"/Oversized child/"_s), firstFile);
        Q_EMIT first->syncEngine().existingFolderNowBig(child);
        QTRY_COMPARE(findActivity(firstFile)._folder, first->alias());
        const auto newNotice = findActivity(firstFile);
        QCOMPARE(newNotice._id, firstNotice._id);
        QCOMPARE(newNotice._links.size(), 2);
        QCOMPARE(newNotice._links.first()._verb, ActivityLink::WhitelistFolderVerb);
        QCOMPARE(findActivity(secondFile)._id, secondNotice._id);
        QCOMPARE(findActivity(unrelated._file)._subject, unrelated._subject);
    }

    void openMenuUpdatesOnlyChangedAccountIcon()
    {
        const auto folderMan = _folderManHelper.fm;
        QVERIFY(folderMan->map().isEmpty());

        const auto syncDir = QTemporaryDir{};
        QVERIFY(syncDir.isValid());
        const auto folders = QDir(syncDir.path());
        QVERIFY(folders.mkpath(u"alice"_s));
        QVERIFY(folders.mkpath(u"bob"_s));

        // Use the real model and its folder-state signal, not a real sync job.
        folderMan->setSyncEnabled(false);
        const auto cleanupFolders = qScopeGuard([folderMan] {
            folderMan->unloadAndDeleteAllFolders();
            folderMan->setSyncEnabled(true);
        });
        QVERIFY(setConnectionStatus(ConnectionValidator::Connected));
        QVERIFY(setConnectionStatus(ConnectionValidator::Connected, _secondAccountState));

        const auto addFolder = [folderMan, &folders](AccountState *accountState, const QString &name) {
            auto definition = FolderDefinition{};
            definition.alias = name;
            definition.localPath = FolderDefinition::prepareLocalPath(folders.filePath(name));
            definition.targetPath = u"/"_s;
            definition.virtualFilesMode = Vfs::Off;
            return folderMan->addFolder(accountState, definition);
        };
        const auto firstFolder = addFolder(_accountState, u"alice"_s);
        const auto secondFolder = addFolder(_secondAccountState, u"bob"_s);
        QVERIFY(firstFolder);
        QVERIFY(secondFolder);

        firstFolder->setSyncState(SyncResult::Success);
        secondFolder->setSyncState(SyncResult::Success);
        Q_EMIT folderMan->folderSyncStateChange(firstFolder);
        Q_EMIT folderMan->folderSyncStateChange(secondFolder);

        auto menu = QMenu{};
        setupQtTrayContextMenu(&menu, Systray::instance());
        menu.popup(QPoint{});
        QVERIFY(menu.isVisible());
        const auto actions = menu.actions();
        QVERIFY(actions.size() >= 2);
        const auto firstAction = QPointer<QAction>(actions.at(0));
        const auto secondAction = QPointer<QAction>(actions.at(1));
        QVERIFY(firstAction->menu());
        QVERIFY(secondAction->menu());
        QVERIFY(!firstAction->menu()->isVisible());
        QVERIFY(!secondAction->menu()->isVisible());

        const auto iconImage = [](const QIcon &icon) {
            // Match the source size used by UserModel::syncStatusIconForRow.
            constexpr auto size = 18;
            return icon.pixmap(size, size).toImage();
        };
        const auto userModel = UserModel::instance();
        const auto firstBefore = iconImage(firstAction->icon());
        const auto secondBefore = iconImage(secondAction->icon());
        const auto modelSecondBefore = userModel->syncStatusIconForRow(1);
        QVERIFY(!firstBefore.isNull());
        QVERIFY(!modelSecondBefore.isNull());
        QCOMPARE(secondBefore, iconImage(QIcon(QPixmap::fromImage(modelSecondBefore))));

        secondFolder->setSyncState(SyncResult::SyncRunning);
        Q_EMIT folderMan->folderSyncStateChange(secondFolder);

        const auto modelSecondAfter = userModel->syncStatusIconForRow(1);
        QVERIFY(!modelSecondAfter.isNull());
        QVERIFY(modelSecondAfter != modelSecondBefore);
        QVERIFY(firstAction);
        QVERIFY(secondAction);
        QCOMPARE(menu.actions(), actions);
        QVERIFY(menu.isVisible());
        QVERIFY(!firstAction->menu()->isVisible());
        QVERIFY(!secondAction->menu()->isVisible());
        QCOMPARE(iconImage(firstAction->icon()), firstBefore);
        QCOMPARE(iconImage(secondAction->icon()), iconImage(QIcon(QPixmap::fromImage(modelSecondAfter))));
        QVERIFY(iconImage(secondAction->icon()) != secondBefore);
    }

    void openingUnchangedMenuKeepsActions()
    {
        auto menu = QMenu{};
        setupQtTrayContextMenu(&menu, Systray::instance());
        QVERIFY(QMetaObject::invokeMethod(&menu, "aboutToShow"));
        const auto initialActions = menu.actions();
        QVERIFY(!initialActions.isEmpty());
        const auto firstAction = QPointer<QAction>(initialActions.first());

        constexpr auto openingCount = 3;
        for (auto opening = 0; opening < openingCount; ++opening) {
            QVERIFY(QMetaObject::invokeMethod(&menu, "aboutToShow"));
            QVERIFY(firstAction);
            QCOMPARE(menu.actions(), initialActions);
        }
    }

    void openingAfterAccountChangeRebuildsMenu()
    {
        auto menu = QMenu{};
        setupQtTrayContextMenu(&menu, Systray::instance());
        QVERIFY(QMetaObject::invokeMethod(&menu, "aboutToShow"));
        const auto firstAction = QPointer<QAction>(menu.actions().first());

        // Guards against the state check skipping a rebuild that is needed: a hidden
        // account submenu is not refreshed on the change itself (see above), only by
        // rebuilding the menu when it opens.
        QVERIFY(setConnectionStatus(ConnectionValidator::Connected));
        QVERIFY(firstAction);
        QVERIFY(QMetaObject::invokeMethod(&menu, "aboutToShow"));
        QVERIFY(!firstAction);

        const auto submenu = accountMenu(menu);
        QVERIFY(submenu);
        const auto searchText = QCoreApplication::translate("TrayAccountPopup", "Search");
        auto hasSearch = false;
        for (const auto action : submenu->actions()) {
            hasSearch |= action->text() == searchText;
        }
        QVERIFY(hasSearch);
    }

    void openingAfterIconPaletteChangeRebuildsMenu_data()
    {
        QTest::addColumn<int>("colorGroup");
        QTest::addColumn<int>("colorRole");

        QTest::newRow("active text") << int{QPalette::Active} << int{QPalette::Text};
        QTest::newRow("selected icon") << int{QPalette::Active} << int{QPalette::HighlightedText};
        QTest::newRow("disabled icon") << int{QPalette::Disabled} << int{QPalette::Text};
    }

    void openingAfterIconPaletteChangeRebuildsMenu()
    {
        QFETCH(int, colorGroup);
        QFETCH(int, colorRole);

        auto menu = QMenu{};
        setupQtTrayContextMenu(&menu, Systray::instance());
        QVERIFY(QMetaObject::invokeMethod(&menu, "aboutToShow"));
        const auto firstAction = QPointer<QAction>(menu.actions().first());

        // Each of these colors tints the menu icons in one of their modes, so a
        // change to any one of them alone must give the menu new icons.
        auto palette = menu.palette();
        const auto group = static_cast<QPalette::ColorGroup>(colorGroup);
        const auto role = static_cast<QPalette::ColorRole>(colorRole);
        const auto changedColor = palette.color(group, role) == Qt::magenta ? QColor{Qt::cyan} : QColor{Qt::magenta};
        palette.setColor(group, role, changedColor);
        menu.setPalette(palette);

        QVERIFY(QMetaObject::invokeMethod(&menu, "aboutToShow"));
        QVERIFY(!firstAction);
    }

    void openingAfterAppListChangeRebuildsMenu()
    {
        static constexpr auto httpOk = 200;
        const auto setApps = [this](const QJsonDocument &reply) {
            return QMetaObject::invokeMethod(_accountState, "slotNavigationAppsFetched", Q_ARG(QJsonDocument, reply), Q_ARG(int, httpOk));
        };
        const auto clearApps = qScopeGuard([&setApps] {
            setApps(QJsonDocument{});
        });

        QVERIFY(setConnectionStatus(ConnectionValidator::Connected));
        auto menu = QMenu{};
        setupQtTrayContextMenu(&menu, Systray::instance());
        QVERIFY(QMetaObject::invokeMethod(&menu, "aboutToShow"));
        const auto firstAction = QPointer<QAction>(menu.actions().first());

        // Only the list of server apps changes, nothing else the menu shows.
        const auto app = QJsonObject{
            {u"id"_s, u"files"_s},
            {u"name"_s, u"Files"_s},
            {u"href"_s, u"https://cloud.example.com/apps/files"_s},
            {u"icon"_s, u"https://cloud.example.com/apps/files/img/app.svg"_s},
        };
        const auto reply = QJsonDocument{QJsonObject{{u"ocs"_s, QJsonObject{{u"data"_s, QJsonArray{app}}}}}};
        QVERIFY(setApps(reply));
        QVERIFY(QMetaObject::invokeMethod(&menu, "aboutToShow"));
        QVERIFY(!firstAction);
    }

    void openingAfterIconSizeChangeRebuildsMenu()
    {
        auto style = DoubleSmallIconStyle{};
        auto menu = QMenu{};
        setupQtTrayContextMenu(&menu, Systray::instance());
        QVERIFY(QMetaObject::invokeMethod(&menu, "aboutToShow"));
        const auto firstAction = QPointer<QAction>(menu.actions().first());

        menu.setStyle(&style);
        QVERIFY(QMetaObject::invokeMethod(&menu, "aboutToShow"));
        QVERIFY(!firstAction);
    }
};

QTEST_MAIN(TestTrayAccountMenuQt)
#include "testtrayaccountmenuqt.moc"
