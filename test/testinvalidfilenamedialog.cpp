/*
 * SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "syncenginetestutils.h"
#include "testhelper.h"

#include "../src/gui/invalidfilenamedialog.h"
#include "common/vfs.h"
#include "folder.h"

#include <QDialogButtonBox>
#include <QLineEdit>
#include <QList>
#include <QNetworkRequest>
#include <QPushButton>
#include <QTemporaryDir>
#include <QTest>

#include <memory>

using namespace OCC;

class TestInvalidFilenameDialog : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void permissionCheckUsesSeparatorForFileAtSyncRoot()
    {
        QTemporaryDir localDir;
        QVERIFY(localDir.isValid());

        auto fakeQnam = std::make_unique<FakeQNAM>(FileInfo{});
        auto account = Account::create();
        account->setCredentials(new FakeCredentials{fakeQnam.get()});
        account->setUrl(QUrl(QStringLiteral("http://example.com/owncloud")));
        const auto accountState = AccountStatePtr(new FakeAccountState(account));

        FolderDefinition definition;
        definition.localPath = localDir.path();
        definition.journalPath = QStringLiteral("sync.db");
        definition.targetPath = QStringLiteral("/_NcBug");
        definition.alias = QStringLiteral("_NcBug");
        Folder folder(definition, accountState.data(), createVfsFromPlugin(Vfs::Off));

        QUrl requestedUrl;
        auto *fakeQnamPointer = fakeQnam.get();
        fakeQnam->setOverride([&requestedUrl, fakeQnamPointer](const QNetworkAccessManager::Operation operation, const QNetworkRequest &request, QIODevice *) {
            if (operation == QNetworkAccessManager::CustomOperation
                && request.attribute(QNetworkRequest::CustomVerbAttribute).toString() == QStringLiteral("PROPFIND")) {
                requestedUrl = request.url();
                return static_cast<QNetworkReply *>(new FakePropfindReply(fakeQnamPointer->currentRemoteState(), operation, request, fakeQnamPointer));
            }
            return static_cast<QNetworkReply *>(nullptr);
        });

        {
            const auto invalidFilePath = folder.path() + QStringLiteral("trailing-period.");
            InvalidFilenameDialog dialog(account,
                                         &folder,
                                         invalidFilePath,
                                         InvalidFilenameDialog::FileLocation::Default,
                                         InvalidFilenameDialog::InvalidMode::SystemInvalid);

            QTRY_VERIFY(requestedUrl.isValid());

            const auto expectedPath = Utility::concatUrlPath(account->davUrl(), QStringLiteral("/_NcBug/trailing-period.")).path();
            QCOMPARE(requestedUrl.path(), expectedPath);
        }

        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QCoreApplication::processEvents();
        fakeQnam->setOverride({});
    }

    void ignoresDuplicateRenameDuringDestinationCheck()
    {
        QTemporaryDir localDir;
        QVERIFY(localDir.isValid());

        QList<QUrl> destinationChecks;
        auto fakeQnam = std::make_unique<FakeQNAM>(FileInfo{});
        fakeQnam->currentRemoteState().mkdir(QStringLiteral("sync"));
        fakeQnam->currentRemoteState().insert(QStringLiteral("sync/taken.txt"));
        auto account = Account::create();
        account->setCredentials(new FakeCredentials{fakeQnam.get()});
        account->setUrl(QUrl(QStringLiteral("http://127.0.0.1:1/owncloud")));
        const auto accountState = AccountStatePtr(new FakeAccountState(account));

        FolderDefinition definition;
        definition.localPath = localDir.path();
        definition.journalPath = QStringLiteral("sync.db");
        definition.targetPath = QStringLiteral("/sync");
        definition.alias = QStringLiteral("sync");
        Folder folder(definition, accountState.data(), createVfsFromPlugin(Vfs::Off));

        fakeQnam->setOverride([&destinationChecks](const QNetworkAccessManager::Operation operation, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (operation == QNetworkAccessManager::CustomOperation
                && request.attribute(QNetworkRequest::CustomVerbAttribute).toString() == QStringLiteral("PROPFIND")) {
                destinationChecks.append(request.url());
            }
            return nullptr;
        });

        InvalidFilenameDialog dialog(account,
                                     &folder,
                                     folder.path() + QStringLiteral("trailing-period."),
                                     InvalidFilenameDialog::FileLocation::NewLocalFile,
                                     InvalidFilenameDialog::InvalidMode::SystemInvalid);
        const auto editor = dialog.findChild<QLineEdit *>(QStringLiteral("filenameLineEdit"));
        const auto buttons = dialog.findChild<QDialogButtonBox *>(QStringLiteral("buttonBox"));
        QVERIFY(editor);
        QVERIFY(buttons);
        // Editing the name can recreate the standard buttons.
        const auto rename = [buttons] { return buttons->button(QDialogButtonBox::Ok); };
        const auto cancel = [buttons] { return buttons->button(QDialogButtonBox::Cancel); };
        QVERIFY(rename());
        QVERIFY(cancel());
        editor->setText(QStringLiteral("taken.txt"));
        QVERIFY(rename()->isEnabled());

        // FakeQNAM observes the request synchronously; FakePropfindReply finishes on a queued event.
        // Calling accept() twice before processing events keeps the first destination check outstanding.
        dialog.accept();
        QCOMPARE(destinationChecks.size(), 1);
        const auto destination = Utility::concatUrlPath(account->davUrl(), QStringLiteral("/sync/taken.txt"));
        QCOMPARE(destinationChecks.constFirst().path(), destination.path());
        const auto renameWasDisabled = !rename()->isEnabled();
        const auto editorWasDisabled = !editor->isEnabled();
        const auto cancelWasEnabled = cancel()->isEnabled();
        dialog.accept();
        const auto checksWhilePending = destinationChecks.size();

        QTRY_VERIFY(editor->isEnabled());
        QCOMPARE(checksWhilePending, 1);
        QVERIFY(renameWasDisabled);
        QVERIFY(editorWasDisabled);
        QVERIFY(cancelWasEnabled);
        QCOMPARE(editor->text(), QStringLiteral("taken.txt"));
        QVERIFY(!rename()->isEnabled());
        QVERIFY(cancel()->isEnabled());

        editor->setText(QStringLiteral("available.txt"));
        QVERIFY(rename()->isEnabled());
        QCOMPARE(destinationChecks.size(), 1);
    }
};

QTEST_MAIN(TestInvalidFilenameDialog)
#include "testinvalidfilenamedialog.moc"
