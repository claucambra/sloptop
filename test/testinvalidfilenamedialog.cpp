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
#include <QFile>
#include <QLineEdit>
#include <QList>
#include <QNetworkRequest>
#include <QPointer>
#include <QPushButton>
#include <QSignalSpy>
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

    void rejectStopsPendingRenameLookups_data()
    {
        QTest::addColumn<bool>("cancelAfterSourceProbe");
        QTest::newRow("destination probe pending") << false;
        QTest::newRow("source probe pending") << true;
    }

    void rejectStopsPendingRenameLookups()
    {
        QFETCH(bool, cancelAfterSourceProbe);
        QTemporaryDir localDir;
        QVERIFY(localDir.isValid());

        QPointer<QNetworkReply> destinationReply;
        QPointer<QNetworkReply> sourceReply;
        auto destinationChecks = 0;
        auto sourceChecks = 0;
        auto moves = 0;
        const auto originalName = QStringLiteral("trailing-period.");
        const auto destinationName = QStringLiteral("available.txt");
        auto fakeQnam = std::make_unique<FakeQNAM>(FileInfo{});
        fakeQnam->currentRemoteState().mkdir(QStringLiteral("sync"));
        fakeQnam->currentRemoteState().insert(QStringLiteral("sync/") + originalName);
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

        const auto destinationPath = Utility::concatUrlPath(account->davUrl(), QStringLiteral("/sync/") + destinationName).path();
        const auto sourcePath = Utility::concatUrlPath(account->davUrl(), QStringLiteral("/sync/") + originalName).path();
        auto *const manager = fakeQnam.get();
        fakeQnam->setOverride([&, destinationPath, sourcePath, manager](const QNetworkAccessManager::Operation operation, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (operation != QNetworkAccessManager::CustomOperation) {
                return nullptr;
            }
            const auto verb = request.attribute(QNetworkRequest::CustomVerbAttribute).toString();
            if (verb == QStringLiteral("MOVE")) {
                ++moves;
                return new FakeErrorReply(operation, request, manager, 500);
            }
            if (verb == QStringLiteral("PROPFIND") && request.url().path() == destinationPath) {
                ++destinationChecks;
                destinationReply = new FakePropfindReply(manager->currentRemoteState(), operation, request, manager);
                return destinationReply.data();
            }
            if (verb == QStringLiteral("PROPFIND") && request.url().path() == sourcePath) {
                ++sourceChecks;
                sourceReply = new FakePropfindReply(manager->currentRemoteState(), operation, request, manager);
                return sourceReply.data();
            }
            return nullptr;
        });

        InvalidFilenameDialog dialog(account,
                                     &folder,
                                     folder.path() + originalName,
                                     InvalidFilenameDialog::FileLocation::NewLocalFile,
                                     InvalidFilenameDialog::InvalidMode::SystemInvalid);
        const auto editor = dialog.findChild<QLineEdit *>(QStringLiteral("filenameLineEdit"));
        QVERIFY(editor);
        editor->setText(destinationName);
        dialog.accept();
        QCOMPARE(destinationChecks, 1);
        QCOMPARE(sourceChecks, 0);
        QVERIFY(destinationReply);

        // FakePropfindReply posts its completion. Deliver only the selected reply's event.
        if (cancelAfterSourceProbe) {
            QCoreApplication::sendPostedEvents(destinationReply.data(), QEvent::MetaCall);
            QCOMPARE(sourceChecks, 1);
            QVERIFY(sourceReply);
            QCOMPARE(moves, 0);
        }

        const QSignalSpy rejected(&dialog, &QDialog::rejected);
        dialog.reject();
        QCOMPARE(rejected.size(), 1);
        const auto pendingReply = cancelAfterSourceProbe ? sourceReply : destinationReply;
        if (pendingReply) {
            QCoreApplication::sendPostedEvents(pendingReply.data(), QEvent::MetaCall);
        }

        QCOMPARE(destinationChecks, 1);
        QCOMPARE(sourceChecks, cancelAfterSourceProbe ? 1 : 0);
        QCOMPARE(moves, 0);
    }

    void lookupErrorsNeverTriggerRename_data()
    {
        QTest::addColumn<bool>("errorOnSource");
        QTest::addColumn<int>("status");
        QTest::newRow("destination HTTP 500") << false << 500;
        QTest::newRow("destination no HTTP status") << false << 0;
        QTest::newRow("destination 404 then source HTTP 500") << true << 500;
        QTest::newRow("destination 404 then source no HTTP status") << true << 0;
    }

    void lookupErrorsNeverTriggerRename()
    {
        QFETCH(bool, errorOnSource);
        QFETCH(int, status);
        QTemporaryDir localDir;
        QVERIFY(localDir.isValid());

        // Keep the standard fake error response but finish on its queued call, not a timer.
        class ImmediateFakeErrorReply final : public FakeErrorReply
        {
        public:
            ImmediateFakeErrorReply(QNetworkAccessManager::Operation operation, const QNetworkRequest &request, QObject *parent, int status)
                : FakeErrorReply(operation, request, parent, status)
            {
                if (status == 0) {
                    setAttribute(QNetworkRequest::HttpStatusCodeAttribute, {});
                }
            }

            void respond() override
            {
                slotSetFinished();
            }
        };

        QPointer<QNetworkReply> destinationReply;
        QPointer<QNetworkReply> sourceReply;
        auto destinationChecks = 0;
        auto sourceChecks = 0;
        auto moves = 0;
        const auto originalName = QStringLiteral("original.txt");
        const auto destinationName = QStringLiteral("renamed.txt");
        auto fakeQnam = std::make_unique<FakeQNAM>(FileInfo{});
        fakeQnam->currentRemoteState().mkdir(QStringLiteral("sync"));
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

        const auto originalLocalPath = folder.path() + originalName;
        const auto destinationLocalPath = folder.path() + destinationName;
        const auto contents = QByteArrayLiteral("test file");
        {
            QFile originalFile(originalLocalPath);
            QVERIFY(originalFile.open(QIODevice::WriteOnly));
            QCOMPARE(originalFile.write(contents), contents.size());
        }

        const auto destinationPath = Utility::concatUrlPath(account->davUrl(), QStringLiteral("/sync/") + destinationName).path();
        const auto sourcePath = Utility::concatUrlPath(account->davUrl(), QStringLiteral("/sync/") + originalName).path();
        auto *const manager = fakeQnam.get();
        fakeQnam->setOverride([&, destinationPath, sourcePath, manager, errorOnSource, status](const QNetworkAccessManager::Operation operation,
                                                   const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (operation != QNetworkAccessManager::CustomOperation) {
                return nullptr;
            }
            const auto verb = request.attribute(QNetworkRequest::CustomVerbAttribute).toString();
            if (verb == QStringLiteral("MOVE")) {
                ++moves;
                return new ImmediateFakeErrorReply(operation, request, manager, 500);
            }
            if (verb == QStringLiteral("PROPFIND") && request.url().path() == destinationPath) {
                ++destinationChecks;
                if (errorOnSource) {
                    destinationReply = new FakePropfindReply(manager->currentRemoteState(), operation, request, manager);
                } else {
                    destinationReply = new ImmediateFakeErrorReply(operation, request, manager, status);
                }
                return destinationReply.data();
            }
            if (verb == QStringLiteral("PROPFIND") && request.url().path() == sourcePath) {
                ++sourceChecks;
                sourceReply = new ImmediateFakeErrorReply(operation, request, manager, status);
                return sourceReply.data();
            }
            return nullptr;
        });

        InvalidFilenameDialog dialog(account,
                                     &folder,
                                     originalLocalPath,
                                     InvalidFilenameDialog::FileLocation::NewLocalFile,
                                     InvalidFilenameDialog::InvalidMode::SystemInvalid);
        const auto editor = dialog.findChild<QLineEdit *>(QStringLiteral("filenameLineEdit"));
        const auto buttons = dialog.findChild<QDialogButtonBox *>(QStringLiteral("buttonBox"));
        QVERIFY(editor);
        QVERIFY(buttons);
        editor->setText(destinationName);
        const QSignalSpy accepted(&dialog, &QDialog::accepted);
        dialog.accept();
        QCOMPARE(destinationChecks, 1);
        QCOMPARE(sourceChecks, 0);
        QVERIFY(destinationReply);

        QCoreApplication::sendPostedEvents(destinationReply.data(), QEvent::MetaCall);
        QCOMPARE(sourceChecks, errorOnSource ? 1 : 0);
        if (errorOnSource) {
            QVERIFY(sourceReply);
            QCoreApplication::sendPostedEvents(sourceReply.data(), QEvent::MetaCall);
        }

        QCOMPARE(destinationChecks, 1);
        QCOMPARE(moves, 0);
        QCOMPARE(accepted.size(), 0);
        QVERIFY(editor->isEnabled());
        QCOMPARE(editor->text(), destinationName);
        const auto rename = buttons->button(QDialogButtonBox::Ok);
        QVERIFY(rename);
        QVERIFY(rename->isEnabled());
        QFile originalFile(originalLocalPath);
        QVERIFY(originalFile.open(QIODevice::ReadOnly));
        QCOMPARE(originalFile.readAll(), contents);
        QVERIFY(!QFile::exists(destinationLocalPath));
    }
};

QTEST_MAIN(TestInvalidFilenameDialog)
#include "testinvalidfilenamedialog.moc"
