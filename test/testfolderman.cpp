/*
 * SPDX-FileCopyrightText: 2019 Nextcloud GmbH and Nextcloud contributors
 * SPDX-FileCopyrightText: 2016 ownCloud GmbH
 * SPDX-License-Identifier: CC0-1.0
 *
 * This software is in the public domain, furnished "as is", without technical
 * support, and with no warranty, express or implied, as to its usefulness for
 * any purpose.
 */

#include <QBuffer>
#include <QDesktopServices>
#include <QFileInfo>
#include <QJsonDocument>
#include <QLocale>
#include <QSaveFile>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtTest>
#include <qglobal.h>

#include <memory>

#include "QtTest/qtestcase.h"
#include "common/utility.h"
#include "folderman.h"
#include "account.h"
#include "accountstate.h"
#include <accountmanager.h>
#include "configfile.h"
#include "gui/filedetails/filedetails.h"
#include "socketapi/socketapi.h"
#include "socketapi/socketapi_p.h"
#include "syncenginetestutils.h"
#include "testhelper.h"

#ifdef Q_OS_MACOS
#include "common/utility_mac_sandbox.h"
#endif

using namespace Qt::StringLiterals;
using namespace OCC;

namespace OCC {
class FileDetailsTestAccess
{
public:
    static QFileSystemWatcher &watcher(FileDetails &details)
    {
        return details._fileWatcher;
    }
};
} // namespace OCC


static QByteArray fake400Response = R"(
{"ocs":{"meta":{"status":"failure","statuscode":400,"message":"Parameter is incorrect.\n"},"data":[]}}
)";

bool itemDidCompleteSuccessfully(const ItemCompletedSpy &spy, const QString &path)
{
    if (auto item = spy.findItem(path)) {
        return item->_status == SyncFileItem::Success;
    }
    return false;
}

class TestFolderMan: public QObject
{
    Q_OBJECT

    QPointer<FolderMan> _fm;
    QTemporaryDir _noFoldersConfigDir;
    QList<QUrl> _openedInternalLinks;

    Q_INVOKABLE void captureInternalLink(const QUrl &url)
    {
        _openedInternalLinks.append(url);
    }

    QTemporaryDir _accountRemovalTestDir;

Q_SIGNALS:
    void incomingShareDeleted();

private Q_SLOTS:
    void initTestCase()
    {
        OCC::Logger::instance()->setLogFlush(true);
        OCC::Logger::instance()->setLogDebug(true);

        QStandardPaths::setTestModeEnabled(true);
    }

    // Keeps tests off the device policy of the machine running them.
    void init()
    {
        ConfigFile::setDeviceSourcesFactory([] {
            return std::vector<std::unique_ptr<SettingSource>>{};
        });
    }

    void cleanup()
    {
        ConfigFile::setDeviceSourcesFactory({});
    }

    void testIgnoreHiddenFilesWithoutFolders()
    {
        QVERIFY(_noFoldersConfigDir.isValid());
        QVERIFY(ConfigFile::setConfDir(_noFoldersConfigDir.path()));
        FolderMan::resetInstance();
        const auto resetFolderMan = qScopeGuard([] {
            FolderMan::resetInstance();
        });

        auto *folderMan = FolderMan::instance();
        QVERIFY(folderMan->map().isEmpty());
        QVERIFY(!folderMan->ignoreHiddenFiles());

        folderMan->setIgnoreHiddenFiles(true);
        QVERIFY(folderMan->ignoreHiddenFiles());

        FolderMan::resetInstance();
        folderMan = FolderMan::instance();
        QVERIFY(folderMan->map().isEmpty());
        QVERIFY(folderMan->ignoreHiddenFiles());

        folderMan->setIgnoreHiddenFiles(false);
        FolderMan::resetInstance();
        folderMan = FolderMan::instance();
        QVERIFY(!folderMan->ignoreHiddenFiles());
    }

    void testHiddenFilesPreferenceSurvivesRemovingLastFolder()
    {
        QTemporaryDir configDir;
        QVERIFY(configDir.isValid());
        QVERIFY(ConfigFile::setConfDir(configDir.path()));
        FolderMan::resetInstance();
        FakeFolder fakeFolder{FileInfo{}};
        const auto resetFolderMan = qScopeGuard([] {
            FolderMan::resetInstance();
        });

        auto *folderMan = FolderMan::instance();
        QVERIFY(folderMan->map().isEmpty());
        folderMan->setIgnoreHiddenFiles(false);

        const auto folder = folderMan->addFolder(&fakeFolder.accountState(), folderDefinition(fakeFolder.localPath()));
        QVERIFY(folder);
        folder->setSyncPaused(true);
        QCOMPARE(folderMan->map().size(), 1);

        folderMan->setIgnoreHiddenFiles(true);
        QVERIFY(folder->ignoreHiddenFiles());
        folderMan->removeFolder(folder);

        QVERIFY(folderMan->map().isEmpty());
        QVERIFY(folderMan->ignoreHiddenFiles());

        FolderMan::resetInstance();
        folderMan = FolderMan::instance();
        QVERIFY(folderMan->map().isEmpty());
        QVERIFY(folderMan->ignoreHiddenFiles());
    }

    void testRemovingIdleCurrentFolderRearmsQueue()
    {
        QTemporaryDir configDir;
        QTemporaryDir localRoot;
        QVERIFY(configDir.isValid());
        QVERIFY(localRoot.isValid());
        QVERIFY(ConfigFile::setConfDir(configDir.path()));
        FolderMan::resetInstance();
        FakeFolder fakeFolder{FileInfo{}};
        const auto resetFolderMan = qScopeGuard([] {
            FolderMan::resetInstance();
        });

        QDir localDir(localRoot.path());
        QVERIFY(localDir.mkdir(u"current"_s));
        QVERIFY(localDir.mkdir(u"queued"_s));
        auto *const folderMan = FolderMan::instance();
        auto *const current = folderMan->addFolder(&fakeFolder.accountState(), folderDefinition(localDir.filePath(u"current"_s)));
        auto *const queued = folderMan->addFolder(&fakeFolder.accountState(), folderDefinition(localDir.filePath(u"queued"_s)));
        QVERIFY(current);
        QVERIFY(queued);
        QVERIFY(!current->isSyncRunning());
        QVERIFY(!queued->isSyncRunning());

        // Model the reservation window without waiting for a sync or processing timers.
        folderMan->_currentSyncFolder = current;
        folderMan->_scheduledFolders.clear();
        folderMan->_scheduledFolders.enqueue(queued);
        folderMan->_startScheduledSyncTimer.stop();

        const QPointer<Folder> removedFolder{current};
        folderMan->removeFolder(current);

        QVERIFY(removedFolder.isNull());
        QVERIFY(folderMan->_startScheduledSyncTimer.isActive());
        QVERIFY(!folderMan->currentSyncFolder());
        QCOMPARE(folderMan->scheduleQueue().size(), 1);
        QCOMPARE(folderMan->scheduleQueue().constFirst(), queued);
    }

