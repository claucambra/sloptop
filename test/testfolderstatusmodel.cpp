/*
 * SPDX-FileCopyrightText: 2025 Nextcloud GmbH and Nextcloud contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <QtTest>
#include <QApplication>
#include <QScopeGuard>
#include <QStyleOptionViewItem>
#include <QStandardPaths>
#include <QWidget>
#include <QAbstractItemModelTester>

#include "accountstate.h"
#include "folderman.h"
#include "folderstatusdelegate.h"
#include "folderstatusmodel.h"
#include "logger.h"
#include "progressdispatcher.h"
#include "syncenginetestutils.h"
#include "testhelper.h"
#include "theme.h"

using namespace OCC;
using namespace OCC::Utility;

class TestFolderStatusModel : public QObject
{
    Q_OBJECT

    QPointer<FolderMan> _folderMan;

public:

private Q_SLOTS:
    void initTestCase()
    {
        Logger::instance()->setLogFlush(true);
        Logger::instance()->setLogDebug(true);

        QStandardPaths::setTestModeEnabled(true);

        _folderMan = FolderMan::instance();
    }

    void limitsInlineSyncErrorsWithoutDroppingDetails()
    {
        FakeFolder fakeFolder{FileInfo::A12_B12_C12_S12(), {}, {}, false};
        auto &accountState = fakeFolder.accountState();
        auto definition = folderDefinition(fakeFolder.localPath());
        definition.targetPath = QStringLiteral("/");
        const auto folder = _folderMan->addFolder(&accountState, definition);
        QVERIFY(folder);
        const auto removeFolder = qScopeGuard([this, folder] { _folderMan->removeFolder(folder); });

        FolderStatusModel model;
        model.setAccountState(&accountState);
        const auto index = model.index(0, 0);
        QVERIFY(index.isValid());
        QCOMPARE_EQ(model.classify(index), FolderStatusModel::RootFolder);
        const auto errors = [&] { return index.data(FolderStatusDelegate::FolderErrorMsg).toStringList(); };

        Q_EMIT folder->syncEngine().syncError(QStringLiteral("First error"), ErrorCategory::GenericError);
        QCOMPARE_EQ(errors(), QStringList{QStringLiteral("First error")});

        const auto appendError = [folder](int i) {
            Q_EMIT folder->syncEngine().syncError(QStringLiteral("Error %1").arg(i), ErrorCategory::GenericError);
        };
        for (auto i = 1; i < 4; ++i) {
            appendError(i);
        }
        const FolderStatusDelegate delegate;
        QStyleOptionViewItem option;
        option.rect = QRect(0, 0, 800, 100);
        option.font = QApplication::font();
        const auto fourErrorHeight = delegate.sizeHint(option, index).height();

        for (auto i = 4; i < 200; ++i) {
            appendError(i);
        }
        QCOMPARE_EQ(delegate.sizeHint(option, index).height(), fourErrorHeight);
        const auto preview = errors();
        QCOMPARE_EQ(preview.size(), 4);
        QCOMPARE_EQ(preview.at(0), QStringLiteral("First error"));
        QCOMPARE_EQ(preview.at(2), QStringLiteral("Error 2"));
        QVERIFY(preview.constLast().contains(QStringLiteral("197")));
        const auto full = folder->syncResult().errorStrings();
        QCOMPARE_EQ(full.size(), 200);
        QCOMPARE_EQ(full.constLast(), QStringLiteral("Error 199"));
    }

    void disconnectedFolderTooltipShowsAccountState()
    {
        FakeFolder fakeFolder{FileInfo::A12_B12_C12_S12(), {}, {}, false};
        auto &accountState = fakeFolder.accountState();
        QVERIFY(accountState.isConnected());

        auto definition = folderDefinition(fakeFolder.localPath());
        definition.targetPath = QStringLiteral("/");
        definition.paused = true;
        const auto folder = _folderMan->addFolder(&accountState, definition);
        QVERIFY(folder);
        const auto removeFolder = qScopeGuard([this, folder] { _folderMan->removeFolder(folder); });

        QWidget surface;
        surface.setAttribute(Qt::WA_DontShowOnScreen);
        surface.show();
        QVERIFY(surface.isVisible());
        FolderStatusModel model(&surface);
        model.setAccountState(&accountState);
        const auto index = model.index(0, 0);
        QVERIFY(index.isValid());
        QCOMPARE_EQ(model.classify(index), FolderStatusModel::RootFolder);
        const auto tooltip = [&] { return index.data(Qt::ToolTipRole).toString(); };
        const auto pathSuffix = QStringLiteral("\n") + folder->path();

        QCOMPARE_EQ(tooltip(), Theme::instance()->statusHeaderText(folder->syncResult().status()) + pathSuffix);

        ProgressInfo progress;
        progress._status = ProgressInfo::Discovery;
        progress._currentDiscoveredRemoteFolder = QStringLiteral("synthetic-subfolder");
        Q_EMIT folder->progressInfo(progress);
        const auto progressTooltip = tooltip();
        QVERIFY(progressTooltip.contains(progress._currentDiscoveredRemoteFolder));

        accountState.setStateForTesting(AccountState::NetworkError);
        QVERIFY(!accountState.isConnected());
        QCOMPARE_EQ(tooltip(), AccountState::stateString(AccountState::NetworkError) + pathSuffix);

        accountState.setStateForTesting(AccountState::SignedOut);
        QVERIFY(accountState.isSignedOut());
        QCOMPARE_EQ(tooltip(), AccountState::stateString(AccountState::SignedOut) + pathSuffix);
    }

    void queueChangeKeepsChildrenAfterCompletedStructuralSync()
    {
        FakeFolder fakeFolder{FileInfo::A12_B12_C12_S12()};
        auto &accountState = fakeFolder.accountState();
        QVERIFY(accountState.isConnected());

        auto definition = folderDefinition(fakeFolder.localPath());
        definition.targetPath = QStringLiteral("/");
        const auto folder = _folderMan->addFolder(&accountState, definition);
        QVERIFY(folder);
        const auto cleanup = qScopeGuard([this, folder] {
            _folderMan->removeFolder(folder);
        });

        FolderStatusModel model;
        model.setAccountState(&accountState);
        const auto root = model.index(0, 0);
        QTRY_VERIFY(model.rowCount(root) > 0);
        const QPersistentModelIndex selected(model.index(0, 0, root));
        QVERIFY(selected.isValid());

        auto item = SyncFileItemPtr::create();
        item->_type = ItemTypeDirectory;
        item->_instruction = CSYNC_INSTRUCTION_NEW;
        item->_direction = SyncFileItem::Down;
        item->_status = SyncFileItem::Success;
        item->_file = QStringLiteral("new-directory");
        Q_EMIT folder->syncEngine().itemCompleted(item, ErrorCategory::NoError);
        QTRY_VERIFY(folder->syncResult().folderStructureWasChanged());
        folder->setSyncState(SyncResult::Success);

        // A queue change may come from another folder and is not a structural change.
        Q_EMIT _folderMan->scheduleQueueChanged();
        QVERIFY(selected.isValid());

        // A genuine sync state notification must still refresh the folder's children.
        Q_EMIT folder->syncStateChange();
        QVERIFY(!selected.isValid());
    }

    void startModel()
    {
        FakeFolder fakeFolder{FileInfo::A12_B12_C12_S12()};

        const auto account = fakeFolder.account();
        const auto capabilities = QVariantMap {
                                              {QStringLiteral("end-to-end-encryption"), QVariantMap {
                                                                                            {QStringLiteral("enabled"), true},
                                                                                            {QStringLiteral("api-version"), QString::number(2.0)},
                                                                                            }},
                                              };
        account->setCapabilities(capabilities);
        account->setCredentials(new FakeCredentials{fakeFolder.networkAccessManager()});
        account->setUrl(QUrl(("owncloud://somehost/owncloud")));
        auto accountState = new FakeAccountState(account);
        QVERIFY(accountState->isConnected());

        auto folderDef = folderDefinition(fakeFolder.localPath());
        folderDef.targetPath = "";
        const auto folder = FolderMan::instance()->addFolder(accountState, folderDef);
        QVERIFY(folder);

        FolderStatusModel test;
        test.setAccountState(accountState);

        QSKIP("Initial test implementation is known to be broken");
        QAbstractItemModelTester modeltester(&test);

        test.fetchMore({});
    }
};

QTEST_MAIN(TestFolderStatusModel)
#include "testfolderstatusmodel.moc"
