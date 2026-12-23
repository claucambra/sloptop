/*
 * SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <QFrame>
#include <QLabel>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTreeWidget>
#include <QWizard>
#include <QtTest>

#include "account.h"
#include "configfile.h"
#include "foldermantestutils.h"
#include "folderwizard.h"
#include "syncenginetestutils.h"
#include "testhelper.h"

using namespace OCC;
using namespace Qt::StringLiterals;

namespace OCC
{

class FolderWizardLocalPathTestAccess
{
public:
    static void applyChosenLocalFolder(FolderWizardLocalPath &page, const QString &localFolder, const QByteArray &bookmarkData, bool initialSelection)
    {
        page.applyChosenLocalFolder(localFolder, bookmarkData, initialSelection);
    }

    static void setEnteredLocalFolder(FolderWizardLocalPath &page, const QString &localFolder)
    {
        page._ui.localFolderLineEdit->setText(localFolder);
    }
};

}

class TestFolderWizard : public QObject
{
    Q_OBJECT

    QTemporaryDir _configDir;
    FolderManTestHelper helper;

private Q_SLOTS:
    void initTestCase()
    {
        QStandardPaths::setTestModeEnabled(true);
        QVERIFY(_configDir.isValid());
        QVERIFY(ConfigFile::setConfDir(_configDir.path()));
    }

    void chosenFolderKeepsItsBookmark()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        FolderWizardLocalPath page(createAccount());
        FolderWizardLocalPathTestAccess::applyChosenLocalFolder(page, dir.path(), "bookmark"_ba, true);
        QCOMPARE(page.securityScopedBookmarkData(), "bookmark"_ba);

        FolderWizardLocalPathTestAccess::setEnteredLocalFolder(page, dir.path() + u"/"_s);
        QCOMPARE(page.securityScopedBookmarkData(), "bookmark"_ba);
    }

    void editedFolderDropsTheBookmark()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        FolderWizardLocalPath page(createAccount());
        FolderWizardLocalPathTestAccess::applyChosenLocalFolder(page, dir.path(), "bookmark"_ba, true);
        FolderWizardLocalPathTestAccess::setEnteredLocalFolder(page, dir.path() + u"/other"_s);
        QVERIFY(page.securityScopedBookmarkData().isEmpty());
    }

    void cancellingInitialSelectionClosesWithoutBookmark()
    {
        FolderWizardLocalPath page(createAccount());
        QSignalSpy canceled(&page, &FolderWizardLocalPath::initialFolderSelectionCanceled);

        FolderWizardLocalPathTestAccess::applyChosenLocalFolder(page, {}, {}, true);
        QCOMPARE(canceled.count(), 1);
        QVERIFY(page.securityScopedBookmarkData().isEmpty());
    }

    void remotePathShowsTheMessageForEachOverlap()
    {
        QTemporaryDir localDir;
        QVERIFY(localDir.isValid());

        const auto account = createAccount();
        const AccountStatePtr accountState(new FakeAccountState(account));
        auto definition = folderDefinition(localDir.path());
        definition.targetPath = u"/Shared"_s;
        definition.paused = true;
        const auto folderMan = FolderMan::instance();
        const auto folder = folderMan->addFolder(accountState.data(), definition);
        QVERIFY(folder);
        const auto removeFolder = qScopeGuard([folderMan, folder] {
            folderMan->removeFolder(folder);
        });

        QWizard wizard;
        auto page = new FolderWizardRemotePath(account);
        wizard.addPage(page);

        const auto tree = page->findChild<QTreeWidget *>(u"folderTreeWidget"_s);
        const auto frame = page->findChild<QFrame *>(u"warnFrame"_s);
        const auto warning = page->findChild<QLabel *>(u"warnLabel"_s);
        const auto information = page->findChild<QLabel *>(u"infoLabel"_s);
        QVERIFY(tree);
        QVERIFY(frame);
        QVERIFY(warning);
        QVERIFY(information);

        const auto shared = new QTreeWidgetItem(tree);
        shared->setData(0, Qt::UserRole, u"/Shared"_s);
        const auto child = new QTreeWidgetItem(shared);
        child->setData(0, Qt::UserRole, u"/Shared/Child"_s);

        // Query the page without showing the wizard, which would start a DAV listing.
        tree->setCurrentItem(child);
        QVERIFY(page->isComplete());
        QVERIFY(!frame->isHidden());
        QVERIFY(warning->isHidden());
        QVERIFY(!information->isHidden());

        tree->setCurrentItem(shared);
        QVERIFY(page->isComplete());
        QVERIFY(!frame->isHidden());
        QVERIFY(!warning->isHidden());
        QVERIFY(information->isHidden());

        tree->setCurrentItem(child);
        QVERIFY(page->isComplete());
        QVERIFY(!frame->isHidden());
        QVERIFY(warning->isHidden());
        QVERIFY(!information->isHidden());
    }

private:
    static AccountPtr createAccount()
    {
        auto account = Account::create();
        account->setCredentials(new FakeCredentials{new FakeQNAM({})});
        account->setUrl(QUrl(u"http://example.de"_s));
        return account;
    }
};

QTEST_MAIN(TestFolderWizard)
#include "testfolderwizard.moc"