    void testDelayedFolderSchedulingCoalescesAndHonorsPause()
    {
        QTemporaryDir configDir;
        QTemporaryDir localRoot;
        QVERIFY(configDir.isValid());
        QVERIFY(localRoot.isValid());
        QVERIFY(ConfigFile::setConfDir(configDir.path()));
        FolderMan::resetInstance();
        FakeFolder fakeFolder{FileInfo{}};
        const auto resetFolderMan = qScopeGuard([] {
            FolderMan::resetInstance();
        });

        QDir localDir(localRoot.path());
        QVERIFY(localDir.mkdir(u"current"_s));
        QVERIFY(localDir.mkdir(u"queued"_s));
        QVERIFY(localDir.mkdir(u"delayed"_s));
        auto *const folderMan = FolderMan::instance();
        auto *const current = folderMan->addFolder(&fakeFolder.accountState(), folderDefinition(localDir.filePath(u"current"_s)));
        auto *const queued = folderMan->addFolder(&fakeFolder.accountState(), folderDefinition(localDir.filePath(u"queued"_s)));
        auto *const delayed = folderMan->addFolder(&fakeFolder.accountState(), folderDefinition(localDir.filePath(u"delayed"_s)));
        QVERIFY(current);
        QVERIFY(queued);
        QVERIFY(delayed);
        QVERIFY(delayed->canSync());

        // Reserve an unrelated folder and exercise queue admission without a wall-clock wait.
        folderMan->_currentSyncFolder = current;
        folderMan->_scheduledFolders.clear();
        folderMan->_scheduledFolders.enqueue(queued);
        folderMan->_startScheduledSyncTimer.stop();
        QSignalSpy queueChanged(folderMan, &FolderMan::scheduleQueueChanged);

        folderMan->scheduleFolderWithDelay(delayed, std::chrono::seconds(10));
        auto *const firstTimer = folderMan->_delayedFolderSchedules.value(delayed);
        QVERIFY(firstTimer);
        QVERIFY(firstTimer->isActive());
        folderMan->scheduleFolderWithDelay(delayed, std::chrono::seconds(60));
        QCOMPARE(folderMan->_delayedFolderSchedules.value(delayed), firstTimer);
        QCOMPARE(firstTimer->interval(), 10'000);
        QCOMPARE(queueChanged.count(), 0);

        delayed->setSyncPaused(true);
        firstTimer->stop();
        QVERIFY(QMetaObject::invokeMethod(firstTimer, "timeout", Qt::DirectConnection));
        QVERIFY(!folderMan->_delayedFolderSchedules.contains(delayed));
        QCOMPARE(delayed->syncResult().status(), SyncResult::Paused);
        QCOMPARE(folderMan->scheduleQueue().size(), 1);
        QCOMPARE(queueChanged.count(), 0);

        delayed->setSyncPaused(false);
        QCOMPARE(folderMan->scheduleQueue().size(), 2);
        QCOMPARE(folderMan->scheduleQueue().constLast(), delayed);
        QCOMPARE(queueChanged.count(), 1);

        folderMan->_scheduledFolders.removeAll(delayed);
        folderMan->scheduleFolderWithDelay(delayed, std::chrono::seconds(10));
        auto *const frontTimer = folderMan->_delayedFolderSchedules.value(delayed);
        QVERIFY(frontTimer);
        folderMan->scheduleFolderNext(delayed);
        QVERIFY(!folderMan->_delayedFolderSchedules.contains(delayed));
        QVERIFY(!frontTimer->isActive());
        QVERIFY(QMetaObject::invokeMethod(frontTimer, "timeout", Qt::DirectConnection));
        QCOMPARE(folderMan->scheduleQueue().size(), 2);
        QCOMPARE(folderMan->scheduleQueue().constFirst(), delayed);
        QCOMPARE(folderMan->scheduleQueue().constLast(), queued);
        QCOMPARE(queueChanged.count(), 2);

        folderMan->_scheduledFolders.removeAll(delayed);
        folderMan->scheduleFolderWithDelay(delayed, std::chrono::seconds(10));
        auto *const immediateTimer = folderMan->_delayedFolderSchedules.value(delayed);
        QVERIFY(immediateTimer);
        // A legitimate zero-delay admission supersedes the older delayed request.
        folderMan->scheduleFolderWithDelay(delayed, std::chrono::seconds::zero());
        QVERIFY(!folderMan->_delayedFolderSchedules.contains(delayed));
        QVERIFY(!immediateTimer->isActive());
        QVERIFY(QMetaObject::invokeMethod(immediateTimer, "timeout", Qt::DirectConnection));
        QCOMPARE(folderMan->scheduleQueue().size(), 2);
        QCOMPARE(folderMan->scheduleQueue().constFirst(), queued);
        QCOMPARE(folderMan->scheduleQueue().constLast(), delayed);
        QCOMPARE(queueChanged.count(), 3);

        folderMan->_scheduledFolders.removeAll(delayed);
        folderMan->scheduleFolderWithDelay(delayed, std::chrono::seconds(10));
        auto *const eligibleTimer = folderMan->_delayedFolderSchedules.value(delayed);
        QVERIFY(eligibleTimer);
        eligibleTimer->stop();
        QVERIFY(QMetaObject::invokeMethod(eligibleTimer, "timeout", Qt::DirectConnection));
        QVERIFY(!folderMan->_delayedFolderSchedules.contains(delayed));
        QCOMPARE(folderMan->scheduleQueue().size(), 2);
        QCOMPARE(folderMan->scheduleQueue().constFirst(), queued);
        QCOMPARE(folderMan->scheduleQueue().constLast(), delayed);
        QCOMPARE(queueChanged.count(), 4);

        QVERIFY(QMetaObject::invokeMethod(eligibleTimer, "timeout", Qt::DirectConnection));
        QCOMPARE(folderMan->scheduleQueue().size(), 2);
        QCOMPARE(queueChanged.count(), 4);
    }

    void testFileDetailsTracksChangesAfterAtomicReplacement()
    {
        QTemporaryDir configDir;
        QVERIFY(configDir.isValid());
        QVERIFY(ConfigFile::setConfDir(configDir.path()));
        FolderMan::resetInstance();
        FakeFolder fakeFolder{FileInfo{}};
        const auto resetFolderMan = qScopeGuard([] {
            FolderMan::resetInstance();
        });
        auto *const folderMan = FolderMan::instance();
        auto *const folder = folderMan->addFolder(&fakeFolder.accountState(), folderDefinition(fakeFolder.localPath()));
        QVERIFY(folder);
        folder->setSyncPaused(true);

        fakeFolder.localModifier().insert(u"watched.txt"_s, 7, 'A');
        const auto path = fakeFolder.localPath() + u"watched.txt"_s;
        auto record = SyncJournalFileRecord{};
        record._path = "watched.txt"_ba;
        record._fileId = "42oc123xyz987e"_ba;
        record._inode = 1;
        record._modtime = QDateTime::currentSecsSinceEpoch();
        record._type = ItemTypeFile;
        record._etag = "etag"_ba;
        QVERIFY(folder->journalDb()->setFileRecord(record));

        FileDetails details;
        details.setLocalPath(path);
        QCOMPARE(details.sizeString(), QLocale().formattedDataSize(7));
        QSignalSpy changes(&details, &FileDetails::fileChanged);

        QSaveFile replacement(path);
        QVERIFY(replacement.open(QIODevice::WriteOnly));
        QCOMPARE(replacement.write(QByteArray(11, 'B')), 11);
        QVERIFY(replacement.commit());
        QTRY_VERIFY(!changes.isEmpty());
        QCOMPARE(details.sizeString(), QLocale().formattedDataSize(11));

        auto &watcher = FileDetailsTestAccess::watcher(details);
        QVERIFY(watcher.files().contains(path));

        // Model an event for a backend that drops its file watch on replacement.
        // Restoring the watch must not depend on the next native notification.
        QVERIFY(watcher.removePath(path));
        QVERIFY(QMetaObject::invokeMethod(&details, "refreshFileDetails", Qt::DirectConnection));
        QVERIFY(watcher.files().contains(path));
        QCOMPARE(details.sizeString(), QLocale().formattedDataSize(11));

        changes.clear();
        QFile append(path);
        QVERIFY(append.open(QIODevice::WriteOnly | QIODevice::Append));
        QCOMPARE(append.write(QByteArray(8, 'C')), 8);
        append.close();
        QTRY_VERIFY(!changes.isEmpty());
        QCOMPARE(details.sizeString(), QLocale().formattedDataSize(19));
    }

    void internalLinkSocketAction()
    {
        QTemporaryDir configDir;
        QVERIFY(configDir.isValid());
        ConfigFile::setConfDir(configDir.path());
        FolderMan::resetInstance();
        _fm = FolderMan::instance();
        FakeFolder fakeFolder{FileInfo{}};
        const auto cleanupFolders = qScopeGuard([this] {
            _fm->unloadAndDeleteAllFolders();
        });
        const auto account = fakeFolder.account();
        account->setUrl(QUrl{u"https://example.com/nextcloud"_s});
        const auto folder = _fm->addFolder(&fakeFolder.accountState(), folderDefinition(fakeFolder.localPath()));
        QVERIFY(folder);
        folder->setSyncPaused(true);

        const auto fakeFileId = std::make_shared<QByteArray>("73"_ba);
        const auto finishedPropfinds = std::make_shared<int>(0);

        SyncJournalFileRecord record;
        record._path = "file.txt"_ba;
        record._fileId = "42oc123xyz987e"_ba;
        record._inode = 1;
        record._modtime = QDateTime::currentSecsSinceEpoch();
        record._type = ItemTypeFile;
        record._etag = "etag"_ba;
        QVERIFY(folder->journalDb()->setFileRecord(record));

        const auto fakeQnamOverride = [this, fakeFileId, finishedPropfinds](const QNetworkAccessManager::Operation op, const QNetworkRequest &req, QIODevice *device) {
            Q_UNUSED(device)
            QNetworkReply *reply = nullptr;

            const auto reqVerb = req.attribute(QNetworkRequest::CustomVerbAttribute).toString();

            const auto reqUrl = req.url();
            const auto reqPath = reqUrl.path();

            if (reqVerb == QStringLiteral("PROPFIND") && reqPath.endsWith(QStringLiteral("file.txt"))) {
                const auto body = "<?xml version=\"1.0\" encoding=\"utf-8\" ?>\n"
                    "<d:multistatus xmlns:d=\"DAV:\" xmlns:oc=\"http://owncloud.org/ns\">\n"
                    "  <d:response>\n"
                    "    <d:href>" + reqPath.toUtf8() + "</d:href>\n"
                    "    <d:propstat>\n"
                    "      <d:prop>\n"
                    "        <oc:fileid>" + *fakeFileId + "</oc:fileid>\n"
                    "      </d:prop>\n"
                    "    </d:propstat>\n"
                    "    <d:status>HTTP/1.1 200 OK</d:status>\n"
                    "  </d:response>\n"
                    "</d:multistatus>\n";
                reply = new FakePropfindReply(body, op, req, this);
                connect(reply, &QNetworkReply::finished, this, [finishedPropfinds] { ++*finishedPropfinds; });
            }

            return reply;
        };
        fakeFolder.setServerOverride(fakeQnamOverride);

        _openedInternalLinks.clear();
        QDesktopServices::setUrlHandler(u"https"_s, this, "captureInternalLink");
        const auto cleanupHandler = qScopeGuard([] {
            QDesktopServices::unsetUrlHandler(u"https"_s);
        });
        const auto openLink = [this](const QString &path) {
            auto *listener = static_cast<OCC::SocketListener *>(nullptr);
            return QMetaObject::invokeMethod(_fm->socketApi(),
                                                 "command_OPEN_PRIVATE_LINK",
                                                 Qt::DirectConnection,
                                                 QGenericArgument("QString", &path),
                                                 QGenericArgument("OCC::SocketListener*", &listener));
        };
        const auto localFile = fakeFolder.localPath() + u"file.txt"_s;
        account->setCapabilities({});
        QVERIFY(openLink(localFile));
        QTRY_COMPARE(_openedInternalLinks, QList<QUrl>{QUrl{u"https://example.com/nextcloud/index.php/f/73"_s}});

        account->setCapabilities({{u"globalscale"_s, QVariantMap{{u"token"_s, u"abc123"_s}}}});
        QVERIFY(openLink(localFile));
        QTRY_COMPARE(_openedInternalLinks.size(), 2);
        QCOMPARE(_openedInternalLinks.last(), QUrl{u"https://example.com/nextcloud/index.php/gf/abc123/73"_s});

        QVERIFY(openLink(configDir.path() + u"/outside.txt"_s));
        QVERIFY(openLink(fakeFolder.localPath() + u"missing.txt"_s));
        fakeFileId->clear();
        QVERIFY(openLink(localFile));
        QTRY_COMPARE(*finishedPropfinds, 3);
        QCOMPARE(_openedInternalLinks.size(), 2);
        SyncJournalFileRecord preserved;
        QVERIFY(folder->journalDb()->getFileRecord(u"file.txt"_s, &preserved));
        QCOMPARE(preserved._fileId, record._fileId);
    }

    void browserFilesActionForDirectEditor()
    {
        QTemporaryDir configDir;
        QVERIFY(configDir.isValid());
        QVERIFY(ConfigFile::setConfDir(configDir.path()));
        FolderMan::resetInstance();
        _fm = FolderMan::instance();

        FileInfo seed;
        seed.insert(u"file.txt"_s);
        FakeFolder fakeFolder{seed};
        const auto cleanupFolders = qScopeGuard([this] {
            _fm->unloadAndDeleteAllFolders();
        });
        const auto account = fakeFolder.account();
        const auto folder = _fm->addFolder(&fakeFolder.accountState(), folderDefinition(fakeFolder.localPath()));
        QVERIFY(folder);
        folder->setSyncPaused(true);

        SyncJournalFileRecord record;
        record._path = "file.txt"_ba;
        record._fileId = "42oc123xyz987e"_ba;
        record._inode = 1;
        record._modtime = QDateTime::currentSecsSinceEpoch();
        record._type = ItemTypeFile;
        record._etag = "etag"_ba;
        QVERIFY(folder->journalDb()->setFileRecord(record));

        QBuffer messages;
        QVERIFY(messages.open(QIODevice::ReadWrite));
        SocketListener listener{&messages};
        auto *listenerPtr = &listener;
        const QString localFile = fakeFolder.localPath() + u"file.txt"_s;
        QVERIFY(QFileInfo(localFile).isFile());
        const auto fetchMenu = [&] {
            messages.buffer().clear();
            return messages.seek(0)
                && QMetaObject::invokeMethod(_fm->socketApi(),
                    "command_GET_MENU_ITEMS",
                    Qt::DirectConnection,
                    Q_ARG(QString, localFile),
                    Q_ARG(OCC::SocketListener*, listenerPtr));
        };
        const auto menuRows = [&] {
            return QString::fromUtf8(messages.data()).split(u'\n');
        };

#ifdef Q_OS_WIN
        const auto openInBrowser = u"Open in browser"_s;
#else
        const auto openInBrowser = u"Open in Browser"_s;
#endif
        const QString edit = u"MENU_ITEM:EDIT::"_s + openInBrowser;
        const auto privateLink = u"MENU_ITEM:OPEN_PRIVATE_LINK::"_s;
        const QString showInFiles = privateLink + u"Show in Nextcloud Files"_s;

        account->setCapabilities({});
        QVERIFY(fetchMenu());
        QCOMPARE(menuRows().filter(privateLink), QStringList{privateLink + openInBrowser});
        QVERIFY(!menuRows().contains(edit));

        const auto editors = QJsonDocument::fromJson(R"({"ocs":{"data":{"editors":{"example":{"id":"example","name":"Example","mimetypes":["text/plain"]}}}}})");
        QVERIFY(!editors.isNull());
        QVERIFY(QMetaObject::invokeMethod(account.data(), "slotDirectEditingRecieved", Qt::DirectConnection, Q_ARG(QJsonDocument, editors)));
        QVERIFY(fetchMenu());
        QVERIFY(menuRows().contains(edit));
        QCOMPARE(menuRows().filter(privateLink), QStringList{showInFiles});

        record._fileId.clear();
        QVERIFY(folder->journalDb()->setFileRecord(record));
        QVERIFY(fetchMenu());
        QVERIFY(menuRows().contains(edit));
        QVERIFY(menuRows().filter(u"MENU_ITEM:OPEN_PRIVATE_LINK:"_s).isEmpty());
    }

    void testDeleteEncryptedFiles()
    {
        FolderMan::resetInstance();
        _fm = FolderMan::instance();

        FakeFolder fakeFolder{FileInfo::A12_B12_C12_S12()};
        QCOMPARE(fakeFolder.currentLocalState().children.count(), 4);

        ItemCompletedSpy completeSpy(fakeFolder);
        fakeFolder.localModifier().mkdir("encrypted");
        fakeFolder.localModifier().setE2EE("encrypted", true);
        fakeFolder.remoteModifier().mkdir("encrypted");
        fakeFolder.remoteModifier().setE2EE("encrypted", true);

        const auto fakeFileInfo = fakeFolder.remoteModifier().find("encrypted");
        QVERIFY(fakeFileInfo);
        QVERIFY(fakeFileInfo->isEncrypted);
        QCOMPARE(fakeFolder.currentLocalState().children.count(), 5);

        const auto fakeFileId = fakeFileInfo->fileId;
        const auto fakeQnam = new FakeQNAM({});
        // Let's avoid the null filename assert in the default FakeQNAM request creation
        const auto fakeQnamOverride = [this, fakeFileId](const QNetworkAccessManager::Operation op, const QNetworkRequest &req, QIODevice *device) {
            Q_UNUSED(device)
            QNetworkReply *reply = nullptr;

            const auto reqUrl = req.url();
            const auto reqRawPath = reqUrl.path();
            const auto reqPath = reqRawPath.startsWith("/owncloud/") ? reqRawPath.mid(10) : reqRawPath;

            if (reqPath.startsWith(QStringLiteral("ocs/v2.php/apps/end_to_end_encryption/api/v1/meta-data/"))) {
                const auto splitUrlPath = reqPath.split('/');
                const auto fileId = splitUrlPath.last();

                const QUrlQuery urlQuery(req.url());
                const auto formatParam = urlQuery.queryItemValue(QStringLiteral("format"));

                if(fileId == fakeFileId && formatParam == QStringLiteral("json")) {
                    reply = new FakePayloadReply(op, req, QJsonDocument().toJson(), this);
                } else {
                    reply = new FakeErrorReply(op, req, this, 400, fake400Response);
                }
            }

            return reply;
        };
        fakeFolder.setServerOverride(fakeQnamOverride);
        fakeQnam->setOverride(fakeQnamOverride);

        const auto account = Account::create();
        const auto capabilities = QVariantMap {
            {QStringLiteral("end-to-end-encryption"), QVariantMap {
                {QStringLiteral("enabled"), true},
                {QStringLiteral("api-version"), QString::number(2.0)},
            }},
        };
        account->setCapabilities(capabilities);
        account->setCredentials(new FakeCredentials{fakeQnam});
        account->setUrl(QUrl(("owncloud://somehost/owncloud")));
        const auto accountState = new FakeAccountState(account);
        QVERIFY(accountState->isConnected());

        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());

        auto folderDef = folderDefinition(fakeFolder.localPath());
        folderDef.targetPath = "";
        const auto folder = FolderMan::instance()->addFolder(accountState, folderDef);
        QVERIFY(folder);

        qRegisterMetaType<OCC::SyncResult>("SyncResult");
        QSignalSpy folderSyncDone(folder, &Folder::syncFinished);

        QDir dir(folder->path() + QStringLiteral("encrypted"));
        QVERIFY(dir.exists());
        QVERIFY(fakeFolder.remoteModifier().find("encrypted"));
        QVERIFY(fakeFolder.currentLocalState().find("encrypted"));
        QCOMPARE(fakeFolder.currentLocalState().children.count(), 5);

        // Rather than go through the pain of trying to replicate the E2EE response from
        // the server, let's just manually set the encryption bool in the folder journal
        SyncJournalFileRecord rec;
        QVERIFY(folder->journalDb()->getFileRecord(QStringLiteral("encrypted"), &rec));
        rec._modtime = QDateTime::currentSecsSinceEpoch();
        rec._e2eEncryptionStatus = SyncJournalFileRecord::EncryptionStatus::EncryptedMigratedV2_0;
        rec._path = QStringLiteral("encrypted").toUtf8();
        rec._type = CSyncEnums::ItemTypeDirectory;
        QVERIFY(folder->journalDb()->setFileRecord(rec));

        SyncJournalFileRecord updatedRec;
        QVERIFY(folder->journalDb()->getFileRecord(QStringLiteral("encrypted"), &updatedRec));
        QVERIFY(updatedRec.isE2eEncrypted());
        QVERIFY(updatedRec.isDirectory());

        FolderMan::instance()->removeE2eFiles(account);

        if (folderSyncDone.isEmpty()) {
            QVERIFY(folderSyncDone.wait());
        }

        QVERIFY(fakeFolder.currentRemoteState().find("encrypted"));
        QVERIFY(!fakeFolder.currentLocalState().find("encrypted"));
        QCOMPARE(fakeFolder.currentLocalState().children.count(), 4);
    }

    void testLeaveShare()
    {
        FolderMan::resetInstance();
        _fm = FolderMan::instance();

        QTemporaryDir dir;
        ConfigFile::setConfDir(dir.path()); // we don't want to pollute the user's config file

        constexpr auto firstSharePath = "A/sharedwithme_A.txt";
        constexpr auto secondSharePath = "A/B/sharedwithme_B.data";

        // Account owns the network manager created by FakeCredentials.
        auto *const fakeQnam = new FakeQNAM({});
        const auto account = Account::create();
        account->setCredentials(new FakeCredentials{fakeQnam});
        account->setUrl(QUrl(("http://example.de")));
        auto *const accountManager = AccountManager::instance();
        auto *const accountState = accountManager->addAccount(account);

        FakeFolder fakeFolder{FileInfo{}};
        const auto cleanupAccount = qScopeGuard([this, fakeQnam, accountManager, accountState] {
            fakeQnam->setOverride({});
            _fm->unloadAndDeleteAllFolders();
            // Test teardown should not start an app-token deletion job.
            accountManager->removeAccountState(accountState);
        });
        fakeFolder.remoteModifier().mkdir("A");

        fakeFolder.remoteModifier().insert(firstSharePath, 100);
        const auto firstShare = fakeFolder.remoteModifier().find(firstSharePath);
        QVERIFY(firstShare);
        firstShare->permissions.setPermission(OCC::RemotePermissions::CanRead);
        firstShare->permissions.setPermission(OCC::RemotePermissions::IsShared);

        fakeFolder.remoteModifier().mkdir("A/B");

        fakeFolder.remoteModifier().insert(secondSharePath, 100);
        const auto secondShare = fakeFolder.remoteModifier().find(secondSharePath);
        QVERIFY(secondShare);
        secondShare->permissions.setPermission(OCC::RemotePermissions::CanRead);
        secondShare->permissions.setPermission(OCC::RemotePermissions::IsShared);

        FolderMan *folderman = FolderMan::instance();
        QCOMPARE(folderman, _fm.get());
        const auto folder = folderman->addFolder(accountState, folderDefinition(fakeFolder.localPath()));
        QVERIFY(folder);

        auto realFolder = FolderMan::instance()->folderForPath(fakeFolder.localPath());
        QVERIFY(realFolder);

        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());

        fakeQnam->setOverride([this, accountState, &fakeFolder](QNetworkAccessManager::Operation op, const QNetworkRequest &req, QIODevice *device) {
            Q_UNUSED(device);
            QNetworkReply *reply = nullptr;

            if (op != QNetworkAccessManager::DeleteOperation) {
                reply = new FakeErrorReply(op, req, this, 405);
                return reply;
            }

            if (req.url().path().isEmpty()) {
                reply = new FakeErrorReply(op, req, this, 404);
                return reply;
            }

            const auto filePathRelative = req.url().path().remove(accountState->account()->davPath());

            const auto foundFileInRemoteFolder = fakeFolder.remoteModifier().find(filePathRelative);

            if (filePathRelative.isEmpty() || !foundFileInRemoteFolder) {
                reply = new FakeErrorReply(op, req, this, 404);
                return reply;
            }

           fakeFolder.remoteModifier().remove(filePathRelative);
           reply = new FakePayloadReply(op, req, {}, nullptr);

           Q_EMIT incomingShareDeleted();

           return reply;
        });

        QSignalSpy incomingShareDeletedSignal(this, &TestFolderMan::incomingShareDeleted);

        // verify first share gets deleted
        folderman->leaveShare(fakeFolder.localPath() + firstSharePath);
        QCOMPARE(incomingShareDeletedSignal.count(), 1);
        QVERIFY(!fakeFolder.remoteModifier().find(firstSharePath));
        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());

        // verify no share gets deleted
        folderman->leaveShare(fakeFolder.localPath() + "A/B/notsharedwithme_B.data");
        QCOMPARE(incomingShareDeletedSignal.count(), 1);
        QVERIFY(fakeFolder.remoteModifier().find("A/B/sharedwithme_B.data"));
        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());

        // verify second share gets deleted
        folderman->leaveShare(fakeFolder.localPath() + secondSharePath);
        QCOMPARE(incomingShareDeletedSignal.count(), 2);
        QVERIFY(!fakeFolder.remoteModifier().find(secondSharePath));
        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());
    }

    void testCheckPathValidityWithExistingSyncJournal_data()
    {
        QTest::addColumn<QString>("journalName");
        QTest::newRow("dot") << u".sync_test.db"_s;
        QTest::newRow("dot-underscore") << u"._sync_test.db"_s;
    }

    void testCheckPathValidityWithExistingSyncJournal()
    {
        QFETCH(QString, journalName);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QVERIFY(ConfigFile::setConfDir(dir.path()));
        FolderMan::resetInstance();
        const auto resetFolderMan = qScopeGuard([] {
            FolderMan::resetInstance();
        });
        const auto *folderMan = FolderMan::instance();
        QVERIFY(folderMan->map().isEmpty());

        const QDir root(dir.path());
        QVERIFY(root.mkdir(u"local"_s));
        const auto path = root.filePath(u"local"_s);
        QFile ordinaryFile(QDir(path).filePath(u"notes.txt"_s));
        QVERIFY(ordinaryFile.open(QIODevice::WriteOnly));
        QCOMPARE(ordinaryFile.write("user data"), 9);
        ordinaryFile.close();

        const auto control = folderMan->checkPathValidityForNewFolder(path);
        QCOMPARE(control.first, FolderMan::PathValidityResult::Valid);
        QVERIFY(control.second.isEmpty());

        QFile journal(QDir(path).filePath(journalName));
        const QByteArray contents("existing sync state");
        QVERIFY(journal.open(QIODevice::WriteOnly));
        QCOMPARE(journal.write(contents), contents.size());
        journal.close();

        const auto result = folderMan->checkPathValidityForNewFolder(path);
        QCOMPARE(result.first, FolderMan::PathValidityResult::ErrorRecursiveValidity);
        QCOMPARE(result.second, u"A sync journal file was found in %1. Choose a different location."_s.arg(QDir::toNativeSeparators(path)));
        QVERIFY(folderMan->map().isEmpty());
        QVERIFY(journal.open(QIODevice::ReadOnly));
        QCOMPARE(journal.readAll(), contents);
        QVERIFY(ordinaryFile.open(QIODevice::ReadOnly));
        QCOMPARE(ordinaryFile.readAll(), QByteArray("user data"));
    }

    void testCheckPathValidityForNewFolder()
    {
        FolderMan::resetInstance();
        _fm = FolderMan::instance();

#ifdef Q_OS_WIN
        Utility::NtfsPermissionLookupRAII ntfs_perm;
#endif
        QTemporaryDir dir;
        ConfigFile::setConfDir(dir.path()); // we don't want to pollute the user's config file
        QVERIFY(dir.isValid());
        QDir dir2(dir.path());
        QVERIFY(dir2.mkpath("sub/ownCloud1/folder/f"));
        QVERIFY(dir2.mkpath("ownCloud2"));
        QVERIFY(dir2.mkpath("sub/free"));
        QVERIFY(dir2.mkpath("free2/sub"));
        {
            QFile f(dir.path() + "/sub/file.txt");
            const auto openResult = f.open(QFile::WriteOnly);
            if (!openResult) {
                qWarning() << "Failed to create file:" << dir.path() + "/sub/file.txt";
                return;
            }
            f.write("hello");
        }
        QString dirPath = dir2.canonicalPath();

        AccountPtr account = Account::create();
        QUrl url("http://example.de");
        auto *cred = new HttpCredentialsTest("testuser", "secret");
        account->setCredentials(cred);
        account->setUrl( url );

        AccountStatePtr newAccountState(new AccountState(account));
        FolderMan *folderman = FolderMan::instance();
        QCOMPARE(folderman, _fm.get());
        QVERIFY(folderman->addFolder(newAccountState.data(), folderDefinition(dirPath + "/sub/ownCloud1")));
        QVERIFY(folderman->addFolder(newAccountState.data(), folderDefinition(dirPath + "/ownCloud2")));

        const auto folderList = folderman->map();

        for (const auto &folder : folderList) {
            QVERIFY(!folder->isSyncRunning());
        }

        // those should be allowed
        // QString FolderMan::checkPathValidityForNewFolder(const QString& path, const QUrl &serverUrl, bool forNewDirectory).second

        QCOMPARE(folderman->checkPathValidityForNewFolder(dirPath + "/sub/free").second, QString());
        QCOMPARE(folderman->checkPathValidityForNewFolder(dirPath + "/free2/").second, QString());
        // Not an existing directory -> Ok
        QCOMPARE(folderman->checkPathValidityForNewFolder(dirPath + "/sub/bliblablu").second, QString());
        QCOMPARE(folderman->checkPathValidityForNewFolder(dirPath + "/sub/free/bliblablu").second, QString());
        // QCOMPARE(folderman->checkPathValidityForNewFolder(dirPath + "/sub/bliblablu/some/more").second, QString());

        // A file -> Error
        QVERIFY(!folderman->checkPathValidityForNewFolder(dirPath + "/sub/file.txt").second.isNull());

        // There are folders configured in those folders, url needs to be taken into account: -> ERROR
        QUrl url2(url);
        const QString user = account->credentials()->user();
        url2.setUserName(user);

        // The following both fail because they refer to the same account (user and url)
        QVERIFY(!folderman->checkPathValidityForNewFolder(dirPath + "/sub/ownCloud1", url2).second.isNull());
        QVERIFY(!folderman->checkPathValidityForNewFolder(dirPath + "/ownCloud2/", url2).second.isNull());

        // Existing journals are checked before the account or registered folder conflicts.
        QUrl url3("http://anotherexample.org");
        url3.setUserName("dummy");
        const auto journalError = u"A sync journal file was found in %1. Choose a different location."_s;
        QCOMPARE(folderman->checkPathValidityForNewFolder(dirPath + "/sub/ownCloud1", url3).second, journalError.arg(QDir::toNativeSeparators(dirPath + "/sub/ownCloud1")));
        QCOMPARE(folderman->checkPathValidityForNewFolder(dirPath + "/ownCloud2", url3).second, journalError.arg(QDir::toNativeSeparators(dirPath + "/ownCloud2")));

        // The parent has no journal directly inside it, but contains registered sync folders.
        const auto containingFolder = folderman->checkPathValidityForNewFolder(dirPath);
        QCOMPARE(containingFolder.first, FolderMan::PathValidityResult::ErrorContainsFolder);
        QCOMPARE(containingFolder.second, u"Please choose a different location. %1 is already being used as a sync folder."_s.arg(QDir::toNativeSeparators(dirPath)));
        QVERIFY(!folderman->checkPathValidityForNewFolder(dirPath + "/sub/ownCloud1/folder").second.isNull());
        QVERIFY(!folderman->checkPathValidityForNewFolder(dirPath + "/sub/ownCloud1/f").second.isNull());

#ifndef Q_OS_WIN // no links on windows, no permissions
        // make a bunch of links
        QVERIFY(QFile::link(dirPath + "/sub/free", dirPath + "/link1"));
        QVERIFY(QFile::link(dirPath + "/sub", dirPath + "/link2"));
        QVERIFY(QFile::link(dirPath + "/sub/ownCloud1", dirPath + "/link3"));
        QVERIFY(QFile::link(dirPath + "/sub/ownCloud1/folder", dirPath + "/link4"));

        // Ok
        QVERIFY(folderman->checkPathValidityForNewFolder(dirPath + "/link1").second.isNull());
        QVERIFY(folderman->checkPathValidityForNewFolder(dirPath + "/link2/free").second.isNull());

        // Not Ok
        QVERIFY(!folderman->checkPathValidityForNewFolder(dirPath + "/link2").second.isNull());

        // link 3 points to a folder containing a journal; a different account does not bypass this check.
        QVERIFY(!folderman->checkPathValidityForNewFolder(dirPath + "/link3", url2).second.isNull());
        QCOMPARE(folderman->checkPathValidityForNewFolder(dirPath + "/link3", url3).second, journalError.arg(dirPath + "/link3"));

        QVERIFY(!folderman->checkPathValidityForNewFolder(dirPath + "/link4").second.isNull());
        QVERIFY(!folderman->checkPathValidityForNewFolder(dirPath + "/link3/folder").second.isNull());

        // test some non existing sub path (error)
        QVERIFY(!folderman->checkPathValidityForNewFolder(dirPath + "/sub/ownCloud1/some/sub/path").second.isNull());
        QVERIFY(!folderman->checkPathValidityForNewFolder(dirPath + "/ownCloud2/blublu").second.isNull());
        QVERIFY(!folderman->checkPathValidityForNewFolder(dirPath + "/sub/ownCloud1/folder/g/h").second.isNull());
        QVERIFY(!folderman->checkPathValidityForNewFolder(dirPath + "/link3/folder/neu_folder").second.isNull());

        // Subfolder of links
        QVERIFY(folderman->checkPathValidityForNewFolder(dirPath + "/link1/subfolder").second.isNull());
        QVERIFY(folderman->checkPathValidityForNewFolder(dirPath + "/link2/free/subfolder").second.isNull());

        // Should not have the rights
        QVERIFY(!folderman->checkPathValidityForNewFolder("/").second.isNull());
        QVERIFY(!folderman->checkPathValidityForNewFolder("/usr/bin/somefolder").second.isNull());
#endif

#ifdef Q_OS_WIN // drive-letter tests
        if (!QFileInfo("v:/").exists()) {
            QVERIFY(!folderman->checkPathValidityForNewFolder("v:").second.isNull());
            QVERIFY(!folderman->checkPathValidityForNewFolder("v:/").second.isNull());
            QVERIFY(!folderman->checkPathValidityForNewFolder("v:/foo").second.isNull());
        }
        if (QFileInfo("c:/").isWritable()) {
            QVERIFY(folderman->checkPathValidityForNewFolder("c:").second.isNull());
            QVERIFY(folderman->checkPathValidityForNewFolder("c:/").second.isNull());
            QVERIFY(folderman->checkPathValidityForNewFolder("c:/foo").second.isNull());
        }
#endif

        // Invalid paths
        QVERIFY(!folderman->checkPathValidityForNewFolder("").second.isNull());


        // REMOVE ownCloud2 from the filesystem, but keep a folder sync'ed to it.
        QDir(dirPath + "/ownCloud2/").removeRecursively();
        QVERIFY(!folderman->checkPathValidityForNewFolder(dirPath + "/ownCloud2/blublu").second.isNull());
        QVERIFY(!folderman->checkPathValidityForNewFolder(dirPath + "/ownCloud2/sub/subsub/sub").second.isNull());
    }

    void testFindGoodPathForNewSyncFolder()
    {
        FolderMan::resetInstance();
        _fm = FolderMan::instance();

        // SETUP

        QTemporaryDir dir;
        ConfigFile::setConfDir(dir.path()); // we don't want to pollute the user's config file
        QVERIFY(dir.isValid());
        QDir dir2(dir.path());
        QVERIFY(dir2.mkpath("sub/ownCloud1/folder/f"));
        QVERIFY(dir2.mkpath("ownCloud"));
        QVERIFY(dir2.mkpath("ownCloud2"));
        QVERIFY(dir2.mkpath("ownCloud2/foo"));
        QVERIFY(dir2.mkpath("sub/free"));
        QVERIFY(dir2.mkpath("free2/sub"));
        QString dirPath = dir2.canonicalPath();

        AccountPtr account = Account::create();
        QUrl url("http://example.de");
        auto *cred = new HttpCredentialsTest("testuser", "secret");
        account->setCredentials(cred);
        account->setUrl( url );
        url.setUserName(cred->user());

        AccountStatePtr newAccountState(new AccountState(account));
        FolderMan *folderman = FolderMan::instance();
        QCOMPARE(folderman, _fm.get());
        QVERIFY(folderman->addFolder(newAccountState.data(), folderDefinition(dirPath + "/sub/ownCloud/")));
        QVERIFY(folderman->addFolder(newAccountState.data(), folderDefinition(dirPath + "/ownCloud2/")));

        // TEST

        QCOMPARE(folderman->findGoodPathForNewSyncFolder(dirPath + "/oc", url, FolderMan::GoodPathStrategy::AllowOnlyNewPath),
                 QString(dirPath + "/oc"));
        QCOMPARE(folderman->findGoodPathForNewSyncFolder(dirPath + "/ownCloud", url, FolderMan::GoodPathStrategy::AllowOnlyNewPath),
                 QString(dirPath + "/ownCloud3"));
        QCOMPARE(folderman->findGoodPathForNewSyncFolder(dirPath + "/ownCloud2", url, FolderMan::GoodPathStrategy::AllowOnlyNewPath),
                 QString(dirPath + "/ownCloud22"));
        QCOMPARE(folderman->findGoodPathForNewSyncFolder(dirPath + "/ownCloud2/foo", url, FolderMan::GoodPathStrategy::AllowOnlyNewPath),
                 QString(dirPath + "/ownCloud2/foo"));
        QCOMPARE(folderman->findGoodPathForNewSyncFolder(dirPath + "/ownCloud2/bar", url, FolderMan::GoodPathStrategy::AllowOnlyNewPath),
                 QString(dirPath + "/ownCloud2/bar"));
        QCOMPARE(folderman->findGoodPathForNewSyncFolder(dirPath + "/sub", url, FolderMan::GoodPathStrategy::AllowOnlyNewPath),
                 QString(dirPath + "/sub2"));

        // REMOVE ownCloud2 from the filesystem, but keep a folder sync'ed to it.
        // We should still not suggest this folder as a new folder.
        QDir(dirPath + "/ownCloud2/").removeRecursively();
        QCOMPARE(folderman->findGoodPathForNewSyncFolder(dirPath + "/ownCloud", url, FolderMan::GoodPathStrategy::AllowOnlyNewPath),
            QString(dirPath + "/ownCloud3"));
        QCOMPARE(folderman->findGoodPathForNewSyncFolder(dirPath + "/ownCloud2", url, FolderMan::GoodPathStrategy::AllowOnlyNewPath),
            QString(dirPath + "/ownCloud22"));
    }

    void testProcessingFileIdsPushNotification()
    {
        FolderMan::resetInstance();
        _fm = FolderMan::instance();

        QTemporaryDir tempDir;
        ConfigFile::setConfDir(tempDir.path()); // we don't want to pollute the user's config file
        QVERIFY(tempDir.isValid());
        QDir dir(tempDir.path());
        QVERIFY(dir.mkpath("user1_root"));
        QVERIFY(dir.mkpath("user1_subfolder"));
        QVERIFY(dir.mkpath("user2_root"));
        const auto dirPath = dir.canonicalPath();

        const auto createAccount = [](const QString &userName) -> AccountState * {
            auto account = Account::create();
            auto credentials = new FakeCredentials{new FakeQNAM({})};
            credentials->setUserName(userName);
            account->setCredentials(credentials);
            account->setUrl(QUrl{"http://nextcloud.test"});
            return new FakeAccountState(account);
        };

        auto user1 = createAccount("user1");
        auto user2 = createAccount("user2");

        const auto addFolderForTesting = [this, &dirPath](AccountState *account,
                                                          const QString &alias,
                                                          const QString &localPath,
                                                          const QString &targetPath,
                                                          const QByteArray &instanceId,
                                                          const QList<qint64> &fileIds) {
            FolderDefinition definition;
            definition.alias = alias;
            definition.localPath = dirPath + localPath;
            definition.targetPath = targetPath;

            auto folder = _fm->addFolder(account, definition);
            QVERIFY(folder);

            auto journal = folder->journalDb();
            for (const auto &fileId : fileIds) {
                SyncJournalFileRecord record;
                record._fileId = u"%1"_s.arg(fileId, 8, 10, '0'_L1).toLatin1() + instanceId;
                record._modtime = QDateTime::currentSecsSinceEpoch();
                record._path = u"item%1"_s.arg(fileId).toLocal8Bit();
                record._type = ItemTypeFile;
                record._etag = "etag"_ba;
                QVERIFY(journal->setFileRecord(record));
            }
        };

        const auto verifyFolderSyncChangesOnReceivedFileIdNotification = [this](AccountState * const user, const QList<qint64> &fileIds, const QStringList &expectedFolderAliasesToSync) -> void {
            QStringList folderAliasesToBeSynced = {};

            _fm->_scheduledFolders.clear();
            QSignalSpy spy(_fm.get(), &FolderMan::folderSyncStateChange);

            // the account received a push notification about for specific file ids
            _fm->slotProcessFileIdsPushNotification(user->account().get(), fileIds);

            // expect the sync state for all folders of that account containing this file id to change
            QCOMPARE(spy.size(), expectedFolderAliasesToSync.size());

            for (const auto &signalParameters : std::as_const(spy)) {
                QVERIFY(signalParameters.size() == 1);
                const auto folderAlias = signalParameters.front().value<Folder *>()->alias();
                QVERIFY2(
                    expectedFolderAliasesToSync.contains(folderAlias),
                    qPrintable("Unexpected folder alias '%1'; expected were [%2]"_L1.arg(folderAlias, expectedFolderAliasesToSync.join(", ")))
                );
                folderAliasesToBeSynced.append(folderAlias);
            }

            // all expected folders received a sync request!
            folderAliasesToBeSynced.sort();
            QCOMPARE(folderAliasesToBeSynced, expectedFolderAliasesToSync);
        };

        const auto digitLeadingInstanceId = "123xyz987e"_ba;
        const auto numericInstanceId = "123"_ba;
        addFolderForTesting(user1, u"0"_s, u"/user1_root"_s, u"/"_s, digitLeadingInstanceId, {11, 12, 13, 50, 603493314});
        addFolderForTesting(user1, u"1"_s, u"/user1_subfolder"_s, u"/subfolder"_s, digitLeadingInstanceId, {16, 17, 18, 50});
        addFolderForTesting(user2, u"2"_s, u"/user2_root"_s, u"/"_s, numericInstanceId, {21, 22, 23, 50});

        const auto root1 = _fm->folder(u"0"_s);
        const auto subfolder1 = _fm->folder(u"1"_s);
        const auto root2 = _fm->folder(u"2"_s);
        QVERIFY(root1);
        QVERIFY(subfolder1);
        QVERIFY(root2);

        verifyFolderSyncChangesOnReceivedFileIdNotification(user1, {404}, {});
        verifyFolderSyncChangesOnReceivedFileIdNotification(user1, {}, {});

        Q_EMIT root1->syncEngine().rootFileIdReceived(10, {});
        verifyFolderSyncChangesOnReceivedFileIdNotification(user1, {404}, {});
        verifyFolderSyncChangesOnReceivedFileIdNotification(user1, {11}, {});
        verifyFolderSyncChangesOnReceivedFileIdNotification(user1, {10}, {u"0"_s});

        Q_EMIT root1->syncEngine().rootFileIdReceived(10, digitLeadingInstanceId);
        Q_EMIT subfolder1->syncEngine().rootFileIdReceived(15, digitLeadingInstanceId);
        Q_EMIT root2->syncEngine().rootFileIdReceived(20, numericInstanceId);

        verifyFolderSyncChangesOnReceivedFileIdNotification(user1, {10}, {u"0"_s});
        verifyFolderSyncChangesOnReceivedFileIdNotification(user1, {11}, {u"0"_s});
        verifyFolderSyncChangesOnReceivedFileIdNotification(user1, {13, 11}, {u"0"_s});
        verifyFolderSyncChangesOnReceivedFileIdNotification(user1, {603493314}, {u"0"_s});
        verifyFolderSyncChangesOnReceivedFileIdNotification(user1, {11123}, {});
        verifyFolderSyncChangesOnReceivedFileIdNotification(user1, {15}, {u"1"_s});
        verifyFolderSyncChangesOnReceivedFileIdNotification(user1, {16}, {u"1"_s});
        verifyFolderSyncChangesOnReceivedFileIdNotification(user1, {18, 16}, {u"1"_s});
        verifyFolderSyncChangesOnReceivedFileIdNotification(user1, {15, 11}, {u"0"_s, u"1"_s});
        verifyFolderSyncChangesOnReceivedFileIdNotification(user1, {11, 16, 21}, {u"0"_s, u"1"_s});
        verifyFolderSyncChangesOnReceivedFileIdNotification(user1, {50}, {u"0"_s, u"1"_s});
        verifyFolderSyncChangesOnReceivedFileIdNotification(user1, {20, 21, 22, 23, 404}, {});

        verifyFolderSyncChangesOnReceivedFileIdNotification(user2, {20}, {u"2"_s});
        verifyFolderSyncChangesOnReceivedFileIdNotification(user2, {21}, {u"2"_s});
        verifyFolderSyncChangesOnReceivedFileIdNotification(user2, {23, 21}, {u"2"_s});
        verifyFolderSyncChangesOnReceivedFileIdNotification(user2, {11, 16, 21}, {u"2"_s});
        verifyFolderSyncChangesOnReceivedFileIdNotification(user2, {50}, {u"2"_s});
        verifyFolderSyncChangesOnReceivedFileIdNotification(user2, {10, 11, 17, 18, 404}, {});
    }

    void testUnloadAndDeleteAllFolders()
    {
        FolderMan::resetInstance();
        _fm = FolderMan::instance();

        QTemporaryDir dir;
        ConfigFile::setConfDir(dir.path());
        QVERIFY(dir.isValid());
        QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("folder1")));
        QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("folder2")));

        auto account = Account::create();
        account->setCredentials(new FakeCredentials{new FakeQNAM({})});
        account->setUrl(QUrl(QStringLiteral("http://example.de")));
        auto accountState = new FakeAccountState(account);

        const auto folder1 = FolderMan::instance()->addFolder(accountState, folderDefinition(dir.path() + QStringLiteral("/folder1")));
        const auto folder2 = FolderMan::instance()->addFolder(accountState, folderDefinition(dir.path() + QStringLiteral("/folder2")));
        QVERIFY(folder1);
        QVERIFY(folder2);
        QCOMPARE(FolderMan::instance()->map().count(), 2);

        auto socketApi = FolderMan::instance()->socketApi();

        // verifies that calling slotUnregisterPath twice on the same alias doesn't crash
        socketApi->slotUnregisterPath(folder1->alias());
        socketApi->slotUnregisterPath(folder1->alias());

        FolderMan::instance()->unloadAndDeleteAllFolders();

        QCOMPARE(FolderMan::instance()->map().count(), 0);
    }

    void testSetSyncPausedForAllFolders()
    {
        FolderMan::resetInstance();
        _fm = FolderMan::instance();

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ConfigFile::setConfDir(dir.path());
        for (const auto &name : {u"folder1"_s, u"folder2"_s, u"unmanaged"_s}) {
            QVERIFY(QDir(dir.path()).mkpath(name));
        }

        const auto account = Account::create();
        account->setCredentials(new FakeCredentials{new FakeQNAM({})});
        account->setUrl(QUrl(u"http://example.de"_s));
        const auto accountState = AccountManager::instance()->addAccount(account);
        const auto cleanupAccount = qScopeGuard([this, accountState] {
            _fm->unloadAndDeleteAllFolders();
            AccountManager::instance()->removeAccountState(accountState);
        });

        // An account state that is not registered with the AccountManager.
        const auto unmanagedAccount = Account::create();
        unmanagedAccount->setCredentials(new FakeCredentials{new FakeQNAM({})});
        unmanagedAccount->setUrl(QUrl(u"http://example.com"_s));
        const auto unmanagedAccountState = new FakeAccountState(unmanagedAccount);

        const auto folder1 = _fm->addFolder(accountState, folderDefinition(dir.path() + u"/folder1"_s));
        const auto folder2 = _fm->addFolder(accountState, folderDefinition(dir.path() + u"/folder2"_s));
        const auto unmanagedFolder = _fm->addFolder(unmanagedAccountState, folderDefinition(dir.path() + u"/unmanaged"_s));
        QVERIFY(folder1);
        QVERIFY(folder2);
        QVERIFY(unmanagedFolder);
        folder2->setSyncPaused(true);

        _fm->setSyncPausedForAllFolders(true);
        QVERIFY(folder1->syncPaused());
        QVERIFY(folder2->syncPaused());
        QCOMPARE(folder1->syncResult().status(), SyncResult::Paused);
        QVERIFY(!unmanagedFolder->syncPaused());

        // Pausing again keeps the folders paused.
        _fm->setSyncPausedForAllFolders(true);
        QVERIFY(folder1->syncPaused());
        QVERIFY(folder2->syncPaused());

        unmanagedFolder->setSyncPaused(true);
        _fm->setSyncPausedForAllFolders(false);
        QVERIFY(!folder1->syncPaused());
        QVERIFY(!folder2->syncPaused());
        QCOMPARE(folder1->syncResult().status(), SyncResult::NotYetStarted);
        QVERIFY(unmanagedFolder->syncPaused());
    }

    void testPausingDiscoveryPreservesFailureStreak_data()
    {
        QTest::addColumn<bool>("resumeBeforeCompletion");
        QTest::addColumn<bool>("itemFailedBeforePause");
        QTest::newRow("resume-after-completion") << false << false;
        QTest::newRow("resume-before-queued-completion") << true << false;
        QTest::newRow("error-before-fast-resume") << true << true;
    }

    void testPausingDiscoveryPreservesFailureStreak()
    {
        QFETCH(bool, resumeBeforeCompletion);
        QFETCH(bool, itemFailedBeforePause);

        QTemporaryDir configDir;
        QTemporaryDir localDir;
        QVERIFY(configDir.isValid());
        QVERIFY(localDir.isValid());
        QVERIFY(ConfigFile::setConfDir(configDir.path()));
        QFile excludeFile(ConfigFile().excludeFile(ConfigFile::UserScope));
        QVERIFY(excludeFile.open(QIODevice::WriteOnly));
        excludeFile.close();

        FolderMan::resetInstance();
        FakeFolder fakeServer{FileInfo{}};
        const auto resetFolderMan = qScopeGuard([] {
            FolderMan::resetInstance();
        });
        auto *const folderMan = FolderMan::instance();
        folderMan->setSyncEnabled(false);
        auto definition = folderDefinition(localDir.path());
        definition.targetPath.clear();
        auto *const folder = folderMan->addFolder(&fakeServer.accountState(), definition);
        QVERIFY(folder);
        QVERIFY(folder->canSync());

        const auto failedFile = u"a-failed.txt"_s;
        const auto heldFile = u"z-held.txt"_s;
        bool interruptedRun = false;
        int seededServiceUnavailableReplies = 0;
        int heldRequests = 0;
        fakeServer.setServerOverride([&](QNetworkAccessManager::Operation operation, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            const auto path = getFilePathFromUrl(request.url());
            const bool rootListing = request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray() == "PROPFIND"
                && request.rawHeader("Depth") == "1" && path.isEmpty();
            if (!interruptedRun && rootListing) {
                ++seededServiceUnavailableReplies;
                return new FakeErrorReply(operation, request, this, 503);
            }
            const bool download = operation == QNetworkAccessManager::GetOperation;
            if (interruptedRun && itemFailedBeforePause && download && path == failedFile) {
                return new FakeErrorReply(operation, request, this, 403);
            }
            if (interruptedRun && ((!itemFailedBeforePause && rootListing) || (itemFailedBeforePause && download && path == heldFile))) {
                ++heldRequests;
                auto heldRequest = request;
                heldRequest.setTransferTimeout(0);
                return new FakeHangingReply(operation, heldRequest, this);
            }
            return nullptr;
        });
        const auto resetOverride = qScopeGuard([&fakeServer] {
            fakeServer.setServerOverride({});
        });

        QSignalSpy finished(folder, &Folder::syncFinished);
        folder->prepareToSync();
        folder->startSync();
        QTRY_COMPARE(finished.count(), 1);
        QCOMPARE(seededServiceUnavailableReplies, 1);
        QCOMPARE(folder->syncResult().status(), SyncResult::Error);
        QCOMPARE(folder->consecutiveFailingSyncs(), 1);

        interruptedRun = true;
        if (itemFailedBeforePause) {
            fakeServer.remoteModifier().insert(failedFile);
            fakeServer.remoteModifier().insert(heldFile);
        }
        folder->prepareToSync();
        folder->startSync();
        QTRY_COMPARE(heldRequests, 1);
        if (itemFailedBeforePause) {
            QTRY_VERIFY(!folder->syncResult().errorStrings().isEmpty());
        }
        QVERIFY(folder->syncEngine().isSyncRunning());

        QSignalSpy engineFinished(&folder->syncEngine(), &SyncEngine::finished);
        // Same pause and cancellation entry points used by Pause All.
        folder->setSyncPaused(true);
        folder->terminateSyncForPause();
        folder->terminateSyncForPause();
        QCOMPARE(finished.count(), 1);
        if (resumeBeforeCompletion) {
            folder->setSyncPaused(false);
        }

        QTRY_COMPARE(engineFinished.count(), 1);
        QCOMPARE(engineFinished.first().first().toBool(), false);
        QTRY_COMPARE(finished.count(), 2);
        QCOMPARE(folder->consecutiveFailingSyncs(), itemFailedBeforePause ? 2 : 1);
        if (!resumeBeforeCompletion) {
            QCOMPARE(folder->syncResult().status(), SyncResult::Paused);
            folder->setSyncPaused(false);
        }
        QVERIFY(folderMan->scheduleQueue().contains(folder));
        if (itemFailedBeforePause) {
            return;
        }

        fakeServer.setServerOverride({});
        folder->prepareToSync();
        folder->startSync();
        QTRY_COMPARE(finished.count(), 3);
        QCOMPARE(folder->syncResult().status(), SyncResult::Success);
        QCOMPARE(folder->consecutiveFailingSyncs(), 0);
    }

    void testTrayOverallStatusWithPausedFolder_data()
    {
        QTest::addColumn<SyncResult::Status>("firstStatus");
        QTest::addColumn<SyncResult::Status>("otherStatus");
        QTest::addColumn<bool>("includeError");
        QTest::addColumn<SyncResult::Status>("expected");

        QTest::newRow("running") << SyncResult::Paused << SyncResult::SyncRunning << false << SyncResult::SyncRunning;
        QTest::newRow("preparing") << SyncResult::Paused << SyncResult::SyncPrepare << false << SyncResult::SyncRunning;
        QTest::newRow("running while another aborts") << SyncResult::SyncAbortRequested << SyncResult::SyncRunning << false << SyncResult::SyncRunning;
        QTest::newRow("all paused") << SyncResult::Paused << SyncResult::Paused << false << SyncResult::Paused;
        QTest::newRow("paused and successful") << SyncResult::Paused << SyncResult::Success << false << SyncResult::Paused;
        QTest::newRow("running with error") << SyncResult::Paused << SyncResult::SyncRunning << true << SyncResult::Error;
    }

    void testTrayOverallStatusWithPausedFolder()
    {
        QFETCH(SyncResult::Status, firstStatus);
        QFETCH(SyncResult::Status, otherStatus);
        QFETCH(bool, includeError);
        QFETCH(SyncResult::Status, expected);

        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        QVERIFY(ConfigFile::setConfDir(tempDir.path()));
        FolderMan::resetInstance();
        const auto resetFolderMan = qScopeGuard([] {
            FolderMan::resetInstance();
        });

        const QDir dir(tempDir.path());
        QVERIFY(dir.mkdir(u"paused"_s));
        QVERIFY(dir.mkdir(u"other"_s));
        QVERIFY(dir.mkdir(u"error"_s));

        auto fakeQnam = std::make_unique<FakeQNAM>(FileInfo{});
        auto account = Account::create();
        account->setCredentials(new FakeCredentials{fakeQnam.get()});
        account->setUrl(QUrl{u"https://example.invalid"_s});
        const auto accountState = AccountStatePtr(new FakeAccountState(account));

        const auto definitionFor = [&dir](const QString &name) {
            FolderDefinition definition;
            definition.localPath = dir.filePath(name);
            definition.targetPath = u"/"_s;
            definition.alias = name;
            definition.journalPath = u"sync.db"_s;
            return definition;
        };

        auto firstDefinition = definitionFor(u"paused"_s);
        firstDefinition.paused = firstStatus == SyncResult::Paused;
        Folder firstFolder(firstDefinition, accountState.data(), createVfsFromPlugin(Vfs::Off));
        firstFolder.setSyncState(firstStatus);

        auto otherDefinition = definitionFor(u"other"_s);
        otherDefinition.paused = otherStatus == SyncResult::Paused;
        Folder otherFolder(otherDefinition, accountState.data(), createVfsFromPlugin(Vfs::Off));
        otherFolder.setSyncState(otherStatus);

        Folder errorFolder(definitionFor(u"error"_s), accountState.data(), createVfsFromPlugin(Vfs::Off));
        errorFolder.setSyncState(SyncResult::SetupError);

        QList<Folder *> folders{&firstFolder, &otherFolder};
        if (includeError) {
            folders.append(&errorFolder);
        }

        auto status = SyncResult::Undefined;
        bool unresolvedConflicts = false;
        ProgressInfo *progress = nullptr;
        FolderMan::trayOverallStatus(folders, &status, &unresolvedConflicts, &progress);
        QCOMPARE(status, expected);
    }

    void testRefreshTrayStatusAfterAccountRemoval()
    {
        QVERIFY(_accountRemovalTestDir.isValid());
        QVERIFY(ConfigFile::setConfDir(_accountRemovalTestDir.path()));
        FolderMan::resetInstance();
        _fm = FolderMan::instance();

        const QDir dir(_accountRemovalTestDir.path());
        QVERIFY(dir.mkpath(u"departing"_s));
        QVERIFY(dir.mkpath(u"remaining"_s));

        const auto accountManager = AccountManager::instance();
        const auto addAccount = [accountManager](const QUrl &url) {
            const auto account = Account::create();
            account->setCredentials(new FakeCredentials{new FakeQNAM({})});
            account->setUrl(url);
            return accountManager->addAccount(account);
        };
        auto *departingAccount = addAccount(QUrl{u"https://departing.invalid"_s});
        const auto remainingAccount = addAccount(QUrl{u"https://remaining.invalid"_s});
        const auto cleanupAccounts = qScopeGuard([&] {
            _fm->unloadAndDeleteAllFolders();
            if (departingAccount) {
                accountManager->removeAccountState(departingAccount);
            }
            accountManager->removeAccountState(remainingAccount);
        });

        const auto departingFolder = _fm->addFolder(departingAccount, folderDefinition(dir.filePath(u"departing"_s)));
        const auto remainingFolder = _fm->addFolder(remainingAccount, folderDefinition(dir.filePath(u"remaining"_s)));
        QVERIFY(departingFolder);
        QVERIFY(remainingFolder);
        departingFolder->setSyncState(SyncResult::Success);
        remainingFolder->setSyncState(SyncResult::Success);

        const auto overallStatus = [this] {
            SyncResult::Status status = SyncResult::Undefined;
            bool unresolvedConflicts = false;
            ProgressInfo *progress = nullptr;
            FolderMan::trayOverallStatus(_fm->map().values(), &status, &unresolvedConflicts, &progress);
            return status;
        };
        QCOMPARE(_fm->map().size(), 2);
        QCOMPARE(overallStatus(), SyncResult::Success);

        // Recompute on the same notification used by the tray, not by polling the map.
        auto observedStatus = SyncResult::Undefined;
        QObject observer;
        connect(_fm.get(), &FolderMan::folderSyncStateChange, &observer, [&] {
            observedStatus = overallStatus();
        });
        accountManager->removeAccountState(departingAccount);
        departingAccount = nullptr;

        QCOMPARE(_fm->map().size(), 1);
        QCOMPARE(_fm->map().values().constFirst(), remainingFolder);
        QCOMPARE(overallStatus(), SyncResult::Success);
        QCOMPARE(observedStatus, SyncResult::Success);
    }

    void testReadyQueueSurvivesOtherAccountReconnect()
    {
        QTemporaryDir configDir;
        QTemporaryDir localRoot;
        QVERIFY(configDir.isValid());
        QVERIFY(localRoot.isValid());
        const auto previousConfig = ConfigFile().configPath();
        QVERIFY(ConfigFile::setConfDir(configDir.path()));
        const auto restoreConfig = qScopeGuard([previousConfig] {
            ConfigFile::setConfDir(previousConfig);
        });

        // Own both fake account states until after the folders have been destroyed.
        // Neither account is registered with the application or backed by a real server.
        const auto createFakeAccount = [](const QUrl &url) {
            const auto account = Account::create();
            account->setUrl(url);
            account->setCredentials(new FakeCredentials{new FakeQNAM({})});
            return AccountStatePtr(new FakeAccountState(account));
        };
        const auto firstAccountOwner = createFakeAccount(QUrl{u"https://first.invalid"_s});
        const auto secondAccountOwner = createFakeAccount(QUrl{u"https://second.invalid"_s});
        auto *const firstAccount = static_cast<FakeAccountState *>(firstAccountOwner.data());
        auto *const secondAccount = static_cast<FakeAccountState *>(secondAccountOwner.data());

        FolderMan::resetInstance();
        auto *const folderMan = FolderMan::instance();
        folderMan->setSyncEnabled(false);
        const auto resetFolderMan = qScopeGuard([folderMan] {
            folderMan->_startScheduledSyncTimer.stop();
            FolderMan::resetInstance();
        });

        // The application normally establishes these connections when adding an account.
        connect(firstAccount, &AccountState::stateChanged, folderMan, &FolderMan::slotAccountStateChanged);
        connect(secondAccount, &AccountState::stateChanged, folderMan, &FolderMan::slotAccountStateChanged);

        const QDir root(localRoot.path());
        for (const auto &name : {u"first-ready"_s, u"first-paused"_s, u"second-first"_s, u"second-second"_s}) {
            QVERIFY(root.mkdir(name));
        }

        auto pausedDefinition = folderDefinition(root.filePath(u"first-paused"_s));
        pausedDefinition.paused = true;
        auto *const firstReady = folderMan->addFolder(firstAccount, folderDefinition(root.filePath(u"first-ready"_s)));
        auto *const firstPaused = folderMan->addFolder(firstAccount, pausedDefinition);
        auto *const secondFirst = folderMan->addFolder(secondAccount, folderDefinition(root.filePath(u"second-first"_s)));
        auto *const secondSecond = folderMan->addFolder(secondAccount, folderDefinition(root.filePath(u"second-second"_s)));
        QVERIFY(firstReady);
        QVERIFY(firstPaused);
        QVERIFY(secondFirst);
        QVERIFY(secondSecond);
        QVERIFY(firstReady->canSync());
        QVERIFY(firstPaused->syncPaused());
        QVERIFY(!firstPaused->canSync());
        QVERIFY(secondFirst->canSync());
        QVERIFY(secondSecond->canSync());
        QVERIFY(folderMan->scheduleQueue().isEmpty());

        // Exercise ready-queue admission and the synchronous account-state handlers only.
        // No event loop or sync dispatcher runs in this test.
        folderMan->scheduleFolder(secondFirst);
        folderMan->scheduleFolder(firstReady);
        folderMan->scheduleFolder(firstPaused);
        folderMan->scheduleFolder(secondSecond);
        QQueue<Folder *> expectedQueue;
        expectedQueue.enqueue(secondFirst);
        expectedQueue.enqueue(firstReady);
        expectedQueue.enqueue(secondSecond);
        QCOMPARE(folderMan->scheduleQueue(), expectedQueue);

        firstAccount->setStateForTesting(AccountState::Disconnected);
        expectedQueue.removeAll(firstReady);
        QCOMPARE(folderMan->scheduleQueue(), expectedQueue);
        QVERIFY(!firstReady->canSync());
        QVERIFY(secondFirst->canSync());
        QVERIFY(secondSecond->canSync());

        firstAccount->setStateForTesting(AccountState::Connected);
        expectedQueue.enqueue(firstReady);
        QCOMPARE(folderMan->scheduleQueue(), expectedQueue);
        QVERIFY(firstReady->canSync());
        QVERIFY(!firstPaused->canSync());

        // A second disconnect/reconnect must not duplicate the restored folder or
        // disturb the existing order of the other account's work.
        firstAccount->setStateForTesting(AccountState::Disconnected);
        expectedQueue.removeAll(firstReady);
        QCOMPARE(folderMan->scheduleQueue(), expectedQueue);
        firstAccount->setStateForTesting(AccountState::Connected);
        expectedQueue.enqueue(firstReady);
        QCOMPARE(folderMan->scheduleQueue(), expectedQueue);

        firstPaused->setSyncPaused(false);
        expectedQueue.enqueue(firstPaused);
        QCOMPARE(folderMan->scheduleQueue(), expectedQueue);
        QVERIFY(firstPaused->canSync());

        // An additional ordinary request for the now-ready folder is coalesced.
        folderMan->scheduleFolder(firstPaused);
        QCOMPARE(folderMan->scheduleQueue(), expectedQueue);
        QVERIFY(!folderMan->currentSyncFolder());
        for (auto *folder : expectedQueue) {
            QVERIFY(!folder->isSyncRunning());
        }
    }

    void testUnloadFolderClearsDisabledFolderEntry()
    {
        QTemporaryDir configDir;
        QTemporaryDir localRoot;
        QVERIFY(configDir.isValid());
        QVERIFY(localRoot.isValid());
        const auto previousConfig = ConfigFile().configPath();
        QVERIFY(ConfigFile::setConfDir(configDir.path()));
        const auto restoreConfig = qScopeGuard([previousConfig] {
            ConfigFile::setConfDir(previousConfig);
        });

        const auto account = Account::create();
        account->setUrl(QUrl{u"https://unload-folder.invalid"_s});
        account->setCredentials(new FakeCredentials{new FakeQNAM({})});
        const AccountStatePtr accountState(new FakeAccountState(account));

        FolderMan::resetInstance();
        auto *const folderMan = FolderMan::instance();
        folderMan->setSyncEnabled(false);
        const auto resetFolderMan = qScopeGuard([folderMan] {
            folderMan->_startScheduledSyncTimer.stop();
            FolderMan::resetInstance();
        });

        const QDir root(localRoot.path());
        QVERIFY(root.mkdir(u"departing"_s));
        QVERIFY(root.mkdir(u"unrelated"_s));

        auto departingDefinition = folderDefinition(root.filePath(u"departing"_s));
        departingDefinition.paused = true;
        auto unrelatedDefinition = folderDefinition(root.filePath(u"unrelated"_s));
        unrelatedDefinition.paused = true;

        auto *const departing = folderMan->addFolder(accountState.data(), departingDefinition);
        auto *const unrelated = folderMan->addFolder(accountState.data(), unrelatedDefinition);
        QVERIFY(departing);
        QVERIFY(unrelated);
        QVERIFY(departing->syncPaused());
        QVERIFY(unrelated->syncPaused());
        QVERIFY(folderMan->_disabledFolders.contains(departing));
        QVERIFY(folderMan->_disabledFolders.contains(unrelated));
        const auto departingAlias = departing->alias();
        const auto unrelatedAlias = unrelated->alias();
        QCOMPARE(folderMan->folder(departingAlias), departing);
        QCOMPARE(folderMan->folder(unrelatedAlias), unrelated);

        // Call the common unload helper directly, without wiping a journal, removing
        // folder settings or favourites, or dispatching any sync.
        folderMan->unloadFolder(departing);
        const auto cleanupDeparting = qScopeGuard([folderMan, departing] {
            // Keep teardown safe even when testing the old implementation.
            folderMan->_disabledFolders.remove(departing);
            delete departing;
        });

        // The departing object is still alive here, so no test relies on allocator
        // address reuse or on comparing a pointer after its object has been deleted.
        QVERIFY(!folderMan->_disabledFolders.contains(departing));
        QVERIFY(folderMan->_disabledFolders.contains(unrelated));
        QVERIFY(!folderMan->folder(departingAlias));
        QCOMPARE(folderMan->folder(unrelatedAlias), unrelated);
        QCOMPARE(folderMan->map().size(), 1);
        QVERIFY(folderMan->scheduleQueue().isEmpty());
        QVERIFY(!folderMan->currentSyncFolder());
        QVERIFY(!unrelated->isSyncRunning());
    }

    void testMacFileProviderModeEnabledConfig()
    {
        QTemporaryDir dir;
        ConfigFile::setConfDir(dir.path());
        QVERIFY(dir.isValid());

        ConfigFile cfg;
        QVERIFY(!cfg.macFileProviderModeEnabledIsSet());
        QVERIFY(!cfg.macFileProviderModeEnabled());

        cfg.setMacFileProviderModeEnabled(true);
        QVERIFY(cfg.macFileProviderModeEnabledIsSet());
        QVERIFY(cfg.macFileProviderModeEnabled());

        cfg.setMacFileProviderModeEnabled(false);
        QVERIFY(cfg.macFileProviderModeEnabledIsSet());
        QVERIFY(!cfg.macFileProviderModeEnabled());
    }

#ifdef BUILD_FILE_PROVIDER_MODULE
    void testFileProviderEtagPollingRequiresConnectedAccount()
    {
        const auto accountState = std::make_unique<FakeAccountState>(Account::create());
        QVERIFY(FolderMan::canPollFileProviderEtag(*accountState));

        const auto disconnectedStates = {
            AccountState::SignedOut,
            AccountState::Disconnected,
            AccountState::ServiceUnavailable,
            AccountState::RedirectDetected,
            AccountState::MaintenanceMode,
            AccountState::NetworkError,
            AccountState::ConfigurationError,
            AccountState::AskingCredentials,
            AccountState::NeedToSignTermsOfService,
        };

        for (const auto state : disconnectedStates) {
            accountState->setStateForTesting(state);
            QVERIFY2(!FolderMan::canPollFileProviderEtag(*accountState),
                qPrintable(AccountState::stateString(state)));
        }
    }

    void testAddFolderRefusedWhenFileProviderModeEnabled()
    {
        FolderMan::resetInstance();
        _fm = FolderMan::instance();

        QTemporaryDir dir;
        ConfigFile::setConfDir(dir.path());
        QVERIFY(dir.isValid());
        QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("folder1")));

        auto account = Account::create();
        account->setCredentials(new FakeCredentials{new FakeQNAM({})});
        account->setUrl(QUrl(QStringLiteral("http://example.de")));
        auto accountState = new FakeAccountState(account);

        // Classic sync folders and File Provider mode are mutually exclusive.
        ConfigFile().setMacFileProviderModeEnabled(true);
        QVERIFY(!FolderMan::instance()->addFolder(accountState, folderDefinition(dir.path() + QStringLiteral("/folder1"))));
        QCOMPARE(FolderMan::instance()->map().count(), 0);

        ConfigFile().setMacFileProviderModeEnabled(false);
        QVERIFY(FolderMan::instance()->addFolder(accountState, folderDefinition(dir.path() + QStringLiteral("/folder1"))));
        QCOMPARE(FolderMan::instance()->map().count(), 1);

        FolderMan::instance()->unloadAndDeleteAllFolders();
        QCOMPARE(FolderMan::instance()->map().count(), 0);
    }
#endif

#ifdef Q_OS_MACOS
    void testAddFolderStartsAccessFromBookmark()
    {
        FolderMan::resetInstance();
        QTemporaryDir dir;
        ConfigFile::setConfDir(dir.path());
        QVERIFY(dir.isValid());
        QVERIFY(QDir(dir.path()).mkpath(u"folder1"_s));
        const auto localPath = dir.path() + u"/folder1"_s;

        auto account = Account::create();
        account->setCredentials(new FakeCredentials{new FakeQNAM({})});
        account->setUrl(QUrl(u"http://example.de"_s));
        auto accountState = new FakeAccountState(account);

        auto definition = folderDefinition(localPath);
        definition.securityScopedBookmarkData = Utility::createSecurityScopedBookmarkData(localPath);
        QVERIFY(!definition.securityScopedBookmarkData.isEmpty());

        const auto folder = FolderMan::instance()->addFolder(accountState, definition);
        QVERIFY(folder);
        QVERIFY(folder->hasSecurityScopedAccess());
        QVERIFY(!folder->needsSandboxBookmark());

        FolderMan::instance()->unloadAndDeleteAllFolders();
    }

    void testAddFolderWithUnusableBookmarkNeedsSandboxBookmark()
    {
        FolderMan::resetInstance();
        QTemporaryDir dir;
        ConfigFile::setConfDir(dir.path());
        QVERIFY(dir.isValid());
        QVERIFY(QDir(dir.path()).mkpath(u"folder1"_s));

        auto account = Account::create();
        account->setCredentials(new FakeCredentials{new FakeQNAM({})});
        account->setUrl(QUrl(u"http://example.de"_s));
        auto accountState = new FakeAccountState(account);

        auto definition = folderDefinition(dir.path() + u"/folder1"_s);
        definition.securityScopedBookmarkData = "not a bookmark"_ba;

        const auto folder = FolderMan::instance()->addFolder(accountState, definition);
        QVERIFY(folder);
        QVERIFY(!folder->hasSecurityScopedAccess());
        QVERIFY(folder->needsSandboxBookmark());
        QVERIFY(!folder->canSync());

        FolderMan::instance()->unloadAndDeleteAllFolders();
    }
#endif
};

QTEST_GUILESS_MAIN(TestFolderMan)
#include "testfolderman.moc"
