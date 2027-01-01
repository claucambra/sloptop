/*
 * SPDX-FileCopyrightText: 2021 Nextcloud GmbH and Nextcloud contributors
 * SPDX-FileCopyrightText: 2016 ownCloud, Inc.
 * SPDX-License-Identifier: CC0-1.0
 * 
 * This software is in the public domain, furnished "as is", without technical
 * support, and with no warranty, express or implied, as to its usefulness for
 * any purpose.
 */

#include <QtTest>
#include <QTextCodec>

#include "syncenginetestutils.h"

#include "caseclashconflictsolver.h"
#include "common/ownsql.h"
#include "configfile.h"
#include "propagatorjobs.h"
#include "syncengine.h"
#include "syncoptions.h"

#include <QCryptographicHash>
#include <QFile>
#include <QScopeGuard>
#include <QSaveFile>
#include <QtTest>

#include <filesystem>

using namespace OCC;
using namespace Qt::StringLiterals;

namespace {

QStringList findCaseClashConflicts(const FileInfo &dir)
{
    QStringList conflicts;
    for (const auto &item : dir.children) {
        if (item.name.contains("(case clash from")) {
            conflicts.append(item.path());
        }
    }
    return conflicts;
}

bool expectConflict(FileInfo state, const QString path)
{
    PathComponents pathComponents(path);
    auto base = state.find(pathComponents.parentDirComponents());
    if (!base) {
        return false;
    }
    for (const auto &item : std::as_const(base->children)) {
        if (item.name.startsWith(pathComponents.fileName()) && item.name.contains("(case clash from")) {
            return true;
        }
    }
    return false;
}

bool itemDidComplete(const ItemCompletedSpy &spy, const QString &path)
{
    if (auto item = spy.findItem(path)) {
        return item->_instruction != CSYNC_INSTRUCTION_NONE && item->_instruction != CSYNC_INSTRUCTION_UPDATE_METADATA;
    }
    return false;
}

bool itemDidCompleteSuccessfully(const ItemCompletedSpy &spy, const QString &path)
{
    if (auto item = spy.findItem(path)) {
        return item->_status == SyncFileItem::Success;
    }
    return false;
}

bool itemDidCompleteSuccessfullyWithExpectedRank(const ItemCompletedSpy &spy, const QString &path, int rank)
{
    if (auto item = spy.findItemWithExpectedRank(path, rank)) {
        return item->_status == SyncFileItem::Success;
    }
    return false;
}

int itemSuccessfullyCompletedGetRank(const ItemCompletedSpy &spy, const QString &path)
{
    auto itItem = std::find_if(spy.begin(), spy.end(), [&path] (auto currentItem) {
        auto item = currentItem[0].template value<OCC::SyncFileItemPtr>();
        return item->destination() == path;
    });
    if (itItem != spy.end()) {
        return itItem - spy.begin();
    }
    return -1;
}

constexpr quint64 operator""_MiB(quint64 value) {
    return value * 1024LL * 1024LL;
}

}

class TestSyncEngine : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        Logger::instance()->setLogFlush(true);
        Logger::instance()->setLogDebug(true);

        QStandardPaths::setTestModeEnabled(true);
    }

    void init()
    {
        QTextCodec::setCodecForLocale(QTextCodec::codecForName("UTF-8"));
    }

    void testFileDownload() {
        FakeFolder fakeFolder{FileInfo::A12_B12_C12_S12()};
        ItemCompletedSpy completeSpy(fakeFolder);
        fakeFolder.remoteModifier().insert("A/a0");
        fakeFolder.syncOnce();
        QVERIFY(itemDidCompleteSuccessfully(completeSpy, "A/a0"));
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());
    }

    void testFileUpload() {
        FakeFolder fakeFolder{FileInfo::A12_B12_C12_S12()};
        ItemCompletedSpy completeSpy(fakeFolder);
        fakeFolder.localModifier().insert("A/a0");
        fakeFolder.syncOnce();
        QVERIFY(itemDidCompleteSuccessfully(completeSpy, "A/a0"));
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());
    }

    void testSyncWithoutChangesDoesNotWriteJournal()
    {
        FakeFolder fakeFolder{FileInfo::A12_B12_C12_S12()};
        const auto journalFilesContent = [dbPath = fakeFolder.syncJournal().databaseFilePath()] {
            QByteArrayList contents;
            for (const auto &suffix : {u""_s, u"-wal"_s, u"-journal"_s}) {
                QFile file(dbPath + suffix);
                contents.append(file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{});
            }
            return contents;
        };

        const auto contentAfterInitialSync = journalFilesContent();
        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(journalFilesContent(), contentAfterInitialSync);
        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(journalFilesContent(), contentAfterInitialSync);

        fakeFolder.remoteModifier().appendByte(u"A/a1"_s);
        QVERIFY(fakeFolder.syncOnce());
        QVERIFY(journalFilesContent() != contentAfterInitialSync);
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());
    }

    void testDirDownload() {
        FakeFolder fakeFolder{FileInfo::A12_B12_C12_S12()};
        ItemCompletedSpy completeSpy(fakeFolder);
        fakeFolder.remoteModifier().mkdir("Y");
        fakeFolder.remoteModifier().mkdir("Z");
        fakeFolder.remoteModifier().insert("Z/d0");
        fakeFolder.syncOnce();
        QVERIFY(itemDidCompleteSuccessfully(completeSpy, "Y"));
        QVERIFY(itemDidCompleteSuccessfully(completeSpy, "Z"));
        QVERIFY(itemDidCompleteSuccessfully(completeSpy, "Z/d0"));
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());
    }

    void testAcceptedUploadKeepsRecoveryInfoWhenMetadataWriteFails()
    {
        const auto path = u"A/a1"_s;
        int putRequests = 0;
        FakeFolder folder{FileInfo::A12_B12_C12_S12()};
        folder.account()->setCapabilities({{QStringLiteral("checksums"), QVariantMap{
            {QStringLiteral("preferredUploadType"), QStringLiteral("SHA1")},
            {QStringLiteral("supportedTypes"), QVariantList{QStringLiteral("SHA1")}},
        }}});
        SyncJournalFileRecord before;
        QVERIFY(folder.syncJournal().getFileRecord(path, &before));
        QVERIFY(before.isValid());
        folder.localModifier().appendByte(path);

        folder.setServerOverride([&](QNetworkAccessManager::Operation operation, const QNetworkRequest &request, QIODevice *outgoingData) -> QNetworkReply * {
            if (operation != QNetworkAccessManager::PutOperation || getFilePathFromUrl(request.url()) != path) {
                return nullptr;
            }
            ++putRequests;
            if (putRequests == 1 && outgoingData) {
                if (auto *const remote = FakePutReply::perform(folder.remoteModifier(), request, outgoingData->readAll())) {
                    remote->checksums = request.rawHeader("OC-Checksum");
                }
            }
            auto *const timeout = new FakeErrorReply(operation, request, this, 0);
            timeout->setError(QNetworkReply::TimeoutError, u"Fixture lost the upload response"_s);
            return timeout;
        });

        QVERIFY(!folder.syncOnce());
        QCOMPARE(putRequests, 1);
        const auto *const remote = folder.remoteModifier().find(path);
        QVERIFY(remote);
        const auto acceptedEtag = remote->etag;
        QVERIFY(!acceptedEtag.isEmpty());
        QVERIFY(acceptedEtag != before._etag);
        const auto receipt = folder.syncJournal().getUploadInfo(path);
        QVERIFY(receipt._valid);
        QVERIFY(!receipt._contentChecksum.isEmpty());
        QCOMPARE(receipt._contentChecksum, remote->checksums);
        QCOMPARE(receipt._size, before._fileSize + 1);
        QCOMPARE(folder.currentLocalState(), folder.currentRemoteState());

        folder.syncJournal().close();
        {
            SqlDatabase database;
            QVERIFY(database.openOrCreateReadWrite(folder.syncJournal().databaseFilePath()));
            SqlQuery rejectMetadata(
                "CREATE TRIGGER reject_upload_recovery BEFORE INSERT ON metadata "
                "WHEN CAST(NEW.path AS TEXT) = 'A/a1' "
                "BEGIN SELECT RAISE(ABORT, 'fixture rejects upload recovery metadata'); END",
                database);
            QVERIFY2(rejectMetadata.exec(), qPrintable(rejectMetadata.error()));
        }

        QSignalSpy recoveryErrors(&folder.syncEngine(), &SyncEngine::syncError);
        QSignalSpy recoveryPropagation(&folder.syncEngine(), &SyncEngine::aboutToPropagate);
        QVERIFY(!folder.syncOnce());
        QCOMPARE(putRequests, 1);
        QCOMPARE(recoveryErrors.size(), 1);
        QVERIFY(recoveryErrors.at(0).at(0).toString().contains(u"fixture rejects upload recovery metadata"_s));
        QCOMPARE(recoveryPropagation.size(), 0);
        SyncJournalFileRecord record;
        QVERIFY(folder.syncJournal().getFileRecord(path, &record));
        QCOMPARE(record._etag, before._etag);
        const auto retainedReceipt = folder.syncJournal().getUploadInfo(path);
        QVERIFY(retainedReceipt._valid);
        QCOMPARE(retainedReceipt._contentChecksum, receipt._contentChecksum);

        folder.syncJournal().close();
        {
            SqlDatabase database;
            QVERIFY(database.openOrCreateReadWrite(folder.syncJournal().databaseFilePath()));
            SqlQuery allowMetadata("DROP TRIGGER reject_upload_recovery", database);
            QVERIFY2(allowMetadata.exec(), qPrintable(allowMetadata.error()));
        }

        QVERIFY(folder.syncOnce());
        QCOMPARE(putRequests, 1);
        QVERIFY(folder.syncJournal().getFileRecord(path, &record));
        QCOMPARE(record._etag, acceptedEtag);
        QVERIFY(!folder.syncJournal().getUploadInfo(path)._valid);
        QCOMPARE(folder.currentLocalState(), folder.currentRemoteState());
    }

    void testDirUpload() {
        FakeFolder fakeFolder{FileInfo::A12_B12_C12_S12()};
        ItemCompletedSpy completeSpy(fakeFolder);
        fakeFolder.localModifier().mkdir("Y");
        fakeFolder.localModifier().mkdir("Z");
        fakeFolder.localModifier().insert("Z/d0");
        fakeFolder.syncOnce();
        QVERIFY(itemDidCompleteSuccessfully(completeSpy, "Y"));
        QVERIFY(itemDidCompleteSuccessfully(completeSpy, "Z"));
        QVERIFY(itemDidCompleteSuccessfully(completeSpy, "Z/d0"));
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());
    }

    void testCreatedRemoteFolderReportsMetadataFailure()
    {
        const auto path = u"new-folder"_s;
        int mkdirRequests = 0;
        int metadataRequests = 0;
        FakeFolder folder{FileInfo{}};
        folder.localModifier().mkdir(path);
        folder.setServerOverride([&](QNetworkAccessManager::Operation operation, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (getFilePathFromUrl(request.url()) != path) {
                return nullptr;
            }
            const auto verb = request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray();
            if (verb == "MKCOL") {
                ++mkdirRequests;
            } else if (verb == "PROPFIND" && request.rawHeader("Depth") == "0") {
                ++metadataRequests;
                return new FakeErrorReply(operation, request, this, 503);
            }
            return nullptr;
        });

        ItemCompletedSpy completed(folder);
        QVERIFY(!folder.syncOnce());
        QCOMPARE(mkdirRequests, 1);
        QCOMPARE(metadataRequests, 1);
        const auto *const remote = folder.remoteModifier().find(path);
        QVERIFY(remote);
        QVERIFY(remote->isDir);

        const auto item = completed.findItem(path);
        QVERIFY(item);
        QCOMPARE(item->_status, SyncFileItem::NormalError);
        QCOMPARE(item->_httpErrorCode, 201);
        QVERIFY(item->_errorString.contains(u"retrieve metadata"_s));
        QVERIFY(item->_errorString.contains(path));
        QVERIFY(item->_errorString.contains(u"HTTP 503"_s));

        SyncJournalFileRecord record;
        QVERIFY(folder.syncJournal().getFileRecord(path, &record));
        QVERIFY(!record.isValid());
    }

    void testDirUploadWithDelayedAlgorithm() {
        QSKIP("bulk upload is disabled");

        FakeFolder fakeFolder{FileInfo::A12_B12_C12_S12()};
        fakeFolder.syncEngine().account()->setCapabilities({ { "dav", QVariantMap{ {"bulkupload", "1.0"} } } });

        ItemCompletedSpy completeSpy(fakeFolder);
        fakeFolder.localModifier().mkdir("Y");
        fakeFolder.localModifier().insert("Y/d0");
        fakeFolder.localModifier().mkdir("Z");
        fakeFolder.localModifier().insert("Z/d0");
        fakeFolder.localModifier().insert("A/a0");
        fakeFolder.localModifier().insert("B/b0");
        fakeFolder.localModifier().insert("r0");
        fakeFolder.localModifier().insert("r1");
        fakeFolder.syncOnce();
        QVERIFY(itemDidCompleteSuccessfullyWithExpectedRank(completeSpy, "Y", 0));
        QVERIFY(itemDidCompleteSuccessfullyWithExpectedRank(completeSpy, "Z", 1));
        QVERIFY(itemDidCompleteSuccessfully(completeSpy, "Y/d0"));
        QVERIFY(itemSuccessfullyCompletedGetRank(completeSpy, "Y/d0") > 1);
        QVERIFY(itemDidCompleteSuccessfully(completeSpy, "Z/d0"));
        QVERIFY(itemSuccessfullyCompletedGetRank(completeSpy, "Z/d0") > 1);
        QVERIFY(itemDidCompleteSuccessfully(completeSpy, "A/a0"));
        QVERIFY(itemSuccessfullyCompletedGetRank(completeSpy, "A/a0") > 1);
        QVERIFY(itemDidCompleteSuccessfully(completeSpy, "B/b0"));
        QVERIFY(itemSuccessfullyCompletedGetRank(completeSpy, "B/b0") > 1);
        QVERIFY(itemDidCompleteSuccessfully(completeSpy, "r0"));
        QVERIFY(itemSuccessfullyCompletedGetRank(completeSpy, "r0") > 1);
        QVERIFY(itemDidCompleteSuccessfully(completeSpy, "r1"));
        QVERIFY(itemSuccessfullyCompletedGetRank(completeSpy, "r1") > 1);
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());
    }

    void testDirUploadWithDelayedAlgorithmWithNewChecksum() {
        QSKIP("bulk upload is disabled");

        FakeFolder fakeFolder{FileInfo::A12_B12_C12_S12()};
        fakeFolder.setServerVersion(QStringLiteral("32.0.0"));
        fakeFolder.syncEngine().account()->setCapabilities({ { "dav", QVariantMap{ {"bulkupload", "1.0"} } } });

        ItemCompletedSpy completeSpy(fakeFolder);
        fakeFolder.localModifier().mkdir("Y");
        fakeFolder.localModifier().insert("Y/d0");
        fakeFolder.localModifier().mkdir("Z");
        fakeFolder.localModifier().insert("Z/d0");
        fakeFolder.localModifier().insert("A/a0");
        fakeFolder.localModifier().insert("B/b0");
        fakeFolder.localModifier().insert("r0");
        fakeFolder.localModifier().insert("r1");
        fakeFolder.syncOnce();
        QVERIFY(itemDidCompleteSuccessfullyWithExpectedRank(completeSpy, "Y", 0));
        QVERIFY(itemDidCompleteSuccessfullyWithExpectedRank(completeSpy, "Z", 1));
        QVERIFY(itemDidCompleteSuccessfully(completeSpy, "Y/d0"));
        QVERIFY(itemSuccessfullyCompletedGetRank(completeSpy, "Y/d0") > 1);
        QVERIFY(itemDidCompleteSuccessfully(completeSpy, "Z/d0"));
        QVERIFY(itemSuccessfullyCompletedGetRank(completeSpy, "Z/d0") > 1);
        QVERIFY(itemDidCompleteSuccessfully(completeSpy, "A/a0"));
        QVERIFY(itemSuccessfullyCompletedGetRank(completeSpy, "A/a0") > 1);
        QVERIFY(itemDidCompleteSuccessfully(completeSpy, "B/b0"));
        QVERIFY(itemSuccessfullyCompletedGetRank(completeSpy, "B/b0") > 1);
        QVERIFY(itemDidCompleteSuccessfully(completeSpy, "r0"));
        QVERIFY(itemSuccessfullyCompletedGetRank(completeSpy, "r0") > 1);
        QVERIFY(itemDidCompleteSuccessfully(completeSpy, "r1"));
        QVERIFY(itemSuccessfullyCompletedGetRank(completeSpy, "r1") > 1);
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());
    }


    void testLocalDelete_data()
    {
        QTest::addColumn<bool>("moveToTrashEnabled");
        QTest::newRow("move to trash") << true;
        QTest::newRow("delete") << false;
    }

    void testLocalDelete() {
        QFETCH(bool, moveToTrashEnabled);

        FakeFolder fakeFolder{FileInfo::A12_B12_C12_S12()};

        auto syncOptions = fakeFolder.syncEngine().syncOptions();
        syncOptions._moveFilesToTrash = moveToTrashEnabled;
        fakeFolder.syncEngine().setSyncOptions(syncOptions);

        ItemCompletedSpy completeSpy(fakeFolder);
        fakeFolder.remoteModifier().remove("A/a1");
        fakeFolder.syncOnce();
        QVERIFY(itemDidCompleteSuccessfully(completeSpy, "A/a1"));
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());
    }

    void testRemoteDelete() {
        FakeFolder fakeFolder{FileInfo::A12_B12_C12_S12()};
        ItemCompletedSpy completeSpy(fakeFolder);
        fakeFolder.localModifier().remove("A/a1");
        fakeFolder.syncOnce();
        QVERIFY(itemDidCompleteSuccessfully(completeSpy, "A/a1"));
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());
    }

    void testRemoteDeletionPreservesLateLocalEdit_data()
    {
        QTest::addColumn<bool>("editAfterDiscovery");
        QTest::newRow("unchanged-file") << false;
        QTest::newRow("edited-file") << true;
    }

    void testRemoteDeletionPreservesLateLocalEdit()
    {
        QFETCH(bool, editAfterDiscovery);
        const auto path = u"A/a1"_s;
        FakeFolder folder{FileInfo::A12_B12_C12_S12()};
        const auto localPath = folder.localPath() + path;
        QFile localFile(localPath);
        QVERIFY(localFile.open(QIODevice::ReadOnly));
        const auto originalBytes = localFile.readAll();
        localFile.close();
        QVERIFY(!originalBytes.isEmpty());

        SyncJournalFileRecord originalRecord;
        QVERIFY(folder.syncJournal().getFileRecord(path, &originalRecord));
        QVERIFY(originalRecord.isValid());
        QVERIFY(originalRecord._fileSize > 0);
        folder.remoteModifier().remove(path);

        int removePlans = 0;
        const auto lateEdit = connect(&folder.syncEngine(), &SyncEngine::aboutToPropagate, this, [&](SyncFileItemVector &items) {
            for (const auto &item : items) {
                if (item->_file != path) {
                    continue;
                }
                QCOMPARE(item->_instruction, CSYNC_INSTRUCTION_REMOVE);
                QCOMPARE(item->_direction, SyncFileItem::Down);
                QVERIFY(item->_checkLocalFileBeforeRemoval);
                ++removePlans;
                if (editAfterDiscovery) {
                    folder.localModifier().appendByte(path);
                }
            }
        });

        ItemCompletedSpy completed(folder);
        QCOMPARE(folder.syncOnce(), !editAfterDiscovery);
        disconnect(lateEdit);
        QCOMPARE(removePlans, 1);
        const auto item = completed.findItem(path);
        QVERIFY(item);
        QCOMPARE(item->_status, editAfterDiscovery ? SyncFileItem::SoftError : SyncFileItem::Success);
        SyncJournalFileRecord record;
        QVERIFY(folder.syncJournal().getFileRecord(path, &record));
        QCOMPARE(record.isValid(), editAfterDiscovery);
        QCOMPARE(QFileInfo::exists(localPath), editAfterDiscovery);
        if (editAfterDiscovery) {
            QCOMPARE(record._fileId, originalRecord._fileId);
            QCOMPARE(record._fileSize, originalRecord._fileSize);
            QVERIFY(localFile.open(QIODevice::ReadOnly));
            QCOMPARE(localFile.readAll(), originalBytes + originalBytes.first(1));
            localFile.close();
            QCOMPARE(folder.syncEngine().isAnotherSyncNeeded(), ImmediateFollowUp);
            QVERIFY(!folder.remoteModifier().find(path));

            QVERIFY(folder.syncOnce());
            QCOMPARE(folder.currentLocalState(), folder.currentRemoteState());
            QVERIFY(folder.remoteModifier().find(path));
        }
    }

    void testReadAccessRevocationStillRemovesLocallyEditedFile()
    {
        const auto path = u"A/a1"_s;
        int uploads = 0;
        FakeFolder folder{FileInfo::A12_B12_C12_S12()};
        SyncJournalFileRecord before;
        QVERIFY(folder.syncJournal().getFileRecord(path, &before));
        QVERIFY(before.isValid());

        auto &remote = folder.remoteModifier();
        auto *const remoteItem = remote.findInvalidatingEtags(path);
        QVERIFY(remoteItem);
        QCOMPARE(remoteItem->fileId, before._fileId);
        remoteItem->isShared = true;
        remoteItem->downloadForbidden = true;
        const auto originalRemoteContent = remoteItem->contentChar;

        folder.setServerOverride([&](QNetworkAccessManager::Operation operation, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (operation == QNetworkAccessManager::PutOperation && getFilePathFromUrl(request.url()) == path) {
                ++uploads;
            }
            return nullptr;
        });

        int removePlans = 0;
        const auto lateEdit = connect(&folder.syncEngine(), &SyncEngine::aboutToPropagate, this, [&](SyncFileItemVector &items) {
            for (const auto &item : items) {
                if (item->_file != path) {
                    continue;
                }
                QCOMPARE(item->_instruction, CSYNC_INSTRUCTION_REMOVE);
                QCOMPARE(item->_direction, SyncFileItem::Down);
                QVERIFY(!item->_remotePerm.isNull());
                QVERIFY(!item->_remotePerm.hasPermission(RemotePermissions::CanRead));
                QVERIFY(!item->_checkLocalFileBeforeRemoval);
                ++removePlans;
                folder.localModifier().appendByte(path);
            }
        });

        ItemCompletedSpy completed(folder);
        QVERIFY(folder.syncOnce());
        disconnect(lateEdit);
        QCOMPARE(removePlans, 1);
        QCOMPARE(uploads, 0);
        const auto item = completed.findItem(path);
        QVERIFY(item);
        QCOMPARE(item->_status, SyncFileItem::Success);
        QVERIFY(!QFileInfo::exists(folder.localPath() + path));

        SyncJournalFileRecord after;
        QVERIFY(folder.syncJournal().getFileRecord(path, &after));
        QVERIFY(!after.isValid());
        const auto *const remoteAfter = remote.find(path);
        QVERIFY(remoteAfter);
        QCOMPARE(remoteAfter->fileId, before._fileId);
        QCOMPARE(remoteAfter->size, before._fileSize);
        QCOMPARE(remoteAfter->contentChar, originalRemoteContent);
    }

    void testLocalFileReplacementFileId_data()
    {
        QTest::addColumn<bool>("syncWhileAbsent");
        QTest::newRow("atomic-replacement") << false;
        QTest::newRow("delete-then-recreate") << true;
    }

    void testLocalFileReplacementFileId()
    {
        QFETCH(bool, syncWhileAbsent);
        const auto path = u"A/a1"_s;
        auto initialState = FileInfo::A12_B12_C12_S12();
        auto *initialFile = initialState.find(path);
        QVERIFY(initialFile);
        // Use a padded ID so the fake server's unpadded generator cannot return it for a new file.
        const auto originalId = QByteArrayLiteral("00000001oc1x2y3z4w");
        initialFile->fileId = originalId;

        QStringList mutations;
        FakeFolder fakeFolder{initialState};
        SyncJournalFileRecord record;
        QVERIFY(fakeFolder.syncJournal().getFileRecord(path.toUtf8(), &record));
        QVERIFY(record.isValid());
        QCOMPARE(record._fileId, originalId);

        fakeFolder.setServerOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            const auto verb = request.attribute(QNetworkRequest::CustomVerbAttribute).toString();
            const bool isMoveToPath = verb == u"MOVE"_s
                && getFilePathFromUrl(QUrl::fromEncoded(request.rawHeader(QByteArrayLiteral("Destination")))) == path;
            if (getFilePathFromUrl(request.url()) == path || isMoveToPath) {
                if (op == QNetworkAccessManager::PutOperation || verb == u"PUT"_s) {
                    mutations.append(u"PUT"_s);
                } else if (op == QNetworkAccessManager::DeleteOperation || verb == u"DELETE"_s) {
                    mutations.append(u"DELETE"_s);
                } else if (verb == u"MOVE"_s) {
                    mutations.append(u"MOVE"_s);
                }
            }
            return nullptr;
        });

        if (syncWhileAbsent) {
            fakeFolder.localModifier().remove(path);
            QVERIFY(fakeFolder.syncOnce());
            QCOMPARE(mutations, QStringList{u"DELETE"_s});
            QVERIFY(!fakeFolder.remoteModifier().find(path));
            mutations.clear();
        }

        // Leave only the finished, changed file visible at the original path for the next sync.
        const QByteArray replacement(32, 'R');
        QSaveFile file(QDir(fakeFolder.localPath()).filePath(path));
        file.setDirectWriteFallback(false);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write(replacement), replacement.size());
        QVERIFY(file.commit());
        QVERIFY(fakeFolder.syncOnce());

        QCOMPARE(mutations, QStringList{u"PUT"_s});
        const auto *remoteFile = fakeFolder.remoteModifier().find(path);
        QVERIFY(remoteFile);
        QCOMPARE(remoteFile->size, replacement.size());
        QCOMPARE(remoteFile->contentChar, 'R');
        QVERIFY(!remoteFile->fileId.isEmpty());
        if (syncWhileAbsent) {
            QVERIFY(remoteFile->fileId != originalId);
        } else {
            QCOMPARE(remoteFile->fileId, originalId);
        }
        SyncJournalFileRecord updatedRecord;
        QVERIFY(fakeFolder.syncJournal().getFileRecord(path.toUtf8(), &updatedRecord));
        QVERIFY(updatedRecord.isValid());
        QCOMPARE(updatedRecord._fileId, remoteFile->fileId);
    }

    void testLocalDeleteWithReuploadForNewLocalFiles_data()
    {
        QTest::addColumn<bool>("moveToTrashEnabled");
        QTest::newRow("move to trash") << true;
        QTest::newRow("delete") << false;
    }

    void testEmlLocalMetadataPreservesLockEditorApp()
    {
        const auto path = QStringLiteral("locked.eml");
        const auto owner = QStringLiteral("Editor User");
        const auto app = QStringLiteral("richdocuments");
        FakeFolder fakeFolder{FileInfo{}};
        fakeFolder.localModifier().insert(path, 64, 'A');
        QVERIFY(fakeFolder.syncOnce());

        // Changing the remote file ETag forces normal discovery to persist both lock fields first.
        fakeFolder.remoteModifier().modifyLockState(path, FileModifier::LockState::FileLocked, 1, owner, QStringLiteral("1"), app, 0, 0);
        QVERIFY(fakeFolder.syncOnce());

        SyncJournalFileRecord before;
        QVERIFY(fakeFolder.syncJournal().getFileRecord(path, &before));
        QVERIFY(before.isValid());
        QVERIFY(!before._checksumHeader.isEmpty());
        QCOMPARE(before._lockstate._lockOwnerDisplayName, owner);
        QCOMPARE(before._lockstate._lockEditorApp, app);

        // Force a fresh listing without changing the file's server ETag. A local mtime-only
        // change with matching .eml checksums uses the non-Down metadata update.
        fakeFolder.remoteModifier().etag = FileInfo{}.etag;
        const auto newMtime = QDateTime::fromSecsSinceEpoch(before._modtime + 10);
        fakeFolder.localModifier().setModTime(path, newMtime);
        QCOMPARE(QFileInfo(QDir(fakeFolder.localPath()).filePath(path)).lastModified().toSecsSinceEpoch(), newMtime.toSecsSinceEpoch());

        ItemCompletedSpy completeSpy(fakeFolder);
        QVERIFY(fakeFolder.syncOnce());
        QVERIFY(!itemDidComplete(completeSpy, path));

        SyncJournalFileRecord after;
        QVERIFY(fakeFolder.syncJournal().getFileRecord(path, &after));
        QVERIFY(after.isValid());
        QCOMPARE(after._modtime, newMtime.toSecsSinceEpoch());
        QCOMPARE(after._etag, before._etag);
        QCOMPARE(after._checksumHeader, before._checksumHeader);
        QCOMPARE(after._lockstate._lockOwnerDisplayName, owner);
        QCOMPARE(after._lockstate._lockEditorApp, app);
    }

    void testEmlLocalChecksum() {
        FakeFolder fakeFolder{FileInfo{}};
        fakeFolder.localModifier().insert("a1.eml", 64, 'A');
        fakeFolder.localModifier().insert("a2.eml", 64, 'A');
        fakeFolder.localModifier().insert("a3.eml", 64, 'A');
        fakeFolder.localModifier().insert("b3.txt", 64, 'A');
        // Upload and calculate the checksums
        // fakeFolder.syncOnce();
        fakeFolder.syncOnce();

        auto getDbChecksum = [&](QString path) {
            SyncJournalFileRecord record;
            [[maybe_unused]] const auto result = fakeFolder.syncJournal().getFileRecord(path, &record);
            return record._checksumHeader;
        };

        // printf 'A%.0s' {1..64} | sha1sum -
        QByteArray referenceChecksum("SHA1:30b86e44e6001403827a62c58b08893e77cf121f");
        QCOMPARE(getDbChecksum("a1.eml"), referenceChecksum);
        QCOMPARE(getDbChecksum("a2.eml"), referenceChecksum);
        QCOMPARE(getDbChecksum("a3.eml"), referenceChecksum);
        QCOMPARE(getDbChecksum("b3.txt"), referenceChecksum);

        ItemCompletedSpy completeSpy(fakeFolder);
        // Touch the file without changing the content, shouldn't upload
        fakeFolder.localModifier().setContents("a1.eml", 'A');
        // Change the content/size
        fakeFolder.localModifier().setContents("a2.eml", 'B');
        fakeFolder.localModifier().appendByte("a3.eml");
        fakeFolder.localModifier().appendByte("b3.txt");
        fakeFolder.syncOnce();

        QCOMPARE(getDbChecksum("a1.eml"), referenceChecksum);
        QCOMPARE(getDbChecksum("a2.eml"), QByteArray("SHA1:84951fc23a4dafd10020ac349da1f5530fa65949"));
        QCOMPARE(getDbChecksum("a3.eml"), QByteArray("SHA1:826b7e7a7af8a529ae1c7443c23bf185c0ad440c"));
        QCOMPARE(getDbChecksum("b3.eml"), getDbChecksum("a3.txt"));

        QVERIFY(!itemDidComplete(completeSpy, "a1.eml"));
        QVERIFY(itemDidCompleteSuccessfully(completeSpy, "a2.eml"));
        QVERIFY(itemDidCompleteSuccessfully(completeSpy, "a3.eml"));
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());
    }

    void testEmlMetadataWriteFailureIsReported()
    {
        const auto path = u"message.eml"_s;
        const auto siblingPath = u"note.txt"_s;
        int emlPuts = 0;
        FakeFolder folder{FileInfo{}};
        folder.localModifier().insert(path, 64, 'A');
        QVERIFY(folder.syncOnce());

        SyncJournalFileRecord original;
        QVERIFY(folder.syncJournal().getFileRecord(path, &original));
        QVERIFY(original.isValid());
        QVERIFY(!original._checksumHeader.isEmpty());
        QVERIFY(original._modtime > 120);
        const auto changedTime = original._modtime - 120;
        folder.localModifier().setModTime(path, Utility::qDateTimeFromTime_t(changedTime));
        QCOMPARE(FileSystem::getModTime(folder.localPath() + path), changedTime);

        folder.syncJournal().close();
        {
            SqlDatabase database;
            QVERIFY(database.openOrCreateReadWrite(folder.syncJournal().databaseFilePath()));
            SqlQuery rejectMetadata(
                "CREATE TRIGGER reject_eml_mtime BEFORE UPDATE OF modtime ON metadata "
                "WHEN CAST(OLD.path AS TEXT) = 'message.eml' AND NEW.modtime != OLD.modtime "
                "BEGIN SELECT RAISE(ABORT, 'fixture rejects local EML mtime'); END",
                database);
            QVERIFY2(rejectMetadata.exec(), qPrintable(rejectMetadata.error()));
        }

        folder.localModifier().insert(siblingPath, 16, 'B');
        folder.setServerOverride([&](QNetworkAccessManager::Operation operation, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (operation == QNetworkAccessManager::PutOperation && getFilePathFromUrl(request.url()) == path) {
                ++emlPuts;
            }
            return nullptr;
        });

        ItemCompletedSpy completed(folder);
        QVERIFY(!folder.syncOnce());
        QCOMPARE(emlPuts, 0);
        QVERIFY(itemDidCompleteSuccessfully(completed, siblingPath));
        int emlErrors = 0;
        for (const auto &arguments : completed) {
            const auto item = arguments.at(0).value<SyncFileItemPtr>();
            if (item && item->destination() == path && item->_status == SyncFileItem::NormalError) {
                ++emlErrors;
            }
        }
        QCOMPARE(emlErrors, 1);
        const auto failed = completed.findItem(path);
        QCOMPARE(failed->_instruction, CSYNC_INSTRUCTION_UPDATE_METADATA);
        QCOMPARE(failed->_direction, SyncFileItem::Up);
        QCOMPARE(failed->_status, SyncFileItem::NormalError);
        QVERIFY(!failed->_errorString.isEmpty());

        SyncJournalFileRecord record;
        QVERIFY(folder.syncJournal().getFileRecord(path, &record));
        QVERIFY(record.isValid());
        QCOMPARE(record._modtime, original._modtime);
        QCOMPARE(record._checksumHeader, original._checksumHeader);

        folder.syncJournal().close();
        {
            SqlDatabase database;
            QVERIFY(database.openOrCreateReadWrite(folder.syncJournal().databaseFilePath()));
            SqlQuery allowMetadata("DROP TRIGGER reject_eml_mtime", database);
            QVERIFY2(allowMetadata.exec(), qPrintable(allowMetadata.error()));
        }

        QVERIFY(folder.syncOnce());
        QCOMPARE(emlPuts, 0);
        QVERIFY(folder.syncJournal().getFileRecord(path, &record));
        QVERIFY(record.isValid());
        QCOMPARE(record._modtime, changedTime);
        QCOMPARE(record._checksumHeader, original._checksumHeader);
    }

    void testSelectiveSyncBug() {
        // issue owncloud/enterprise#1965: files from selective-sync ignored
        // folders are uploaded anyway is some circumstances.
        FakeFolder fakeFolder{FileInfo{ QString(), {
            FileInfo { QStringLiteral("parentFolder"), {
                FileInfo{ QStringLiteral("subFolderA"), {
                    { QStringLiteral("fileA.txt"), 400 },
                    { QStringLiteral("fileB.txt"), 400, 'o' },
                    FileInfo { QStringLiteral("subsubFolder"), {
                        { QStringLiteral("fileC.txt"), 400 },
                        { QStringLiteral("fileD.txt"), 400, 'o' }
                    }},
                    FileInfo{ QStringLiteral("anotherFolder"), {
                        FileInfo { QStringLiteral("emptyFolder"), { } },
                        FileInfo { QStringLiteral("subsubFolder"), {
                            { QStringLiteral("fileE.txt"), 400 },
                            { QStringLiteral("fileF.txt"), 400, 'o' }
                        }}
                    }}
                }},
                FileInfo{ QStringLiteral("subFolderB"), {} }
            }}
        }}};

        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());
        auto expectedServerState = fakeFolder.currentRemoteState();

        // Remove subFolderA with selectiveSync:
        fakeFolder.syncEngine().journal()->setSelectiveSyncList(SyncJournalDb::SelectiveSyncBlackList,
                                                                {"parentFolder/subFolderA/"});
        fakeFolder.syncEngine().journal()->schedulePathForRemoteDiscovery(QByteArrayLiteral("parentFolder/subFolderA/"));
        auto getEtag = [&](const QByteArray &file) {
            SyncJournalFileRecord rec;
            [[maybe_unused]] const auto result = fakeFolder.syncJournal().getFileRecord(file, &rec);
            return rec._etag;
        };
        QVERIFY(getEtag("parentFolder") == "_invalid_");
        QVERIFY(getEtag("parentFolder/subFolderA") == "_invalid_");
        QVERIFY(getEtag("parentFolder/subFolderA/subsubFolder") != "_invalid_");

        // But touch local file before the next sync, such that the local folder
        // can't be removed
        fakeFolder.localModifier().setContents("parentFolder/subFolderA/fileB.txt", 'n');
        fakeFolder.localModifier().setContents("parentFolder/subFolderA/subsubFolder/fileD.txt", 'n');
        fakeFolder.localModifier().setContents("parentFolder/subFolderA/anotherFolder/subsubFolder/fileF.txt", 'n');

        // Several follow-up syncs don't change the state at all,
        // in particular the remote state doesn't change and fileB.txt
        // isn't uploaded.

        for (int i = 0; i < 3; ++i) {
            fakeFolder.syncOnce();

            {
                // Nothing changed on the server
                QCOMPARE(fakeFolder.currentRemoteState(), expectedServerState);
                // The local state should still have subFolderA
                auto local = fakeFolder.currentLocalState();
                QVERIFY(local.find("parentFolder/subFolderA"));
                QVERIFY(!local.find("parentFolder/subFolderA/fileA.txt"));
                QVERIFY(local.find("parentFolder/subFolderA/fileB.txt"));
                QVERIFY(!local.find("parentFolder/subFolderA/subsubFolder/fileC.txt"));
                QVERIFY(local.find("parentFolder/subFolderA/subsubFolder/fileD.txt"));
                QVERIFY(!local.find("parentFolder/subFolderA/anotherFolder/subsubFolder/fileE.txt"));
                QVERIFY(local.find("parentFolder/subFolderA/anotherFolder/subsubFolder/fileF.txt"));
                QVERIFY(!local.find("parentFolder/subFolderA/anotherFolder/emptyFolder"));
                QVERIFY(local.find("parentFolder/subFolderB"));
            }
        }
    }

    void abortAfterFailedMkdir() {
        FakeFolder fakeFolder{FileInfo{}};
        QSignalSpy finishedSpy(&fakeFolder.syncEngine(), &SyncEngine::finished);
        fakeFolder.serverErrorPaths().append("NewFolder");
        fakeFolder.localModifier().mkdir("NewFolder");
        // This should be aborted and would otherwise fail in FileInfo::create.
        fakeFolder.localModifier().insert("NewFolder/NewFile");
        fakeFolder.syncOnce();
        QCOMPARE(finishedSpy.size(), 1);
        QCOMPARE(finishedSpy.first().first().toBool(), false);
    }

    /** Verify that an incompletely propagated directory doesn't have the server's
     * etag stored in the database yet. */
    void testDirEtagAfterIncompleteSync() {
        FakeFolder fakeFolder{FileInfo{}};
        QSignalSpy finishedSpy(&fakeFolder.syncEngine(), &SyncEngine::finished);
        fakeFolder.serverErrorPaths().append("NewFolder/foo");
        fakeFolder.remoteModifier().mkdir("NewFolder");
        fakeFolder.remoteModifier().insert("NewFolder/foo");
        QVERIFY(!fakeFolder.syncOnce());

        SyncJournalFileRecord rec;
        QVERIFY(fakeFolder.syncJournal().getFileRecord(QByteArrayLiteral("NewFolder"), &rec) && rec.isValid());
        QCOMPARE(rec._etag, QByteArrayLiteral("_invalid_"));
        QVERIFY(!rec._fileId.isEmpty());
    }

    void testDirDownloadWithError() {
        FakeFolder fakeFolder{FileInfo::A12_B12_C12_S12()};
        ItemCompletedSpy completeSpy(fakeFolder);
        fakeFolder.remoteModifier().mkdir("Y");
        fakeFolder.remoteModifier().mkdir("Y/Z");
        fakeFolder.remoteModifier().insert("Y/Z/d0");
        fakeFolder.remoteModifier().insert("Y/Z/d1");
        fakeFolder.remoteModifier().insert("Y/Z/d2");
        fakeFolder.remoteModifier().insert("Y/Z/d3");
        fakeFolder.remoteModifier().insert("Y/Z/d4");
        fakeFolder.remoteModifier().insert("Y/Z/d5");
        fakeFolder.remoteModifier().insert("Y/Z/d6");
        fakeFolder.remoteModifier().insert("Y/Z/d7");
        fakeFolder.remoteModifier().insert("Y/Z/d8");
        fakeFolder.remoteModifier().insert("Y/Z/d9");
        fakeFolder.serverErrorPaths().append("Y/Z/d2", 503);
        fakeFolder.serverErrorPaths().append("Y/Z/d3", 503);
        QVERIFY(!fakeFolder.syncOnce());
        QCoreApplication::processEvents(); // should not crash

        QSet<QString> seen;
        for(const QList<QVariant> &args : completeSpy) {
            auto item = args[0].value<SyncFileItemPtr>();
            qDebug() << item->_file << item->isDirectory() << item->_status;
            QVERIFY(!seen.contains(item->_file)); // signal only sent once per item
            seen.insert(item->_file);
            if (item->_file == "Y/Z/d2") {
                QVERIFY(item->_status == SyncFileItem::NormalError);
            } else if (item->_file == "Y/Z/d3") {
                QVERIFY(item->_status != SyncFileItem::Success);
            } else if (!item->isDirectory()) {
                QVERIFY(item->_status == SyncFileItem::Success);
            }
        }
    }

    void testFakeConflict_data()
    {
        QTest::addColumn<bool>("sameMtime");
        QTest::addColumn<QByteArray>("checksums");

        QTest::addColumn<int>("expectedGET");

        QTest::newRow("Same mtime, but no server checksum -> ignored in reconcile")
            << true << QByteArray()
            << 1;

        QTest::newRow("Same mtime, weak server checksum differ -> downloaded")
            << true << QByteArray("Adler32:bad")
            << 1;

        QTest::newRow("Same mtime, matching weak checksum -> skipped")
            << true << QByteArray("Adler32:2a2010d")
            << 0;

        QTest::newRow("Same mtime, strong server checksum differ -> downloaded")
            << true << QByteArray("SHA1:bad")
            << 1;

        QTest::newRow("Same mtime, matching strong checksum -> skipped")
            << true << QByteArray("SHA1:56900fb1d337cf7237ff766276b9c1e8ce507427")
            << 0;


        QTest::newRow("mtime changed, but no server checksum -> download")
            << false << QByteArray()
            << 1;

        QTest::newRow("mtime changed, weak checksum match -> download anyway")
            << false << QByteArray("Adler32:2a2010d")
            << 1;

        QTest::newRow("mtime changed, strong checksum match -> skip")
            << false << QByteArray("SHA1:56900fb1d337cf7237ff766276b9c1e8ce507427")
            << 0;
    }

    void testFakeConflict()
    {
        QFETCH(bool, sameMtime);
        QFETCH(QByteArray, checksums);
        QFETCH(int, expectedGET);

        FakeFolder fakeFolder{ FileInfo::A12_B12_C12_S12() };

        int nGET = 0;
        fakeFolder.setServerOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &, QIODevice *) {
            if (op == QNetworkAccessManager::GetOperation) {
                ++nGET;
            }
            return nullptr;
        });

        // For directly editing the remote checksum
        auto &remoteInfo = fakeFolder.remoteModifier();

        // Base mtime with no ms content (filesystem is seconds only)
        auto mtime = QDateTime::currentDateTimeUtc().addDays(-4);
        mtime.setMSecsSinceEpoch(mtime.toMSecsSinceEpoch() / 1000 * 1000);

        fakeFolder.localModifier().setContents("A/a1", 'C');
        fakeFolder.localModifier().setModTime("A/a1", mtime);
        fakeFolder.remoteModifier().setContents("A/a1", 'C');
        if (!sameMtime) {
            mtime = mtime.addDays(1);
        }
        fakeFolder.remoteModifier().setModTime("A/a1", mtime);
        remoteInfo.find("A/a1")->checksums = checksums;
        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(nGET, expectedGET);

        // check that mtime in journal and filesystem agree
        QString a1path = fakeFolder.localPath() + "A/a1";
        SyncJournalFileRecord a1record;
        QVERIFY(fakeFolder.syncJournal().getFileRecord(QByteArray("A/a1"), &a1record));
        QCOMPARE(a1record._modtime, (qint64)FileSystem::getModTime(a1path));

        // Extra sync reads from db, no difference
        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(nGET, expectedGET);
    }

    /**
     * Checks whether SyncFileItems have the expected properties before start
     * of propagation.
     */
    void testSyncFileItemProperties()
    {
        auto initialMtime = QDateTime::currentDateTimeUtc().addDays(-7);
        auto changedMtime = QDateTime::currentDateTimeUtc().addDays(-4);
        auto changedMtime2 = QDateTime::currentDateTimeUtc().addDays(-3);

        // Base mtime with no ms content (filesystem is seconds only)
        initialMtime.setMSecsSinceEpoch(initialMtime.toMSecsSinceEpoch() / 1000 * 1000);
        changedMtime.setMSecsSinceEpoch(changedMtime.toMSecsSinceEpoch() / 1000 * 1000);
        changedMtime2.setMSecsSinceEpoch(changedMtime2.toMSecsSinceEpoch() / 1000 * 1000);

        // Ensure the initial mtimes are as expected
        auto initialFileInfo = FileInfo::A12_B12_C12_S12();
        initialFileInfo.setModTime("A/a1", initialMtime);
        initialFileInfo.setModTime("B/b1", initialMtime);
        initialFileInfo.setModTime("C/c1", initialMtime);

        FakeFolder fakeFolder{ initialFileInfo };


        // upload a
        fakeFolder.localModifier().appendByte("A/a1");
        fakeFolder.localModifier().setModTime("A/a1", changedMtime);
        // download b
        fakeFolder.remoteModifier().appendByte("B/b1");
        fakeFolder.remoteModifier().setModTime("B/b1", changedMtime);
        // conflict c
        fakeFolder.localModifier().appendByte("C/c1");
        fakeFolder.localModifier().appendByte("C/c1");
        fakeFolder.localModifier().setModTime("C/c1", changedMtime);
        fakeFolder.remoteModifier().appendByte("C/c1");
        fakeFolder.remoteModifier().setModTime("C/c1", changedMtime2);

        connect(&fakeFolder.syncEngine(), &SyncEngine::aboutToPropagate, [&](SyncFileItemVector &items) {
            SyncFileItemPtr a1, b1, c1;
            for (auto &item : items) {
                if (item->_file == "A/a1") {
                    a1 = item;
                }
                if (item->_file == "B/b1") {
                    b1 = item;
                }
                if (item->_file == "C/c1") {
                    c1 = item;
                }
            }

            // a1: should have local size and modtime
            QVERIFY(a1);
            QCOMPARE(a1->_instruction, CSYNC_INSTRUCTION_SYNC);
            QCOMPARE(a1->_direction, SyncFileItem::Up);
            QCOMPARE(a1->_size, qint64(5));

            QCOMPARE(Utility::qDateTimeFromTime_t(a1->_modtime), changedMtime);
            QCOMPARE(a1->_previousSize, qint64(4));
            QCOMPARE(Utility::qDateTimeFromTime_t(a1->_previousModtime), initialMtime);

            // b2: should have remote size and modtime
            QVERIFY(b1);
            QCOMPARE(b1->_instruction, CSYNC_INSTRUCTION_SYNC);
            QCOMPARE(b1->_direction, SyncFileItem::Down);
            QCOMPARE(b1->_size, qint64(17));
            QCOMPARE(Utility::qDateTimeFromTime_t(b1->_modtime), changedMtime);
            QCOMPARE(b1->_previousSize, qint64(16));
            QCOMPARE(Utility::qDateTimeFromTime_t(b1->_previousModtime), initialMtime);

            // c1: conflicts are downloads, so remote size and modtime
            QVERIFY(c1);
            QCOMPARE(c1->_instruction, CSYNC_INSTRUCTION_CONFLICT);
            QCOMPARE(c1->_direction, SyncFileItem::None);
            QCOMPARE(c1->_size, qint64(25));
            QCOMPARE(Utility::qDateTimeFromTime_t(c1->_modtime), changedMtime2);
            QCOMPARE(c1->_previousSize, qint64(26));
            QCOMPARE(Utility::qDateTimeFromTime_t(c1->_previousModtime), changedMtime);
        });

        QVERIFY(fakeFolder.syncOnce());
    }

    /**
     * Checks whether subsequent large uploads are skipped after a 507 error
     */
    void testInsufficientRemoteStorage()
    {
        FakeFolder fakeFolder{ FileInfo::A12_B12_C12_S12() };

        // Disable parallel uploads
        SyncOptions syncOptions;
        syncOptions._parallelNetworkJobs = 0;
        fakeFolder.syncEngine().setSyncOptions(syncOptions);

        // Produce an error based on upload size
        int remoteQuota = 1000;
        int n507 = 0, nPUT = 0;
        QObject parent;
        fakeFolder.setServerOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *outgoingData) -> QNetworkReply * {
            Q_UNUSED(outgoingData)

            if (op == QNetworkAccessManager::PutOperation) {
                nPUT++;
                if (request.rawHeader("OC-Total-Length").toInt() > remoteQuota) {
                    n507++;
                    return new FakeErrorReply(op, request, &parent, 507);
                }
            }
            return nullptr;
        });

        fakeFolder.localModifier().insert("A/big", 800);
        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(nPUT, 1);
        QCOMPARE(n507, 0);

        nPUT = 0;
        fakeFolder.localModifier().insert("A/big1", 500); // ok
        fakeFolder.localModifier().insert("A/big2", 1200); // 507 (quota guess now 1199)
        fakeFolder.localModifier().insert("A/big3", 1200); // skipped
        fakeFolder.localModifier().insert("A/big4", 1500); // skipped
        fakeFolder.localModifier().insert("A/big5", 1100); // 507 (quota guess now 1099)
        fakeFolder.localModifier().insert("A/big6", 900); // ok (quota guess now 199)
        fakeFolder.localModifier().insert("A/big7", 200); // skipped
        fakeFolder.localModifier().insert("A/big8", 199); // ok (quota guess now 0)

        fakeFolder.localModifier().insert("B/big8", 1150); // 507
        QVERIFY(!fakeFolder.syncOnce());
        QCOMPARE(nPUT, 6);
        QCOMPARE(n507, 3);
    }

    // Checks whether downloads with bad checksums are accepted
    void testChecksumValidation()
    {
        FakeFolder fakeFolder{ FileInfo::A12_B12_C12_S12() };
        QObject parent;

        QByteArray checksumValue;
        QByteArray checksumValueRecalculated;
        QByteArray contentMd5Value;
        bool isChecksumRecalculateSupported = false;

        fakeFolder.setServerOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (op == QNetworkAccessManager::GetOperation) {
                auto reply = new FakeGetReply(fakeFolder.remoteModifier(), op, request, &parent);
                if (!checksumValue.isNull()) {
                    reply->setRawHeader(OCC::checkSumHeaderC, checksumValue);
                }
                if (!contentMd5Value.isNull()) {
                    reply->setRawHeader(OCC::contentMd5HeaderC, contentMd5Value);
                }
                return reply;
            } else if (op == QNetworkAccessManager::CustomOperation) {
                if (request.hasRawHeader(OCC::checksumRecalculateOnServerHeaderC)) {
                    if (!isChecksumRecalculateSupported) {
                        return new FakeErrorReply(op, request, &parent, 402);
                    }
                    auto reply = new FakeGetReply(fakeFolder.remoteModifier(), op, request, &parent);
                    reply->setRawHeader(OCC::checkSumHeaderC, checksumValueRecalculated);
                    return reply;
                }
            }
            return nullptr;
        });

        // Basic case
        fakeFolder.remoteModifier().create("A/a3", 16, 'A');
        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());

        // Bad OC-Checksum
        checksumValue = "SHA1:bad";
        fakeFolder.remoteModifier().create("A/a4", 16, 'A');
        QVERIFY(!fakeFolder.syncOnce());

        const QByteArray matchedSha1Checksum(QByteArrayLiteral("SHA1:19b1928d58a2030d08023f3d7054516dbc186f20"));
        const QByteArray mismatchedSha1Checksum(matchedSha1Checksum.chopped(1));

        // Good OC-Checksum
        checksumValue = matchedSha1Checksum; // printf 'A%.0s' {1..16} | sha1sum -
        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());
        checksumValue = QByteArray();

        // Bad Content-MD5
        contentMd5Value = "bad";
        fakeFolder.remoteModifier().create("A/a5", 16, 'A');
        QVERIFY(!fakeFolder.syncOnce());

        // Good Content-MD5
        contentMd5Value = "d8a73157ce10cd94a91c2079fc9a92c8"; // printf 'A%.0s' {1..16} | md5sum -
        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());

        // Invalid OC-Checksum is ignored
        checksumValue = "garbage";
        // contentMd5Value is still good
        fakeFolder.remoteModifier().create("A/a6", 16, 'A');
        QVERIFY(fakeFolder.syncOnce());
        contentMd5Value = "bad";
        fakeFolder.remoteModifier().create("A/a7", 16, 'A');
        QVERIFY(!fakeFolder.syncOnce());
        contentMd5Value.clear();
        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());

        // OC-Checksum contains Unsupported checksums
        checksumValue = "Unsupported:XXXX SHA1:invalid Invalid:XxX";
        fakeFolder.remoteModifier().create("A/a8", 16, 'A');
        QVERIFY(!fakeFolder.syncOnce()); // Since the supported SHA1 checksum is invalid, no download
        checksumValue =  "Unsupported:XXXX SHA1:19b1928d58a2030d08023f3d7054516dbc186f20 Invalid:XxX";
        QVERIFY(fakeFolder.syncOnce()); // The supported SHA1 checksum is valid now, so the file are downloaded
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());

        // Begin Test mismatch recalculation---------------------------------------------------------------------------------

        const auto prevServerVersion = fakeFolder.account()->serverVersion();
        fakeFolder.account()->setServerVersion(QStringLiteral("%1.0.0").arg(fakeFolder.account()->checksumRecalculateServerVersionMinSupportedMajor()));

        // Mismatched OC-Checksum and X-Recalculate-Hash is not supported -> sync must fail
        isChecksumRecalculateSupported = false;
        checksumValue = mismatchedSha1Checksum;
        checksumValueRecalculated = matchedSha1Checksum;
        fakeFolder.remoteModifier().create("A/a9", 16, 'A');
        QVERIFY(!fakeFolder.syncOnce());

        // Mismatched OC-Checksum and X-Recalculate-Hash is supported, but, recalculated checksum is again mismatched -> sync must fail
        isChecksumRecalculateSupported = true;
        checksumValue = mismatchedSha1Checksum;
        checksumValueRecalculated = mismatchedSha1Checksum;
        QVERIFY(!fakeFolder.syncOnce());

        // Mismatched OC-Checksum and X-Recalculate-Hash is supported, and, recalculated checksum is a match -> sync must succeed
        isChecksumRecalculateSupported = true;
        checksumValue = mismatchedSha1Checksum;
        checksumValueRecalculated = matchedSha1Checksum;
        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());
        checksumValue = QByteArray();

        fakeFolder.account()->setServerVersion(prevServerVersion);
        // End Test mismatch recalculation-----------------------------------------------------------------------------------
    }

    void testChecksumMismatchKeepsExistingDownloadUntilRetry()
    {
        QObject replyOwner;
        FakeFolder fakeFolder{ FileInfo{} };
        const auto path = u"existing-file"_s;
        constexpr auto fileSize = qsizetype{ 16 };
        const QByteArray initialContent(fileSize, 'A');
        const QByteArray newContent(fileSize, 'B');
        const auto initialTime = QDateTime::currentDateTimeUtc().addDays(-2);
        const auto serverVersionWithoutRecalculation = fakeFolder.account()->checksumRecalculateServerVersionMinSupportedMajor() - 1;
        fakeFolder.account()->setServerVersion(QStringLiteral("%1.0.0").arg(serverVersionWithoutRecalculation));
        QVERIFY(!fakeFolder.account()->isChecksumRecalculateRequestSupported());
        fakeFolder.remoteModifier().insert(path, fileSize, 'A');
        fakeFolder.remoteModifier().setModTime(path, initialTime);
        QVERIFY(fakeFolder.syncOnce());
        SyncJournalFileRecord initialRecord;
        QVERIFY(fakeFolder.syncJournal().getFileRecord(path, &initialRecord));
        QVERIFY(initialRecord.isValid());
        const QDir localDirectory(fakeFolder.localPath());
        const auto localPath = localDirectory.filePath(path);
        const auto readLocalFile = [&localPath]() {
            QFile file(localPath);
            return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
        };
        QCOMPARE(readLocalFile(), initialContent);

        fakeFolder.remoteModifier().setContents(path, 'B');
        fakeFolder.remoteModifier().setModTime(path, initialTime.addDays(1));
        const auto newEtag = fakeFolder.remoteModifier().find(path)->etag;
        QVERIFY(newEtag != initialRecord._etag);
        const auto initialDigest = QCryptographicHash::hash(initialContent, QCryptographicHash::Sha1).toHex();
        const auto newDigest = QCryptographicHash::hash(newContent, QCryptographicHash::Sha1).toHex();
        QVERIFY(initialDigest != newDigest);
        QByteArray advertisedChecksum = "SHA1:" + initialDigest;
        QList<QByteArray> ranges;
        fakeFolder.setServerOverride([&](QNetworkAccessManager::Operation operation, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (operation != QNetworkAccessManager::GetOperation || getFilePathFromUrl(request.url()) != path) {
                return nullptr;
            }
            ranges.append(request.rawHeader("Range"));
            auto *reply = new FakeGetReply(fakeFolder.remoteModifier(), operation, request, &replyOwner);
            reply->setRawHeader(OCC::checkSumHeaderC, advertisedChecksum);
            return reply;
        });

        ItemCompletedSpy completed(fakeFolder);
        QVERIFY(!fakeFolder.syncOnce());
        QCOMPARE(ranges, (QList<QByteArray>{ QByteArray() }));
        const auto rejectedItem = completed.findItem(path);
        QVERIFY(rejectedItem);
        QCOMPARE(rejectedItem->_status, SyncFileItem::SoftError);
        QVERIFY(rejectedItem->_errorString.contains(u"The downloaded file does not match the checksum"_s));
        QVERIFY(rejectedItem->_errorString.contains(QString::fromLatin1(initialDigest)));
        QVERIFY(rejectedItem->_errorString.contains(QString::fromLatin1(newDigest)));
        QCOMPARE(fakeFolder.syncEngine().isAnotherSyncNeeded(), ImmediateFollowUp);
        QCOMPARE(readLocalFile(), initialContent);
        SyncJournalFileRecord retainedRecord;
        QVERIFY(fakeFolder.syncJournal().getFileRecord(path, &retainedRecord));
        QVERIFY(retainedRecord.isValid());
        QCOMPARE(retainedRecord._etag, initialRecord._etag);
        const auto rejectedDownload = fakeFolder.syncJournal().getDownloadInfo(path);
        QVERIFY(rejectedDownload._valid);
        QVERIFY(!rejectedDownload._tmpfile.isEmpty());
        QVERIFY(!QFile::exists(localDirectory.filePath(rejectedDownload._tmpfile)));

        advertisedChecksum = "SHA1:" + newDigest;
        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(ranges, (QList<QByteArray>{ QByteArray(), QByteArray() }));
        QCOMPARE(fakeFolder.remoteModifier().find(path)->etag, newEtag);
        QCOMPARE(readLocalFile(), newContent);
        SyncJournalFileRecord updatedRecord;
        QVERIFY(fakeFolder.syncJournal().getFileRecord(path, &updatedRecord));
        QVERIFY(updatedRecord.isValid());
        QCOMPARE(updatedRecord._etag, newEtag);
    }

    // Tests the behavior of invalid filename detection
    void testInvalidFilenameRegex()
    {
        FakeFolder fakeFolder{ FileInfo::A12_B12_C12_S12() };

#ifndef Q_OS_WIN  // We can't have local file with these character
        // For current servers, no characters are forbidden
        fakeFolder.syncEngine().account()->setServerVersion("10.0.0");
        fakeFolder.localModifier().insert("A/\\:?*\"<>|.txt");
        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());

        // For legacy servers, some characters were forbidden by the client
        fakeFolder.syncEngine().account()->setServerVersion("8.0.0");
        fakeFolder.localModifier().insert("B/\\:?*\"<>|.txt");
        QVERIFY(fakeFolder.syncOnce());
        QVERIFY(!fakeFolder.currentRemoteState().find("B/\\:?*\"<>|.txt"));
#endif

        // We can override that by setting the capability
        fakeFolder.syncEngine().account()->setCapabilities({ { "dav", QVariantMap{ { "invalidFilenameRegex", "" } } } });
        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());

        // Check that new servers also accept the capability
        fakeFolder.syncEngine().account()->setServerVersion("10.0.0");
        fakeFolder.syncEngine().account()->setCapabilities({ { "dav", QVariantMap{ { "invalidFilenameRegex", "my[fgh]ile" } } } });
        fakeFolder.localModifier().insert("C/myfile.txt");
        QVERIFY(fakeFolder.syncOnce());
        QVERIFY(!fakeFolder.currentRemoteState().find("C/myfile.txt"));
    }

    void testStaleIgnoredFileMissingOnBothSides()
    {
        const auto stale = u"stale.zzslop"_s;
        const auto localOnly = u"local-only.zzslop"_s;
        const auto serverOnly = u"server-only.zzslop"_s;
        const auto missingUnignored = u"missing-unignored.txt"_s;
        const auto sentinel = u"sentinel.txt"_s;

        FileInfo seed;
        const QStringList seededPaths{stale, localOnly, serverOnly, missingUnignored, sentinel};
        for (const auto &path : seededPaths) {
            seed.insert(path);
        }
        FakeFolder fakeFolder{seed};
        auto &engine = fakeFolder.syncEngine();
        auto &journal = fakeFolder.syncJournal();
        const auto vfs = engine.syncOptions()._vfs;
        QVERIFY(vfs);
        QCOMPARE(vfs->mode(), Vfs::Off);

        for (const auto &path : seededPaths) {
            SyncJournalFileRecord record;
            QVERIFY(journal.getFileRecord(path.toUtf8(), &record));
            QVERIFY(record.isValid());
            QCOMPARE(record._type, ItemTypeFile);
        }

        engine.excludedFiles().addManualExclude(u"*.zzslop"_s);
        QCOMPARE(engine.excludedFiles().traversalPatternMatch(stale, ItemTypeFile), CSYNC_FILE_EXCLUDE_LIST);

        fakeFolder.localModifier().remove(stale);
        fakeFolder.remoteModifier().remove(stale);

        int davListings = 0;
        fakeFolder.setServerOverride([&davListings](QNetworkAccessManager::Operation op, const QNetworkRequest &req, QIODevice *) -> QNetworkReply * {
            if (op == QNetworkAccessManager::CustomOperation
                && req.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray() == QByteArrayLiteral("PROPFIND")
                && req.rawHeader(QByteArrayLiteral("Depth")) == QByteArrayLiteral("1")) {
                ++davListings;
            }
            return nullptr;
        });

        // With local discovery skipped, an omitted entry is not evidence of absence.
        {
            engine.setLocalDiscoveryOptions(OCC::LocalDiscoveryStyle::DatabaseAndFilesystem);
            QVERIFY(!engine.shouldDiscoverLocally(QString{}));
            journal.forceRemoteDiscoveryNextSync();
            ItemCompletedSpy completed(fakeFolder);
            const auto before = davListings;
            QVERIFY(fakeFolder.syncOnce());
            QVERIFY(davListings > before);
            const auto ignoredItem = completed.findItem(stale);
            QVERIFY(ignoredItem);
            QCOMPARE(ignoredItem->destination(), stale);
            QCOMPARE(ignoredItem->_status, SyncFileItem::FileIgnored);

            SyncJournalFileRecord staleRecord;
            QVERIFY(journal.getFileRecord(stale.toUtf8(), &staleRecord));
            QVERIFY(staleRecord.isValid());
        }

        fakeFolder.remoteModifier().remove(localOnly);
        fakeFolder.localModifier().remove(serverOnly);
        fakeFolder.localModifier().remove(missingUnignored);
        fakeFolder.remoteModifier().remove(missingUnignored);

        QList<bool> staleRowPresent;
        QList<int> staleEvents;
        for (int sync = 0; sync < 2; ++sync) {
            engine.setLocalDiscoveryOptions(OCC::LocalDiscoveryStyle::FilesystemOnly);
            journal.forceRemoteDiscoveryNextSync();
            ItemCompletedSpy completed(fakeFolder);
            const auto before = davListings;
            QVERIFY(fakeFolder.syncOnce());
            QVERIFY(davListings > before);

            auto local = fakeFolder.currentLocalState();
            auto server = fakeFolder.currentRemoteState();
            QVERIFY(!local.find(stale));
            QVERIFY(!server.find(stale));
            QVERIFY(local.find(localOnly));
            QVERIFY(!server.find(localOnly));
            QVERIFY(!local.find(serverOnly));
            QVERIFY(server.find(serverOnly));
            QVERIFY(local.find(sentinel));
            QVERIFY(server.find(sentinel));

            // The unignored path, absent from the same two listings, follows ordinary stale-row cleanup.
            SyncJournalFileRecord absentControl;
            QVERIFY(journal.getFileRecord(missingUnignored.toUtf8(), &absentControl));
            QVERIFY(!absentControl.isValid());

            SyncJournalFileRecord staleRecord;
            QVERIFY(journal.getFileRecord(stale.toUtf8(), &staleRecord));
            staleRowPresent.append(staleRecord.isValid());
            for (const auto &path : {localOnly, serverOnly, sentinel}) {
                SyncJournalFileRecord control;
                QVERIFY(journal.getFileRecord(path.toUtf8(), &control));
                QVERIFY(control.isValid());
            }

            int staleEventCount = 0;
            for (const auto &args : completed) {
                const auto item = args[0].value<SyncFileItemPtr>();
                if (item->destination() == stale) {
                    ++staleEventCount;
                }
            }
            staleEvents.append(staleEventCount);
        }

        QCOMPARE(staleRowPresent, (QList<bool>{false, false}));
        QCOMPARE(staleEvents, (QList<int>{0, 0}));
    }

    void testDiscoveryHiddenFile()
    {
        FakeFolder fakeFolder{ FileInfo::A12_B12_C12_S12() };
        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());

        // We can't depend on currentLocalState for hidden files since
        // it should rightfully skip things like download temporaries
        auto localFileExists = [&](QString name) {
            return QFileInfo(fakeFolder.localPath() + name).exists();
        };

        fakeFolder.syncEngine().setIgnoreHiddenFiles(true);
        fakeFolder.remoteModifier().insert("A/.hidden");
        fakeFolder.localModifier().insert("B/.hidden");
        QVERIFY(fakeFolder.syncOnce());
        QVERIFY(!localFileExists("A/.hidden"));
        QVERIFY(!fakeFolder.currentRemoteState().find("B/.hidden"));

        fakeFolder.syncEngine().setIgnoreHiddenFiles(false);
        fakeFolder.syncJournal().forceRemoteDiscoveryNextSync();
        QVERIFY(fakeFolder.syncOnce());
        QVERIFY(localFileExists("A/.hidden"));
        QVERIFY(fakeFolder.currentRemoteState().find("B/.hidden"));
    }

    void testNoLocalEncoding()
    {
        auto utf8Locale = QTextCodec::codecForLocale();
        if (utf8Locale->mibEnum() != 106) {
            QSKIP("Test only works for UTF8 locale");
        }

        FakeFolder fakeFolder{ FileInfo::A12_B12_C12_S12() };
        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());

        // Utf8 locale can sync both
        fakeFolder.remoteModifier().insert("A/tößt");
        fakeFolder.remoteModifier().insert("A/t𠜎t");
        QVERIFY(fakeFolder.syncOnce());
        QVERIFY(fakeFolder.currentLocalState().find("A/tößt"));
        QVERIFY(fakeFolder.currentLocalState().find("A/t𠜎t"));

#if !defined(Q_OS_MACOS) && !defined(Q_OS_WIN)
        try {
            // Try again with a locale that can represent ö but not 𠜎 (4-byte utf8).
            QTextCodec::setCodecForLocale(QTextCodec::codecForName("ISO-8859-15"));
            QVERIFY(QTextCodec::codecForLocale()->mibEnum() == 111);

            fakeFolder.remoteModifier().insert("B/tößt");
            fakeFolder.remoteModifier().insert("B/t𠜎t");
            QVERIFY(fakeFolder.syncOnce());
            QVERIFY(fakeFolder.currentLocalState().find("B/tößt"));
            QVERIFY(!fakeFolder.currentLocalState().find("B/t𠜎t"));
            QVERIFY(!fakeFolder.currentLocalState().find("B/t?t"));
            QVERIFY(!fakeFolder.currentLocalState().find("B/t??t"));
            QVERIFY(!fakeFolder.currentLocalState().find("B/t???t"));
            QVERIFY(!fakeFolder.currentLocalState().find("B/t????t"));
            QVERIFY(fakeFolder.syncOnce());
            QVERIFY(fakeFolder.currentRemoteState().find("B/tößt"));
            QVERIFY(fakeFolder.currentRemoteState().find("B/t𠜎t"));

            // Try again with plain ascii
            QTextCodec::setCodecForLocale(QTextCodec::codecForName("ASCII"));
            QVERIFY(QTextCodec::codecForLocale()->mibEnum() == 3);

            fakeFolder.remoteModifier().insert("C/tößt");
            QVERIFY(fakeFolder.syncOnce());
            QVERIFY(!fakeFolder.currentLocalState().find("C/tößt"));
            QVERIFY(!fakeFolder.currentLocalState().find("C/t??t"));
            QVERIFY(!fakeFolder.currentLocalState().find("C/t????t"));
            QVERIFY(fakeFolder.syncOnce());
            QVERIFY(fakeFolder.currentRemoteState().find("C/tößt"));

        }
        catch (const std::filesystem::filesystem_error &e)
        {
            qCritical() << e.what() << e.path1().c_str() << e.path2().c_str() << e.code().message().c_str();
        }
        catch (const std::system_error &e)
        {
            qCritical() << e.what() << e.code().message().c_str();
        }
        catch (...)
        {
            qCritical() << "exception unknown";
        }
        QTextCodec::setCodecForLocale(utf8Locale);
#endif
    }

    // Aborting has had bugs when there are parallel upload jobs
    void testUploadV1Multiabort()
    {
        FakeFolder fakeFolder{ FileInfo{} };
        SyncOptions options;
        options._initialChunkSize = 10;
        options.setMaxChunkSize(10);
        options.setMinChunkSize(10);
        fakeFolder.syncEngine().setSyncOptions(options);

        QObject parent;
        int nPUT = 0;
        fakeFolder.setServerOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (op == QNetworkAccessManager::PutOperation) {
                ++nPUT;
                return new FakeHangingReply(op, request, &parent);
            }
            return nullptr;
        });

        fakeFolder.localModifier().insert("file", 100, 'W');
        QTimer::singleShot(100, &fakeFolder.syncEngine(), [&]() { fakeFolder.syncEngine().abort(); });
        QVERIFY(!fakeFolder.syncOnce());

        QCOMPARE(nPUT, 3);
    }

    void testAbortedDownloadDoesNotChangeErrorBlacklist_data()
    {
        QTest::addColumn<bool>("cancelLocally");
        QTest::addColumn<bool>("existingEntry");
        QTest::newRow("no-prior-error") << true << false;
        QTest::newRow("expired-prior-error") << true << true;
        QTest::newRow("server-error") << false << false;
    }

    void testAbortedDownloadDoesNotChangeErrorBlacklist()
    {
        QFETCH(bool, cancelLocally);
        QFETCH(bool, existingEntry);
        const auto path = u"file"_s;
        bool aborted = false;
        QObject replyOwner;
        FakeFolder fakeFolder{FileInfo{}};
        fakeFolder.remoteModifier().insert(path, 100);

        const auto *remote = fakeFolder.remoteModifier().find(path);
        QVERIFY(remote);
        QVERIFY(!remote->etag.isEmpty());
        constexpr qint64 priorTryTime = 1;
        constexpr qint64 priorIgnoreDuration = 1;
        if (existingEntry) {
            SyncJournalErrorBlacklistRecord entry;
            entry._file = path;
            entry._lastTryEtag = remote->etag;
            entry._retryCount = 2;
            entry._errorString = u"Earlier error"_s;
            // Valid, but old enough to allow discovery to retry it.
            entry._lastTryTime = priorTryTime;
            entry._ignoreDuration = priorIgnoreDuration;
            fakeFolder.syncJournal().setErrorBlacklistEntry(entry);
        }
        const auto before = fakeFolder.syncJournal().errorBlacklistEntry(path);
        QCOMPARE(before.isValid(), existingEntry);
        if (existingEntry) {
            QCOMPARE(before._lastTryEtag, remote->etag);
            QCOMPARE(before._retryCount, 2);
            QCOMPARE(before._errorString, u"Earlier error"_s);
            QCOMPARE(before._lastTryTime, priorTryTime);
            QCOMPARE(before._ignoreDuration, priorIgnoreDuration);
        }

        class DownloadWaitingForAbort : public FakeHangingReply
        {
        public:
            DownloadWaitingForAbort(QNetworkAccessManager::Operation operation, QNetworkRequest request, QObject *parent, bool &aborted)
                : FakeHangingReply(operation, withoutTimeout(request), parent)
                , _aborted(aborted)
            {
                setAttribute(QNetworkRequest::HttpStatusCodeAttribute, 200);
            }

            void abort() override
            {
                _aborted = true;
                FakeHangingReply::abort();
            }

        private:
            static QNetworkRequest withoutTimeout(QNetworkRequest request)
            {
                request.setTransferTimeout(0);
                return request;
            }

            bool &_aborted;
        };

        fakeFolder.setServerOverride([&](QNetworkAccessManager::Operation operation, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (operation != QNetworkAccessManager::GetOperation || !request.url().path().endsWith(u'/' + path)) {
                return nullptr;
            }
            if (!cancelLocally) {
                return new FakeErrorReply(operation, request, &replyOwner, 500);
            }
            auto &engine = fakeFolder.syncEngine();
            QMetaObject::invokeMethod(&engine, &SyncEngine::abort, Qt::QueuedConnection);
            return new DownloadWaitingForAbort(operation, request, &replyOwner, aborted);
        });

        ItemCompletedSpy completed(fakeFolder);
        QVERIFY(!fakeFolder.syncOnce());
        QCOMPARE(aborted, cancelLocally);
        const auto entry = fakeFolder.syncJournal().errorBlacklistEntry(path);
        QCOMPARE(entry.isValid(), existingEntry || !cancelLocally);
        if (existingEntry) {
            QCOMPARE(entry._file, before._file);
            QCOMPARE(entry._lastTryEtag, before._lastTryEtag);
            QCOMPARE(entry._lastTryModtime, before._lastTryModtime);
            QCOMPARE(entry._retryCount, before._retryCount);
            QCOMPARE(entry._errorString, before._errorString);
            QCOMPARE(entry._lastTryTime, before._lastTryTime);
            QCOMPARE(entry._ignoreDuration, before._ignoreDuration);
            QCOMPARE(entry._renameTarget, before._renameTarget);
            QCOMPARE(entry._errorCategory, before._errorCategory);
            QCOMPARE(entry._requestId, before._requestId);
        } else if (!cancelLocally) {
            QCOMPARE(entry._retryCount, 1);
        }
        if (cancelLocally) {
            const auto item = completed.findItem(path);
            QVERIFY(item);
            QCOMPARE(item->_status, SyncFileItem::SoftError);
        }
    }

#ifndef Q_OS_WIN
    void testPropagatePermissions()
    {
        FakeFolder fakeFolder{FileInfo::A12_B12_C12_S12()};
        auto perm = QFileDevice::Permission(0x7704); // user/owner: rwx, group: r, other: -
        QFile::setPermissions(fakeFolder.localPath() + "A/a1", perm);
        QFile::setPermissions(fakeFolder.localPath() + "A/a2", perm);
        fakeFolder.syncOnce(); // get the metadata-only change out of the way
        fakeFolder.remoteModifier().appendByte("A/a1");
        fakeFolder.remoteModifier().appendByte("A/a2");
        fakeFolder.localModifier().appendByte("A/a2");
        fakeFolder.localModifier().appendByte("A/a2");
        fakeFolder.syncOnce(); // perms should be preserved
        QCOMPARE(QFileInfo(fakeFolder.localPath() + "A/a1").permissions(), perm);
        QCOMPARE(QFileInfo(fakeFolder.localPath() + "A/a2").permissions(), perm);

        auto conflictName = fakeFolder.syncJournal().conflictRecord(fakeFolder.syncJournal().conflictRecordPaths().first()).path;
        QVERIFY(conflictName.contains("A/a2"));
        QCOMPARE(QFileInfo(fakeFolder.localPath() + conflictName).permissions(), perm);
    }
#endif

    void testEmptyLocalButHasRemote()
    {
        FakeFolder fakeFolder{ FileInfo{} };
        fakeFolder.remoteModifier().mkdir("foo");

        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());

        QVERIFY(fakeFolder.currentLocalState().find("foo"));

    }

    // Check that server mtime is set on directories on initial propagation
    void testDirectoryInitialMtime()
    {
        FakeFolder fakeFolder{ FileInfo{} };
        fakeFolder.remoteModifier().mkdir("foo");
        fakeFolder.remoteModifier().insert("foo/bar");
        auto datetime = QDateTime::currentDateTime();
        datetime.setSecsSinceEpoch(datetime.toSecsSinceEpoch()); // wipe ms
        fakeFolder.remoteModifier().find("foo")->lastModified = datetime;

        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());

        QCOMPARE(QFileInfo(fakeFolder.localPath() + "foo").lastModified(), datetime);
    }

    // A local file should not be modified after upload to server if nothing has changed.
    void testLocalFileInitialMtime()
    {
        constexpr auto fooFolder = "foo/";
        constexpr auto barFile = "foo/bar";

        FakeFolder fakeFolder{FileInfo{}};
        fakeFolder.localModifier().mkdir(fooFolder);
        fakeFolder.localModifier().insert(barFile);

        const auto localDiskFileModifier = dynamic_cast<DiskFileModifier &>(fakeFolder.localModifier());

        const auto localFile = localDiskFileModifier.find(barFile);
        const auto localFileInfo = QFileInfo(localFile);
        const auto expectedMtime = localFileInfo.metadataChangeTime();

        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());

        const auto currentMtime = localFileInfo.metadataChangeTime();
        QCOMPARE(currentMtime, expectedMtime);
    }

    /**
     * Checks whether subsequent large uploads are skipped after a 507 error
     */
    void testErrorsWithBulkUpload()
    {
        QSKIP("bulk upload is disabled");

        FakeFolder fakeFolder{ FileInfo::A12_B12_C12_S12() };
        fakeFolder.syncEngine().account()->setCapabilities({ { "dav", QVariantMap{ {"bulkupload", "1.0"} } } });

        // Disable parallel uploads
        SyncOptions syncOptions;
        syncOptions._parallelNetworkJobs = 0;
        fakeFolder.syncEngine().setSyncOptions(syncOptions);

        int nPUT = 0;
        int nPOST = 0;
        fakeFolder.setServerOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *outgoingData) -> QNetworkReply * {
            auto contentType = request.header(QNetworkRequest::ContentTypeHeader).toString();
            if (op == QNetworkAccessManager::PostOperation) {
                ++nPOST;
                if (contentType.startsWith(QStringLiteral("multipart/related; boundary="))) {
                    auto hasAnError = false;
                    auto jsonReplyObject = fakeFolder.forEachReplyPart(outgoingData, contentType, [&hasAnError] (const QMap<QString, QByteArray> &allHeaders) -> QJsonObject {
                        auto reply = QJsonObject{};
                        const auto fileName = allHeaders[QStringLiteral("x-file-path")];
                        if (fileName.endsWith("A/big2") ||
                                fileName.endsWith("A/big3") ||
                                fileName.endsWith("A/big4") ||
                                fileName.endsWith("A/big5") ||
                                fileName.endsWith("A/big7") ||
                                fileName.endsWith("B/big8")) {
                            hasAnError = true;
                            reply.insert(QStringLiteral("error"), true);
                            reply.insert(QStringLiteral("etag"), {});
                            return reply;
                        } else {
                            reply.insert(QStringLiteral("error"), false);
                            reply.insert(QStringLiteral("etag"), {});
                        }
                        return reply;
                    });
                    if (jsonReplyObject.size()) {
                        auto jsonReply = QJsonDocument{};
                        jsonReply.setObject(jsonReplyObject);
                        if (hasAnError) {
                            return new FakeJsonErrorReply{op, request, this, 200, jsonReply};
                        } else {
                            return new FakeJsonReply{op, request, this, 200, jsonReply};
                        }
                    }
                    return  nullptr;
                }
            } else if (op == QNetworkAccessManager::PutOperation) {
                ++nPUT;
                const auto fileName = getFilePathFromUrl(request.url());
                if (fileName.endsWith("A/big2") ||
                        fileName.endsWith("A/big3") ||
                        fileName.endsWith("A/big4") ||
                        fileName.endsWith("A/big5") ||
                        fileName.endsWith("A/big7") ||
                        fileName.endsWith("B/big8")) {
                    return new FakeErrorReply(op, request, this, 412);
                }
                return  nullptr;
            }
            return  nullptr;
        });

        fakeFolder.localModifier().insert("A/big", 1);
        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(nPUT, 0);
        QCOMPARE(nPOST, 1);
        nPUT = 0;
        nPOST = 0;

        fakeFolder.localModifier().insert("A/big1", 1); // ok
        fakeFolder.localModifier().insert("A/big2", 1); // ko
        fakeFolder.localModifier().insert("A/big3", 1); // ko
        fakeFolder.localModifier().insert("A/big4", 1); // ko
        fakeFolder.localModifier().insert("A/big5", 1); // ko
        fakeFolder.localModifier().insert("A/big6", 1); // ok
        fakeFolder.localModifier().insert("A/big7", 1); // ko
        fakeFolder.localModifier().insert("A/big8", 1); // ok
        fakeFolder.localModifier().insert("B/big8", 1); // ko

        QVERIFY(!fakeFolder.syncOnce());
        QCOMPARE(nPUT, 0);
        QCOMPARE(nPOST, 1);
        nPUT = 0;
        nPOST = 0;

        QVERIFY(!fakeFolder.syncOnce());
        QCOMPARE(nPUT, 6);
        QCOMPARE(nPOST, 0);
    }

    /**
     * Checks whether subsequent large uploads are skipped after a 507 error
     */
    void testNetworkErrorsWithBulkUpload()
    {
        QSKIP("bulk upload is disabled");

        FakeFolder fakeFolder{ FileInfo::A12_B12_C12_S12() };
        fakeFolder.syncEngine().account()->setCapabilities({ { "dav", QVariantMap{ {"bulkupload", "1.0"} } } });

        // Disable parallel uploads
        SyncOptions syncOptions;
        syncOptions._parallelNetworkJobs = 0;
        fakeFolder.syncEngine().setSyncOptions(syncOptions);

        int nPUT = 0;
        int nPOST = 0;
        fakeFolder.setServerOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            auto contentType = request.header(QNetworkRequest::ContentTypeHeader).toString();
            if (op == QNetworkAccessManager::PostOperation) {
                ++nPOST;
                if (contentType.startsWith(QStringLiteral("multipart/related; boundary="))) {
                    return new FakeErrorReply(op, request, this, 400);
                }
                return  nullptr;
            } else if (op == QNetworkAccessManager::PutOperation) {
                ++nPUT;
            }
            return  nullptr;
        });

        fakeFolder.localModifier().insert("A/big1", 1);
        fakeFolder.localModifier().insert("A/big2", 1);
        fakeFolder.localModifier().insert("A/big3", 1);
        fakeFolder.localModifier().insert("A/big4", 1);
        fakeFolder.localModifier().insert("A/big5", 1);
        fakeFolder.localModifier().insert("A/big6", 1);
        fakeFolder.localModifier().insert("A/big7", 1);
        fakeFolder.localModifier().insert("A/big8", 1);
        fakeFolder.localModifier().insert("B/big8", 1);

        QVERIFY(!fakeFolder.syncOnce());
        QCOMPARE(nPUT, 0);
        QCOMPARE(nPOST, 1);
        nPUT = 0;
        nPOST = 0;

        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(nPUT, 9);
        QCOMPARE(nPOST, 0);
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());
    }

    void testNetworkErrorsWithSmallerBatchSizes()
    {
        QSKIP("bulk upload is disabled");

        FakeFolder fakeFolder{ FileInfo::A12_B12_C12_S12() };
        fakeFolder.syncEngine().account()->setCapabilities({ { "dav", QVariantMap{ {"bulkupload", "1.0"} } } });

        int nPUT = 0;
        int nPOST = 0;
        fakeFolder.setServerOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *outgoingData) -> QNetworkReply * {
            auto contentType = request.header(QNetworkRequest::ContentTypeHeader).toString();
            if (op == QNetworkAccessManager::PostOperation) {
                ++nPOST;
                if (contentType.startsWith(QStringLiteral("multipart/related; boundary="))) {
                    auto jsonReplyObject = fakeFolder.forEachReplyPart(outgoingData, contentType, [] (const QMap<QString, QByteArray> &allHeaders) -> QJsonObject {
                        auto reply = QJsonObject{};
                        const auto fileName = allHeaders[QStringLiteral("X-File-Path")];
                        if(fileName.endsWith("B/small30") ||
                            fileName.endsWith("B/small60") ||
                            fileName.endsWith("B/big30") ||
                            fileName.endsWith("B/big60")) {
                            reply.insert(QStringLiteral("error"), true);
                            reply.insert(QStringLiteral("etag"), {});
                            return reply;
                        } else {
                            reply.insert(QStringLiteral("error"), false);
                            reply.insert(QStringLiteral("etag"), {});
                        }
                        return reply;
                    });
                    if (jsonReplyObject.size()) {
                        auto jsonReply = QJsonDocument{};
                        jsonReply.setObject(jsonReplyObject);
                        return new FakeJsonErrorReply{op, request, this, 200, jsonReply};
                    }
                    return  nullptr;
                }
            } else if (op == QNetworkAccessManager::PutOperation) {
                ++nPUT;
                const auto fileName = getFilePathFromUrl(request.url());
                if (fileName.endsWith("B/small30") ||
                    fileName.endsWith("B/small60") ||
                    fileName.endsWith("B/big30") ||
                    fileName.endsWith("B/big60")) {
                    return new FakeErrorReply(op, request, this, 504);
                }
                return  nullptr;
            }
            return  nullptr;
        });

        const auto smallSize = 0.5 * 1000 * 1000;
        const auto bigSize = 10 * 1000 * 1000;

        for(auto i = 0 ; i < 120; ++i) {
            fakeFolder.localModifier().insert(QString("A/small%1").arg(i), smallSize);
        }

        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(nPUT, 0);
        QCOMPARE(nPOST, 1);
        nPUT = 0;
        nPOST = 0;

        for(auto i = 0 ; i < 120; ++i) {
            fakeFolder.localModifier().insert(QString("B/small%1").arg(i), smallSize);
            fakeFolder.localModifier().insert(QString("B/big%1").arg(i), bigSize);
        }

        QVERIFY(!fakeFolder.syncOnce());
        QCOMPARE(nPUT, 120);
        QCOMPARE(nPOST, 1);
        nPUT = 0;
        nPOST = 0;

        QVERIFY(!fakeFolder.syncOnce());
        QCOMPARE(nPUT, 0);
        QCOMPARE(nPOST, 0);
    }

    void testRemoteMoveReportsMetadataFailureWhenLocalTargetDisappears()
    {
        const auto sourcePath = u"A/a1"_s;
        const auto destinationPath = u"A/renamed"_s;
        const auto secondLocalPath = u"A/renamed-again"_s;
        int moveRequests = 0;
        FakeFolder folder{FileInfo::A12_B12_C12_S12()};

        SyncJournalFileRecord originalRecord;
        QVERIFY(folder.syncJournal().getFileRecord(sourcePath, &originalRecord));
        QVERIFY(originalRecord.isValid());
        folder.syncJournal().close();
        {
            SqlDatabase database;
            QVERIFY(database.openOrCreateReadWrite(folder.syncJournal().databaseFilePath()));
            SqlQuery rejectDestinationWrite(
                "CREATE TRIGGER reject_move_destination BEFORE INSERT ON metadata "
                "WHEN CAST(NEW.path AS TEXT) = 'A/renamed' "
                "BEGIN SELECT RAISE(ABORT, 'fixture rejects MOVE destination metadata'); END",
                database);
            QVERIFY2(rejectDestinationWrite.exec(), qPrintable(rejectDestinationWrite.error()));
        }

        folder.localModifier().rename(sourcePath, destinationPath);
        folder.setServerOverride([&](QNetworkAccessManager::Operation operation, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (operation == QNetworkAccessManager::CustomOperation
                && request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray() == QByteArrayLiteral("MOVE")
                && getFilePathFromUrl(request.url()) == sourcePath) {
                ++moveRequests;
                // The user moved the local file again while the original MOVE was in flight.
                folder.localModifier().rename(destinationPath, secondLocalPath);
            }
            return nullptr;
        });

        ItemCompletedSpy completed(folder);
        QVERIFY(!folder.syncOnce());
        QCOMPARE(moveRequests, 1);
        QVERIFY(folder.remoteModifier().find(destinationPath));
        QVERIFY(!folder.remoteModifier().find(sourcePath));
        QVERIFY(folder.currentLocalState().find(secondLocalPath));
        QVERIFY(!folder.currentLocalState().find(destinationPath));

        const auto item = completed.findItem(destinationPath);
        QVERIFY(item);
        QCOMPARE(item->_instruction, CSYNC_INSTRUCTION_RENAME);
        QCOMPARE(item->_status, SyncFileItem::FatalError);
        QVERIFY(item->_errorString.contains(u"fixture rejects MOVE destination metadata"_s));

        SyncJournalFileRecord record;
        QVERIFY(folder.syncJournal().getFileRecord(sourcePath, &record));
        QVERIFY(record.isValid());
        QCOMPARE(record._fileId, originalRecord._fileId);
        QVERIFY(folder.syncJournal().getFileRecord(destinationPath, &record));
        QVERIFY(!record.isValid());
    }

    void testRemoteRenameAfterLocalFileMovedAgain_data()
    {
        QTest::addColumn<bool>("moveAfterDiscovery");
        QTest::addColumn<bool>("moveToTarget");
        QTest::newRow("normal rename") << false << false;
        QTest::newRow("local file moved after discovery") << true << false;
        QTest::newRow("local file moved to target after discovery") << true << true;
    }

    void testRemoteRenameAfterLocalFileMovedAgain()
    {
        QFETCH(bool, moveAfterDiscovery);
        QFETCH(bool, moveToTarget);
        FakeFolder folder{FileInfo::A12_B12_C12_S12()};
        const auto source = u"A/a1"_s;
        const auto target = u"A/renamed"_s;
        const auto lateLocal = u"A/late-local"_s;
        const auto lateDestination = moveToTarget ? target : lateLocal;
        const auto localSource = folder.localPath() + source;
        QFile localFile(localSource);
        QVERIFY(localFile.open(QIODevice::ReadOnly));
        const auto bytes = localFile.readAll();
        QVERIFY(!bytes.isEmpty());
        localFile.close();

        SyncJournalFileRecord before;
        QVERIFY(folder.syncJournal().getFileRecord(source, &before));
        QVERIFY(before.isValid());

        auto &remote = folder.remoteModifier();
        remote.rename(source, target);
        const auto *remoteFile = remote.find(target);
        QVERIFY(remoteFile);
        const auto remoteSize = remoteFile->size;
        const auto remoteContent = remoteFile->contentChar;
        const auto remoteId = remoteFile->fileId;

        int remoteMutations = 0;
        folder.setServerOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            const auto verb = request.attribute(QNetworkRequest::CustomVerbAttribute).toString();
            if (op == QNetworkAccessManager::PutOperation || op == QNetworkAccessManager::DeleteOperation
                || verb == u"MOVE"_s || verb == u"PUT"_s || verb == u"DELETE"_s || verb == u"MKCOL"_s) {
                ++remoteMutations;
            }
            return nullptr;
        });

        int renamePlans = 0;
        connect(&folder.syncEngine(), &SyncEngine::aboutToPropagate, this, [&](const SyncFileItemVector &items) {
            for (const auto &item : items) {
                // Discovery can retain the canceled removal alongside the actual rename.
                if (item->_file != source || item->_instruction == CSYNC_INSTRUCTION_NONE) {
                    continue;
                }
                QCOMPARE(item->destination(), target);
                QCOMPARE(item->_instruction, CSYNC_INSTRUCTION_RENAME);
                QCOMPARE(item->_direction, SyncFileItem::Down);
                ++renamePlans;
                QVERIFY(QFileInfo::exists(localSource));
                QVERIFY(!QFileInfo::exists(folder.localPath() + target));
                if (moveAfterDiscovery) {
                    QVERIFY(!QFileInfo::exists(folder.localPath() + lateDestination));
                    QVERIFY(QFile::rename(localSource, folder.localPath() + lateDestination));
                }
            }
        });

        int completions = 0;
        ErrorCategory category = ErrorCategory::NoError;
        SyncFileItemPtr result;
        connect(&folder.syncEngine(), &SyncEngine::itemCompleted, this, [&](const SyncFileItemPtr &item, ErrorCategory errorCategory) {
            if (item->destination() == target) {
                ++completions;
                result = item;
                category = errorCategory;
            }
        });

        QCOMPARE(folder.syncOnce(), !moveAfterDiscovery);
        QCOMPARE(renamePlans, 1);
        QCOMPARE(completions, 1);
        QVERIFY(result);
        QCOMPARE(result->_instruction, CSYNC_INSTRUCTION_RENAME);
        QCOMPARE(result->_status, moveAfterDiscovery ? SyncFileItem::SoftError : SyncFileItem::Success);
        if (moveAfterDiscovery) {
            QCOMPARE(result->_errorString, QStringLiteral("File has changed since discovery"));
            QCOMPARE(category, ErrorCategory::GenericError);
            QCOMPARE(folder.syncEngine().isAnotherSyncNeeded(), ImmediateFollowUp);
        }

        SyncJournalFileRecord record;
        QVERIFY(folder.syncJournal().getFileRecord(source, &record));
        QCOMPARE(record.isValid(), moveAfterDiscovery);
        if (moveAfterDiscovery) {
            QCOMPARE(record._fileId, before._fileId);
            QCOMPARE(record._fileSize, before._fileSize);
            QCOMPARE(record._etag, before._etag);
        }
        QVERIFY(folder.syncJournal().getFileRecord(target, &record));
        QCOMPARE(record.isValid(), !moveAfterDiscovery);
        if (!moveAfterDiscovery) {
            QCOMPARE(record._fileId, before._fileId);
        }
        QVERIFY(folder.syncJournal().getFileRecord(lateLocal, &record));
        QVERIFY(!record.isValid());
        QVERIFY(!QFileInfo::exists(localSource));
        QCOMPARE(QFileInfo::exists(folder.localPath() + target), !moveAfterDiscovery || moveToTarget);
        QCOMPARE(QFileInfo::exists(folder.localPath() + lateLocal), moveAfterDiscovery && !moveToTarget);
        QFile preserved(folder.localPath() + (moveAfterDiscovery ? lateDestination : target));
        QVERIFY(preserved.open(QIODevice::ReadOnly));
        QCOMPARE(preserved.readAll(), bytes);

        QCOMPARE(remoteMutations, 0);
        QVERIFY(!remote.find(source));
        QVERIFY(!remote.find(lateLocal));
        remoteFile = remote.find(target);
        QVERIFY(remoteFile);
        QCOMPARE(remoteFile->size, remoteSize);
        QCOMPARE(remoteFile->contentChar, remoteContent);
        QCOMPARE(remoteFile->fileId, remoteId);
    }

    void testRemoteMoveFailedInsufficientStorageLocalMoveRolledBack()
    {
        FakeFolder fakeFolder{FileInfo{}};

        // create a big shared folder with some files
        fakeFolder.remoteModifier().mkdir("big_shared_folder");
        fakeFolder.remoteModifier().mkdir("big_shared_folder/shared_files");
        fakeFolder.remoteModifier().insert("big_shared_folder/shared_files/big_shared_file_A.data", 1000);
        fakeFolder.remoteModifier().insert("big_shared_folder/shared_files/big_shared_file_B.data", 1000);

        // make sure big shared folder is synced
        QVERIFY(fakeFolder.syncOnce());
        QVERIFY(fakeFolder.currentLocalState().find("big_shared_folder/shared_files/big_shared_file_A.data"));
        QVERIFY(fakeFolder.currentLocalState().find("big_shared_folder/shared_files/big_shared_file_B.data"));
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());

        // try to move from a big shared folder to your own folder
        fakeFolder.localModifier().mkdir("own_folder");
        fakeFolder.localModifier().rename(
            "big_shared_folder/shared_files/big_shared_file_A.data", "own_folder/big_shared_file_A.data");
        fakeFolder.localModifier().rename(
            "big_shared_folder/shared_files/big_shared_file_B.data", "own_folder/big_shared_file_B.data");

        // emulate server MOVE 507 error
        QObject parent;
        fakeFolder.setServerOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request,
                                         QIODevice *outgoingData) -> QNetworkReply * {
            Q_UNUSED(outgoingData)

            if (op == QNetworkAccessManager::CustomOperation
                && request.attribute(QNetworkRequest::CustomVerbAttribute).toString() == QStringLiteral("MOVE")) {
                return new FakeErrorReply(op, request, &parent, 507);
            }
            return nullptr;
        });

        // make sure the first sync fails and files get restored to original folder
        QVERIFY(!fakeFolder.syncOnce());

        QVERIFY(fakeFolder.syncOnce());

        QVERIFY(fakeFolder.currentLocalState().find("big_shared_folder/shared_files/big_shared_file_A.data"));
        QVERIFY(fakeFolder.currentLocalState().find("big_shared_folder/shared_files/big_shared_file_B.data"));
        QVERIFY(!fakeFolder.currentLocalState().find("own_folder/big_shared_file_A.data"));
        QVERIFY(!fakeFolder.currentLocalState().find("own_folder/big_shared_file_B.data"));

        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());
    }

    void testRemoteMoveFailedForbiddenLocalMoveRolledBack()
    {
        FakeFolder fakeFolder{FileInfo{}};

        // create a big shared folder with some files
        fakeFolder.remoteModifier().mkdir("big_shared_folder");
        fakeFolder.remoteModifier().mkdir("big_shared_folder/shared_files");
        fakeFolder.remoteModifier().insert("big_shared_folder/shared_files/big_shared_file_A.data", 1000);
        fakeFolder.remoteModifier().insert("big_shared_folder/shared_files/big_shared_file_B.data", 1000);

        // make sure big shared folder is synced
        QVERIFY(fakeFolder.syncOnce());
        QVERIFY(fakeFolder.currentLocalState().find("big_shared_folder/shared_files/big_shared_file_A.data"));
        QVERIFY(fakeFolder.currentLocalState().find("big_shared_folder/shared_files/big_shared_file_B.data"));
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());

        // try to move from a big shared folder to your own folder
        fakeFolder.localModifier().mkdir("own_folder");
        fakeFolder.localModifier().rename(
            "big_shared_folder/shared_files/big_shared_file_A.data", "own_folder/big_shared_file_A.data");
        fakeFolder.localModifier().rename(
            "big_shared_folder/shared_files/big_shared_file_B.data", "own_folder/big_shared_file_B.data");

        // emulate server MOVE 507 error
        QObject parent;
        fakeFolder.setServerOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request,
                                         QIODevice *outgoingData) -> QNetworkReply * {
            Q_UNUSED(outgoingData)

            auto attributeCustomVerb = request.attribute(QNetworkRequest::CustomVerbAttribute).toString();

            if (op == QNetworkAccessManager::CustomOperation
                && request.attribute(QNetworkRequest::CustomVerbAttribute).toString() == QStringLiteral("MOVE")) {
                return new FakeErrorReply(op, request, &parent, 403);
            }
            return nullptr;
        });

        // make sure the first sync fails and files get restored to original folder
        QVERIFY(!fakeFolder.syncOnce());

        QVERIFY(fakeFolder.syncOnce());

        QVERIFY(fakeFolder.currentLocalState().find("big_shared_folder/shared_files/big_shared_file_A.data"));
        QVERIFY(fakeFolder.currentLocalState().find("big_shared_folder/shared_files/big_shared_file_B.data"));
        QVERIFY(!fakeFolder.currentLocalState().find("own_folder/big_shared_file_A.data"));
        QVERIFY(!fakeFolder.currentLocalState().find("own_folder/big_shared_file_B.data"));

        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());
    }

    void testFolderWithFilesInError()
    {
        FakeFolder fakeFolder{FileInfo{}};

        fakeFolder.setServerOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *outgoingData) -> QNetworkReply * {
            Q_UNUSED(outgoingData)

            if (op == QNetworkAccessManager::GetOperation) {
                const auto fileName = getFilePathFromUrl(request.url());
                if (fileName == QStringLiteral("aaa/subfolder/foo")) {
                    return new FakeErrorReply(op, request, &fakeFolder.syncEngine(), 403);
                }
            }
            return nullptr;
        });

        fakeFolder.remoteModifier().mkdir(QStringLiteral("aaa"));
        fakeFolder.remoteModifier().mkdir(QStringLiteral("aaa/subfolder"));
        fakeFolder.remoteModifier().insert(QStringLiteral("aaa/subfolder/bar"));

        QVERIFY(fakeFolder.syncOnce());

        fakeFolder.remoteModifier().insert(QStringLiteral("aaa/subfolder/foo"));
        QVERIFY(!fakeFolder.syncOnce());

        QVERIFY(!fakeFolder.syncOnce());
    }

    void testInvalidMtimeRecoveryAtStart()
    {
        constexpr auto INVALID_MTIME = 0;
        constexpr auto CURRENT_MTIME = 1646057277;

        FakeFolder fakeFolder{FileInfo{}};
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());

        const QString fooFileRootFolder("foo");
        const QString barFileRootFolder("bar");
        const QString fooFileSubFolder("subfolder/foo");
        const QString barFileSubFolder("subfolder/bar");
        const QString fooFileAaaSubFolder("aaa/subfolder/foo");
        const QString barFileAaaSubFolder("aaa/subfolder/bar");

        fakeFolder.remoteModifier().insert(fooFileRootFolder);
        fakeFolder.remoteModifier().insert(barFileRootFolder);
        fakeFolder.remoteModifier().mkdir(QStringLiteral("subfolder"));
        fakeFolder.remoteModifier().insert(fooFileSubFolder);
        fakeFolder.remoteModifier().insert(barFileSubFolder);
        fakeFolder.remoteModifier().mkdir(QStringLiteral("aaa"));
        fakeFolder.remoteModifier().mkdir(QStringLiteral("aaa/subfolder"));
        fakeFolder.remoteModifier().insert(fooFileAaaSubFolder);
        fakeFolder.remoteModifier().setModTime(fooFileAaaSubFolder, QDateTime::fromSecsSinceEpoch(INVALID_MTIME));
        fakeFolder.remoteModifier().insert(barFileAaaSubFolder);
        fakeFolder.remoteModifier().setModTime(barFileAaaSubFolder, QDateTime::fromSecsSinceEpoch(INVALID_MTIME));

        QVERIFY(!fakeFolder.syncOnce());

        QVERIFY(!fakeFolder.syncOnce());

        fakeFolder.remoteModifier().setModTimeKeepEtag(fooFileAaaSubFolder, QDateTime::fromSecsSinceEpoch(CURRENT_MTIME));
        fakeFolder.remoteModifier().setModTimeKeepEtag(barFileAaaSubFolder, QDateTime::fromSecsSinceEpoch(CURRENT_MTIME));

        QVERIFY(fakeFolder.syncOnce());

        QVERIFY(fakeFolder.syncOnce());

        auto expectedState = fakeFolder.currentLocalState();
        QCOMPARE(fakeFolder.currentRemoteState(), expectedState);
    }

    void testInvalidMtimeRecovery()
    {
        constexpr auto INVALID_MTIME = 0;
        constexpr auto CURRENT_MTIME = 1646057277;

        FakeFolder fakeFolder{FileInfo{}};
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());

        const QString fooFileRootFolder("foo");
        const QString barFileRootFolder("bar");
        const QString fooFileSubFolder("subfolder/foo");
        const QString barFileSubFolder("subfolder/bar");
        const QString fooFileAaaSubFolder("aaa/subfolder/foo");
        const QString barFileAaaSubFolder("aaa/subfolder/bar");

        fakeFolder.remoteModifier().insert(fooFileRootFolder);
        fakeFolder.remoteModifier().insert(barFileRootFolder);
        fakeFolder.remoteModifier().mkdir(QStringLiteral("subfolder"));
        fakeFolder.remoteModifier().insert(fooFileSubFolder);
        fakeFolder.remoteModifier().insert(barFileSubFolder);
        fakeFolder.remoteModifier().mkdir(QStringLiteral("aaa"));
        fakeFolder.remoteModifier().mkdir(QStringLiteral("aaa/subfolder"));
        fakeFolder.remoteModifier().insert(fooFileAaaSubFolder);
        fakeFolder.remoteModifier().insert(barFileAaaSubFolder);

        QVERIFY(fakeFolder.syncOnce());

        fakeFolder.remoteModifier().setModTime(fooFileAaaSubFolder, QDateTime::fromSecsSinceEpoch(INVALID_MTIME));
        fakeFolder.remoteModifier().setModTime(barFileAaaSubFolder, QDateTime::fromSecsSinceEpoch(INVALID_MTIME));

        QVERIFY(!fakeFolder.syncOnce());

        QVERIFY(!fakeFolder.syncOnce());

        fakeFolder.remoteModifier().setModTimeKeepEtag(fooFileAaaSubFolder, QDateTime::fromSecsSinceEpoch(CURRENT_MTIME));
        fakeFolder.remoteModifier().setModTimeKeepEtag(barFileAaaSubFolder, QDateTime::fromSecsSinceEpoch(CURRENT_MTIME));

        QVERIFY(fakeFolder.syncOnce());

        QVERIFY(fakeFolder.syncOnce());

        auto expectedState = fakeFolder.currentLocalState();
        QCOMPARE(fakeFolder.currentRemoteState(), expectedState);
    }

    void testLocalInvalidMtimeCorrection()
    {
        const auto INVALID_MTIME = QDateTime::fromSecsSinceEpoch(0);
        const auto RECENT_MTIME = QDateTime::fromSecsSinceEpoch(1743004783); // 2025-03-26T16:59:43+0100

        FakeFolder fakeFolder{FileInfo{}};
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());

        fakeFolder.localModifier().insert(QStringLiteral("invalid"));
        fakeFolder.localModifier().setModTime("invalid", INVALID_MTIME);
        fakeFolder.localModifier().insert(QStringLiteral("recent"));
        fakeFolder.localModifier().setModTime("recent", RECENT_MTIME);

        QVERIFY(fakeFolder.syncOnce());

        // "invalid" file had a mtime of 0, so it's been updated to the current time during testing
        const auto currentMtime = fakeFolder.currentLocalState().find("invalid")->lastModified;
        QCOMPARE_GT(currentMtime, RECENT_MTIME);
        QCOMPARE_GT(fakeFolder.currentRemoteState().find("invalid")->lastModified, RECENT_MTIME);

        // "recent" file had a mtime of RECENT_MTIME, so it shouldn't have been changed
        QCOMPARE(fakeFolder.currentLocalState().find("recent")->lastModified, RECENT_MTIME);
        QCOMPARE(fakeFolder.currentRemoteState().find("recent")->lastModified, RECENT_MTIME);

        QVERIFY(fakeFolder.syncOnce());

        // verify that the mtime of "invalid" hasn't changed since the last sync that fixed it
        QCOMPARE(fakeFolder.currentLocalState().find("invalid")->lastModified, currentMtime);

        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());
    }

    void testLocalInvalidMtimeCorrectionBulkUpload()
    {
        QSKIP("bulk upload is disabled");

        const auto INVALID_MTIME = QDateTime::fromSecsSinceEpoch(0);
        const auto RECENT_MTIME = QDateTime::fromSecsSinceEpoch(1743004783); // 2025-03-26T16:59:43+0100

        FakeFolder fakeFolder{FileInfo{}};
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());
        fakeFolder.syncEngine().account()->setCapabilities({ { "dav", QVariantMap{ {"bulkupload", "1.0"} } } });

        fakeFolder.localModifier().insert(QStringLiteral("invalid"));
        fakeFolder.localModifier().setModTime("invalid", INVALID_MTIME);
        fakeFolder.localModifier().insert(QStringLiteral("recent"));
        fakeFolder.localModifier().setModTime("recent", RECENT_MTIME);

        QVERIFY(fakeFolder.syncOnce()); // this will use the BulkPropagatorJob

        // "invalid" file had a mtime of 0, so it's been updated to the current time during testing
        const auto currentMtime = fakeFolder.currentLocalState().find("invalid")->lastModified;
        QCOMPARE_GT(currentMtime, RECENT_MTIME);
        QCOMPARE_GT(fakeFolder.currentRemoteState().find("invalid")->lastModified, RECENT_MTIME);

        // "recent" file had a mtime of RECENT_MTIME, so it shouldn't have been changed
        QCOMPARE(fakeFolder.currentLocalState().find("recent")->lastModified, RECENT_MTIME);
        QCOMPARE(fakeFolder.currentRemoteState().find("recent")->lastModified, RECENT_MTIME);

        QVERIFY(fakeFolder.syncOnce()); // this will not propagate anything

        // verify that the mtime of "invalid" hasn't changed since the last sync that fixed it
        QCOMPARE(fakeFolder.currentLocalState().find("invalid")->lastModified, currentMtime);

        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());
    }

    void testServerUpdatingMTimeShouldNotCreateConflicts()
    {
        constexpr auto testFile = "test.txt";
        constexpr auto CURRENT_MTIME = 1646057277;

        FakeFolder fakeFolder{ FileInfo{} };

        fakeFolder.remoteModifier().insert(testFile);
        fakeFolder.remoteModifier().setModTimeKeepEtag(testFile, QDateTime::fromSecsSinceEpoch(CURRENT_MTIME - 2));

        fakeFolder.syncEngine().setLocalDiscoveryOptions(OCC::LocalDiscoveryStyle::DatabaseAndFilesystem);
        QVERIFY(fakeFolder.syncOnce());
        auto localState = fakeFolder.currentLocalState();
        QCOMPARE(localState, fakeFolder.currentRemoteState());
        QCOMPARE(printDbData(fakeFolder.dbState()), printDbData(fakeFolder.currentRemoteState()));
        const auto fileFirstSync = localState.find(testFile);

        QVERIFY(fileFirstSync);
        QCOMPARE(fileFirstSync->lastModified.toSecsSinceEpoch(), CURRENT_MTIME - 2);

        fakeFolder.remoteModifier().setModTimeKeepEtag(testFile, QDateTime::fromSecsSinceEpoch(CURRENT_MTIME - 1));

        fakeFolder.syncEngine().setLocalDiscoveryOptions(OCC::LocalDiscoveryStyle::FilesystemOnly);
        QVERIFY(fakeFolder.syncOnce());
        localState = fakeFolder.currentLocalState();
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());
        QCOMPARE(printDbData(fakeFolder.dbState()), printDbData(fakeFolder.currentRemoteState()));
        const auto fileSecondSync = localState.find(testFile);
        QVERIFY(fileSecondSync);
        QCOMPARE(fileSecondSync->lastModified.toSecsSinceEpoch(), CURRENT_MTIME - 1);

        fakeFolder.remoteModifier().setModTime(testFile, QDateTime::fromSecsSinceEpoch(CURRENT_MTIME));

        fakeFolder.syncEngine().setLocalDiscoveryOptions(OCC::LocalDiscoveryStyle::FilesystemOnly);
        QVERIFY(fakeFolder.syncOnce());
        localState = fakeFolder.currentLocalState();
        QCOMPARE(localState, fakeFolder.currentRemoteState());
        QCOMPARE(printDbData(fakeFolder.dbState()), printDbData(fakeFolder.currentRemoteState()));
        const auto fileThirdSync = localState.find(testFile);
        QVERIFY(fileThirdSync);
        QCOMPARE(fileThirdSync->lastModified.toSecsSinceEpoch(), CURRENT_MTIME);
    }

    void testRemoteMtimeMetadataWriteFailureIsReported()
    {
        FakeFolder folder{FileInfo{}};
        const auto path = u"A/report.txt"_s;
        const QByteArray originalBytes(64, 'A');
        folder.remoteModifier().mkdir(u"A"_s);
        folder.remoteModifier().insert(path, originalBytes.size(), 'A');
        QVERIFY(folder.syncOnce());

        const auto localPath = folder.localPath() + path;
        const auto readLocalFile = [&localPath]() {
            QFile file(localPath);
            return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
        };
        QCOMPARE(readLocalFile(), originalBytes);
        SyncJournalFileRecord original;
        QVERIFY(folder.syncJournal().getFileRecord(path, &original));
        QVERIFY(original.isValid());
        QVERIFY(original._modtime > 120);
        QVERIFY(!original._etag.isEmpty());

        const auto originalDirectoryEtag = folder.remoteModifier().find(u"A"_s)->etag;
        const auto newMtime = original._modtime - 120;
        folder.remoteModifier().setModTime(path, Utility::qDateTimeFromTime_t(newMtime));
        // Keep only the child ETag unchanged so discovery lists the parent and sees the new mtime.
        folder.remoteModifier().find(path)->etag = original._etag;
        QVERIFY(folder.remoteModifier().find(u"A"_s)->etag != originalDirectoryEtag);

        folder.syncJournal().close();
        {
            SqlDatabase database;
            QVERIFY(database.openOrCreateReadWrite(folder.syncJournal().databaseFilePath()));
            SqlQuery rejectMetadata(
                "CREATE TRIGGER reject_report_metadata BEFORE INSERT ON metadata "
                "WHEN CAST(NEW.path AS TEXT) = 'A/report.txt' "
                "BEGIN SELECT RAISE(ABORT, 'fixture rejects report metadata'); END",
                database);
            QVERIFY2(rejectMetadata.exec(), qPrintable(rejectMetadata.error()));
        }

        int targetTransfers = 0;
        folder.setServerOverride([&](QNetworkAccessManager::Operation operation, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if ((operation == QNetworkAccessManager::GetOperation || operation == QNetworkAccessManager::PutOperation)
                && getFilePathFromUrl(request.url()) == path) {
                ++targetTransfers;
            }
            return nullptr;
        });

        int metadataDiscoveries = 0;
        const auto &engine = folder.syncEngine();
        connect(&engine, &SyncEngine::itemDiscovered, this, [&](const SyncFileItemPtr &item) {
            if (item->destination() == path && item->_instruction == CSYNC_INSTRUCTION_UPDATE_METADATA && item->_direction == SyncFileItem::Down) {
                ++metadataDiscoveries;
            }
        });
        bool targetQueuedForPropagation = false;
        connect(&engine, &SyncEngine::aboutToPropagate, this, [&](const SyncFileItemVector &items) {
            targetQueuedForPropagation = std::any_of(items.cbegin(), items.cend(), [&path](const SyncFileItemPtr &item) {
                return item->destination() == path;
            });
        });
        int itemCompletions = 0;
        ErrorCategory completionCategory = ErrorCategory::NoError;
        SyncFileItemPtr completedItem;
        connect(&engine, &SyncEngine::itemCompleted, this, [&](const SyncFileItemPtr &item, ErrorCategory category) {
            if (item->destination() == path) {
                ++itemCompletions;
                completionCategory = category;
                completedItem = item;
            }
        });

        QSignalSpy finished(&engine, &SyncEngine::finished);
        QVERIFY(!folder.syncOnce());
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.first().first().toBool(), false);
        QCOMPARE(metadataDiscoveries, 1);
        QVERIFY(!targetQueuedForPropagation);
        QCOMPARE(targetTransfers, 0);
        QCOMPARE(itemCompletions, 1);
        QVERIFY(completedItem);
        QCOMPARE(completedItem->_direction, SyncFileItem::Down);
        QCOMPARE(completedItem->_instruction, CSYNC_INSTRUCTION_ERROR);
        QCOMPARE(completedItem->_status, SyncFileItem::NormalError);
        QCOMPARE(completionCategory, ErrorCategory::GenericError);
        QCOMPARE(completedItem->_errorString, u"Could not set file record to local DB: A/report.txt"_s);

        QCOMPARE(FileSystem::getModTime(localPath), newMtime);
        QCOMPARE(readLocalFile(), originalBytes);
        SyncJournalFileRecord retained;
        QVERIFY(folder.syncJournal().getFileRecord(path, &retained));
        QVERIFY(retained.isValid());
        QCOMPARE(retained._modtime, original._modtime);
        QCOMPARE(retained._etag, original._etag);
        QCOMPARE(retained._fileSize, original._fileSize);
    }

    void testFolderRemovalWithCaseClash_data()
    {
        QTest::addColumn<bool>("moveToTrashEnabled");
        QTest::newRow("move to trash") << true;
        QTest::newRow("delete") << false;
    }

    void testFolderRemovalWithCaseClash()
    {
        QFETCH(bool, moveToTrashEnabled);

        FakeFolder fakeFolder{FileInfo{}};

        auto syncOptions = fakeFolder.syncEngine().syncOptions();
        syncOptions._moveFilesToTrash = moveToTrashEnabled;
        fakeFolder.syncEngine().setSyncOptions(syncOptions);

        fakeFolder.remoteModifier().mkdir("A");
        fakeFolder.remoteModifier().mkdir("toDelete");
        fakeFolder.remoteModifier().insert("A/file");

        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());

        fakeFolder.remoteModifier().insert("A/FILE");
        QVERIFY(fakeFolder.syncOnce());

        fakeFolder.remoteModifier().mkdir("a");
        fakeFolder.remoteModifier().remove("toDelete");

        QVERIFY(fakeFolder.syncOnce());
        auto folderA = fakeFolder.currentLocalState().find("toDelete");
        QCOMPARE(folderA, nullptr);
    }

    void testServer_caseClash_createConflict()
    {
        constexpr auto testLowerCaseFile = "test";
        constexpr auto testUpperCaseFile = "TEST";

#if defined Q_OS_LINUX
        constexpr auto shouldHaveCaseClashConflict = false;
#else
        constexpr auto shouldHaveCaseClashConflict = true;
#endif

        FakeFolder fakeFolder{ FileInfo{} };

        fakeFolder.remoteModifier().insert("otherFile.txt");
        fakeFolder.remoteModifier().insert(testLowerCaseFile);
        fakeFolder.remoteModifier().insert(testUpperCaseFile);

        fakeFolder.syncEngine().setLocalDiscoveryOptions(OCC::LocalDiscoveryStyle::DatabaseAndFilesystem);
        QVERIFY(fakeFolder.syncOnce());

        auto conflicts = findCaseClashConflicts(fakeFolder.currentLocalState());
        QCOMPARE(conflicts.size(), shouldHaveCaseClashConflict ? 1 : 0);
        const auto hasConflict = expectConflict(fakeFolder.currentLocalState(), testLowerCaseFile);
        QCOMPARE(hasConflict, shouldHaveCaseClashConflict ? true : false);

        fakeFolder.syncEngine().setLocalDiscoveryOptions(OCC::LocalDiscoveryStyle::DatabaseAndFilesystem);
        QVERIFY(fakeFolder.syncOnce());

        conflicts = findCaseClashConflicts(fakeFolder.currentLocalState());
        QCOMPARE(conflicts.size(), shouldHaveCaseClashConflict ? 1 : 0);
    }

    void testServer_subFolderCaseClash_createConflict()
    {
        constexpr auto testLowerCaseFile = "a/b/test";
        constexpr auto testUpperCaseFile = "a/b/TEST";

#if defined Q_OS_LINUX
        constexpr auto shouldHaveCaseClashConflict = false;
#else
        constexpr auto shouldHaveCaseClashConflict = true;
#endif

        FakeFolder fakeFolder{ FileInfo{} };

        fakeFolder.remoteModifier().mkdir("a");
        fakeFolder.remoteModifier().mkdir("a/b");
        fakeFolder.remoteModifier().insert("a/b/otherFile.txt");
        fakeFolder.remoteModifier().insert(testLowerCaseFile);
        fakeFolder.remoteModifier().insert(testUpperCaseFile);

        fakeFolder.syncEngine().setLocalDiscoveryOptions(OCC::LocalDiscoveryStyle::DatabaseAndFilesystem);
        QVERIFY(fakeFolder.syncOnce());

        auto conflicts = findCaseClashConflicts(*fakeFolder.currentLocalState().find("a/b"));
        QCOMPARE(conflicts.size(), shouldHaveCaseClashConflict ? 1 : 0);
        const auto hasConflict = expectConflict(fakeFolder.currentLocalState(), testLowerCaseFile);
        QCOMPARE(hasConflict, shouldHaveCaseClashConflict ? true : false);

        fakeFolder.syncEngine().setLocalDiscoveryOptions(OCC::LocalDiscoveryStyle::DatabaseAndFilesystem);
        QVERIFY(fakeFolder.syncOnce());

        conflicts = findCaseClashConflicts(*fakeFolder.currentLocalState().find("a/b"));
        QCOMPARE(conflicts.size(), shouldHaveCaseClashConflict ? 1 : 0);
    }

    void testServer_caseClash_createConflictOnMove()
    {
        constexpr auto testLowerCaseFile = "test";
        constexpr auto testUpperCaseFile = "TEST2";
        constexpr auto testUpperCaseFileAfterMove = "TEST";

#if defined Q_OS_LINUX
        constexpr auto shouldHaveCaseClashConflict = false;
#else
        constexpr auto shouldHaveCaseClashConflict = true;
#endif

        FakeFolder fakeFolder{ FileInfo{} };

        fakeFolder.remoteModifier().insert("otherFile.txt");
        fakeFolder.remoteModifier().insert(testLowerCaseFile);
        fakeFolder.remoteModifier().insert(testUpperCaseFile);

        fakeFolder.syncEngine().setLocalDiscoveryOptions(OCC::LocalDiscoveryStyle::DatabaseAndFilesystem);
        QVERIFY(fakeFolder.syncOnce());

        auto conflicts = findCaseClashConflicts(fakeFolder.currentLocalState());
        QCOMPARE(conflicts.size(), 0);
        const auto hasConflict = expectConflict(fakeFolder.currentLocalState(), testLowerCaseFile);
        QCOMPARE(hasConflict, false);

        fakeFolder.remoteModifier().rename(testUpperCaseFile, testUpperCaseFileAfterMove);

        fakeFolder.syncEngine().setLocalDiscoveryOptions(OCC::LocalDiscoveryStyle::DatabaseAndFilesystem);
        QVERIFY(fakeFolder.syncOnce());

        conflicts = findCaseClashConflicts(fakeFolder.currentLocalState());
        QCOMPARE(conflicts.size(), shouldHaveCaseClashConflict ? 1 : 0);
        const auto hasConflictAfterMove = expectConflict(fakeFolder.currentLocalState(), testUpperCaseFileAfterMove);
        QCOMPARE(hasConflictAfterMove, shouldHaveCaseClashConflict ? true : false);

        fakeFolder.syncEngine().setLocalDiscoveryOptions(OCC::LocalDiscoveryStyle::DatabaseAndFilesystem);
        QVERIFY(fakeFolder.syncOnce());

        conflicts = findCaseClashConflicts(fakeFolder.currentLocalState());
        QCOMPARE(conflicts.size(), shouldHaveCaseClashConflict ? 1 : 0);
    }

    void testServer_subFolderCaseClash_createConflictOnMove()
    {
        constexpr auto testLowerCaseFile = "a/b/test";
        constexpr auto testUpperCaseFile = "a/b/TEST2";
        constexpr auto testUpperCaseFileAfterMove = "a/b/TEST";

#if defined Q_OS_LINUX
        constexpr auto shouldHaveCaseClashConflict = false;
#else
        constexpr auto shouldHaveCaseClashConflict = true;
#endif

        FakeFolder fakeFolder{ FileInfo{} };

        fakeFolder.remoteModifier().mkdir("a");
        fakeFolder.remoteModifier().mkdir("a/b");
        fakeFolder.remoteModifier().insert("a/b/otherFile.txt");
        fakeFolder.remoteModifier().insert(testLowerCaseFile);
        fakeFolder.remoteModifier().insert(testUpperCaseFile);

        fakeFolder.syncEngine().setLocalDiscoveryOptions(OCC::LocalDiscoveryStyle::DatabaseAndFilesystem);
        QVERIFY(fakeFolder.syncOnce());

        auto conflicts = findCaseClashConflicts(*fakeFolder.currentLocalState().find("a/b"));
        QCOMPARE(conflicts.size(), 0);
        const auto hasConflict = expectConflict(fakeFolder.currentLocalState(), testLowerCaseFile);
        QCOMPARE(hasConflict, false);

        fakeFolder.remoteModifier().rename(testUpperCaseFile, testUpperCaseFileAfterMove);

        fakeFolder.syncEngine().setLocalDiscoveryOptions(OCC::LocalDiscoveryStyle::DatabaseAndFilesystem);
        QVERIFY(fakeFolder.syncOnce());

        conflicts = findCaseClashConflicts(*fakeFolder.currentLocalState().find("a/b"));
        QCOMPARE(conflicts.size(), shouldHaveCaseClashConflict ? 1 : 0);
        const auto hasConflictAfterMove = expectConflict(fakeFolder.currentLocalState(), testUpperCaseFileAfterMove);
        QCOMPARE(hasConflictAfterMove, shouldHaveCaseClashConflict ? true : false);

        fakeFolder.syncEngine().setLocalDiscoveryOptions(OCC::LocalDiscoveryStyle::DatabaseAndFilesystem);
        QVERIFY(fakeFolder.syncOnce());

        conflicts = findCaseClashConflicts(*fakeFolder.currentLocalState().find("a/b"));
        QCOMPARE(conflicts.size(), shouldHaveCaseClashConflict ? 1 : 0);
    }

    void testServer_caseClash_createConflictAndSolveIt()
    {
        constexpr auto testLowerCaseFile = "test";
        constexpr auto testUpperCaseFile = "TEST";

#if defined Q_OS_LINUX
        constexpr auto shouldHaveCaseClashConflict = false;
#else
        constexpr auto shouldHaveCaseClashConflict = true;
#endif

        FakeFolder fakeFolder{ FileInfo{} };

        fakeFolder.remoteModifier().insert("otherFile.txt");
        fakeFolder.remoteModifier().insert(testLowerCaseFile);
        fakeFolder.remoteModifier().insert(testUpperCaseFile);

        fakeFolder.syncEngine().setLocalDiscoveryOptions(OCC::LocalDiscoveryStyle::DatabaseAndFilesystem);
        QVERIFY(fakeFolder.syncOnce());

        auto conflicts = findCaseClashConflicts(fakeFolder.currentLocalState());
        QCOMPARE(conflicts.size(), shouldHaveCaseClashConflict ? 1 : 0);
        const auto hasConflict = expectConflict(fakeFolder.currentLocalState(), testLowerCaseFile);
        QCOMPARE(hasConflict, shouldHaveCaseClashConflict ? true : false);

        fakeFolder.syncEngine().setLocalDiscoveryOptions(OCC::LocalDiscoveryStyle::DatabaseAndFilesystem);
        QVERIFY(fakeFolder.syncOnce());

        conflicts = findCaseClashConflicts(fakeFolder.currentLocalState());
        QCOMPARE(conflicts.size(), shouldHaveCaseClashConflict ? 1 : 0);

        if (shouldHaveCaseClashConflict) {
            const auto conflictFileName = QString{conflicts.constFirst()};
            qDebug() << conflictFileName;
            CaseClashConflictSolver conflictSolver(fakeFolder.localPath() + testLowerCaseFile,
                                                   fakeFolder.localPath() + conflictFileName,
                                                   QStringLiteral("/"),
                                                   fakeFolder.localPath(),
                                                   fakeFolder.account(),
                                                   &fakeFolder.syncJournal());

            QSignalSpy conflictSolverDone(&conflictSolver, &CaseClashConflictSolver::done);
            QSignalSpy conflictSolverFailed(&conflictSolver, &CaseClashConflictSolver::failed);

            conflictSolver.solveConflict("test2");

            QVERIFY(conflictSolverDone.wait());

            QVERIFY(fakeFolder.syncOnce());

            conflicts = findCaseClashConflicts(fakeFolder.currentLocalState());
            QCOMPARE(conflicts.size(), 0);
        }
    }

    void testServer_subFolderCaseClash_createConflictAndSolveIt()
    {
        constexpr auto testLowerCaseFile = "a/b/test";
        constexpr auto testUpperCaseFile = "a/b/TEST";

#if defined Q_OS_LINUX
        constexpr auto shouldHaveCaseClashConflict = false;
#else
        constexpr auto shouldHaveCaseClashConflict = true;
#endif

        FakeFolder fakeFolder{ FileInfo{} };

        fakeFolder.remoteModifier().mkdir("a");
        fakeFolder.remoteModifier().mkdir("a/b");
        fakeFolder.remoteModifier().insert("a/b/otherFile.txt");
        fakeFolder.remoteModifier().insert(testLowerCaseFile);
        fakeFolder.remoteModifier().insert(testUpperCaseFile);

        fakeFolder.syncEngine().setLocalDiscoveryOptions(OCC::LocalDiscoveryStyle::DatabaseAndFilesystem);
        QVERIFY(fakeFolder.syncOnce());

        auto conflicts = findCaseClashConflicts(*fakeFolder.currentLocalState().find("a/b"));
        QCOMPARE(conflicts.size(), shouldHaveCaseClashConflict ? 1 : 0);
        const auto hasConflict = expectConflict(fakeFolder.currentLocalState(), testLowerCaseFile);
        QCOMPARE(hasConflict, shouldHaveCaseClashConflict ? true : false);

        fakeFolder.syncEngine().setLocalDiscoveryOptions(OCC::LocalDiscoveryStyle::DatabaseAndFilesystem);
        QVERIFY(fakeFolder.syncOnce());

        conflicts = findCaseClashConflicts(*fakeFolder.currentLocalState().find("a/b"));
        QCOMPARE(conflicts.size(), shouldHaveCaseClashConflict ? 1 : 0);

        if (shouldHaveCaseClashConflict) {
            CaseClashConflictSolver conflictSolver(fakeFolder.localPath() + testLowerCaseFile,
                                                   fakeFolder.localPath() + conflicts.constFirst(),
                                                   QStringLiteral("/"),
                                                   fakeFolder.localPath(),
                                                   fakeFolder.account(),
                                                   &fakeFolder.syncJournal());

            QSignalSpy conflictSolverDone(&conflictSolver, &CaseClashConflictSolver::done);
            QSignalSpy conflictSolverFailed(&conflictSolver, &CaseClashConflictSolver::failed);

            conflictSolver.solveConflict("a/b/test2");

            QVERIFY(conflictSolverDone.wait());

            QVERIFY(fakeFolder.syncOnce());

            conflicts = findCaseClashConflicts(*fakeFolder.currentLocalState().find("a/b"));
            QCOMPARE(conflicts.size(), 0);
        }
    }

    void testServer_caseClash_createConflict_thenRemoveOneRemoteFile_data()
    {
        QTest::addColumn<bool>("moveToTrashEnabled");
        QTest::newRow("move to trash") << true;
        QTest::newRow("delete") << false;
    }

    void testServer_caseClash_createConflict_thenRemoveOneRemoteFile()
    {
        QFETCH(bool, moveToTrashEnabled);

        constexpr auto testLowerCaseFile = "test";
        constexpr auto testUpperCaseFile = "TEST";

#if defined Q_OS_LINUX
        constexpr auto shouldHaveCaseClashConflict = false;
#else
        constexpr auto shouldHaveCaseClashConflict = true;
#endif

        FakeFolder fakeFolder{FileInfo{}};

        auto syncOptions = fakeFolder.syncEngine().syncOptions();
        syncOptions._moveFilesToTrash = moveToTrashEnabled;
        fakeFolder.syncEngine().setSyncOptions(syncOptions);

        fakeFolder.remoteModifier().insert("otherFile.txt");
        fakeFolder.remoteModifier().insert(testLowerCaseFile);
        fakeFolder.remoteModifier().insert(testUpperCaseFile);

        fakeFolder.syncEngine().setLocalDiscoveryOptions(OCC::LocalDiscoveryStyle::DatabaseAndFilesystem);
        QVERIFY(fakeFolder.syncOnce());

        auto conflicts = findCaseClashConflicts(fakeFolder.currentLocalState());
        QCOMPARE(conflicts.size(), shouldHaveCaseClashConflict ? 1 : 0);
        const auto hasConflict = expectConflict(fakeFolder.currentLocalState(), testLowerCaseFile);
        QCOMPARE(hasConflict, shouldHaveCaseClashConflict ? true : false);

        fakeFolder.syncEngine().setLocalDiscoveryOptions(OCC::LocalDiscoveryStyle::DatabaseAndFilesystem);
        QVERIFY(fakeFolder.syncOnce());

        conflicts = findCaseClashConflicts(fakeFolder.currentLocalState());
        QCOMPARE(conflicts.size(), shouldHaveCaseClashConflict ? 1 : 0);

        // remove (UPPERCASE) file
        fakeFolder.remoteModifier().remove(testUpperCaseFile);
        QVERIFY(fakeFolder.syncOnce());

        // make sure we got no conflicts now (conflicted copy gets removed)
        conflicts = findCaseClashConflicts(fakeFolder.currentLocalState());
        QCOMPARE(conflicts.size(), 0);

        // insert (UPPERCASE) file back
        fakeFolder.remoteModifier().insert(testUpperCaseFile);
        QVERIFY(fakeFolder.syncOnce());

        // we must get conflicts
        conflicts = findCaseClashConflicts(fakeFolder.currentLocalState());
        QCOMPARE(conflicts.size(), shouldHaveCaseClashConflict ? 1 : 0);

        // now remove (lowercase) file
        fakeFolder.remoteModifier().remove(testLowerCaseFile);
        QVERIFY(fakeFolder.syncOnce());

        // make sure we got no conflicts now (conflicted copy gets removed)
        conflicts = findCaseClashConflicts(fakeFolder.currentLocalState());
        QCOMPARE(conflicts.size(), 0);

        const auto untrackedCopy = u"report (case clash from 2025-01-02 123456).txt"_s;
        fakeFolder.localModifier().insert(untrackedCopy);
        fakeFolder.remoteModifier().remove(testUpperCaseFile);
        QVERIFY(fakeFolder.syncOnce());
        QVERIFY(fakeFolder.localModifier().find(untrackedCopy).exists());
    }

    void testServer_caseClash_createDiverseConflictsInsideOneFolderAndSolveThem()
    {
        FakeFolder fakeFolder{FileInfo{}};

        const QStringList conflictsFolderPathComponents = {"Documents", "DiverseConflicts"};

        QString diverseConflictsFolderPath;
        for (const auto &conflictsFolderPathComponent : conflictsFolderPathComponents) {
            if (diverseConflictsFolderPath.isEmpty()) {
                diverseConflictsFolderPath += conflictsFolderPathComponent;
            } else {
                diverseConflictsFolderPath += "/" + conflictsFolderPathComponent;
            }
            fakeFolder.remoteModifier().mkdir(diverseConflictsFolderPath);
        }

        constexpr auto testLowerCaseFile = "testfile";
        constexpr auto testUpperCaseFile = "TESTFILE";

        constexpr auto testLowerCaseFolder = "testfolder";
        constexpr auto testUpperCaseFolder = "TESTFOLDER";

        constexpr auto maxSyncNameLength = 254;
        const auto invalidFolderName = QString(maxSyncNameLength + 1, u'a');
        const auto invalidFolderPath = diverseConflictsFolderPath + u"/"_s + invalidFolderName;

        fakeFolder.remoteModifier().insert(diverseConflictsFolderPath + "/" + testLowerCaseFile);
        fakeFolder.remoteModifier().insert(diverseConflictsFolderPath + "/" + testUpperCaseFile);

        fakeFolder.remoteModifier().mkdir(diverseConflictsFolderPath + "/" + testLowerCaseFolder);
        fakeFolder.remoteModifier().mkdir(diverseConflictsFolderPath + "/" + testUpperCaseFolder);

        fakeFolder.remoteModifier().mkdir(invalidFolderPath);

#if defined Q_OS_LINUX
        constexpr auto shouldHaveCaseClashConflict = false;
#else
        constexpr auto shouldHaveCaseClashConflict = true;
#endif
        if (shouldHaveCaseClashConflict) {
            ItemCompletedSpy completeSpy(fakeFolder);

            fakeFolder.syncEngine().setLocalDiscoveryOptions(OCC::LocalDiscoveryStyle::DatabaseAndFilesystem);
            QVERIFY(fakeFolder.syncOnce());

            // verify the parent of a folder where caseclash and invalidchar conflicts were found, has corresponding flags set (conflict info must get
            // propagated to the very top)
            const auto diverseConflictsFolderParent = completeSpy.findItem(conflictsFolderPathComponents.first());
            QVERIFY(diverseConflictsFolderParent);
            QVERIFY(diverseConflictsFolderParent->_isAnyCaseClashChild);
            QVERIFY(diverseConflictsFolderParent->_isAnyInvalidCharChild);
            completeSpy.clear();

            auto diverseConflictsFolderInfo = fakeFolder.currentLocalState().findRecursive(diverseConflictsFolderPath);
            QVERIFY(!diverseConflictsFolderInfo.name.isEmpty());

            auto conflictsFile = findCaseClashConflicts(diverseConflictsFolderInfo);
            QCOMPARE(conflictsFile.size(), shouldHaveCaseClashConflict ? 1 : 0);
            const auto hasFileCaseClashConflict = expectConflict(diverseConflictsFolderInfo, testLowerCaseFile);
            QCOMPARE(hasFileCaseClashConflict, shouldHaveCaseClashConflict ? true : false);

            fakeFolder.syncEngine().setLocalDiscoveryOptions(OCC::LocalDiscoveryStyle::DatabaseAndFilesystem);
            QVERIFY(fakeFolder.syncOnce());

            diverseConflictsFolderInfo = fakeFolder.currentLocalState().findRecursive(diverseConflictsFolderPath);
            QVERIFY(!diverseConflictsFolderInfo.name.isEmpty());

            conflictsFile = findCaseClashConflicts(diverseConflictsFolderInfo);
            QCOMPARE(conflictsFile.size(), shouldHaveCaseClashConflict ? 1 : 0);

            const auto conflictFileName = QString{conflictsFile.constFirst()};
            qDebug() << conflictFileName;
            CaseClashConflictSolver conflictSolver(fakeFolder.localPath() + diverseConflictsFolderPath + "/" + testLowerCaseFile,
                                                   fakeFolder.localPath() + conflictFileName,
                                                   QStringLiteral("/"),
                                                   fakeFolder.localPath(),
                                                   fakeFolder.account(),
                                                   &fakeFolder.syncJournal());

            QSignalSpy conflictSolverDone(&conflictSolver, &CaseClashConflictSolver::done);

            conflictSolver.solveConflict("testfile2");

            QVERIFY(conflictSolverDone.wait());

            QVERIFY(fakeFolder.syncOnce());

            diverseConflictsFolderInfo = fakeFolder.currentLocalState().findRecursive(diverseConflictsFolderPath);
            QVERIFY(!diverseConflictsFolderInfo.name.isEmpty());

            conflictsFile = findCaseClashConflicts(diverseConflictsFolderInfo);
            QCOMPARE(conflictsFile.size(), 0);

            fakeFolder.syncEngine().setLocalDiscoveryOptions(OCC::LocalDiscoveryStyle::DatabaseAndFilesystem);
            QVERIFY(fakeFolder.syncOnce());

            // After solving file conflict, verify that we did not lose conflict detection of caseclash and invalidchar for folders
            for (auto it = completeSpy.begin(); it != completeSpy.end(); ++it) {
                auto item = (*it).first().value<OCC::SyncFileItemPtr>();
                item = nullptr;
            }
            auto invalidFilenameConflictFolderItem = completeSpy.findItem(invalidFolderPath);
            QVERIFY(invalidFilenameConflictFolderItem);
            QVERIFY(invalidFilenameConflictFolderItem->_status == SyncFileItem::FileNameInvalid);

            auto caseClashConflictFolderItemLower = completeSpy.findItem(diverseConflictsFolderPath + "/" + testLowerCaseFolder);
            auto caseClashConflictFolderItemUpper = completeSpy.findItem(diverseConflictsFolderPath + "/" + testUpperCaseFolder);
            completeSpy.clear();

            // we always create UPPERCASE folder in current syncengine logic for now and then create a conflict for a lowercase folder, but this may change, so
            // keep this check more future proof
            const auto upperOrLowerCaseFolderCaseClashFound =
                (caseClashConflictFolderItemLower && caseClashConflictFolderItemLower->_status == SyncFileItem::FileNameClash)
                || (caseClashConflictFolderItemUpper && caseClashConflictFolderItemUpper->_status == SyncFileItem::FileNameClash);

            QVERIFY(upperOrLowerCaseFolderCaseClashFound);

            // solve case clash folders conflict
            CaseClashConflictSolver conflictSolverCaseClashForFolder(fakeFolder.localPath() + diverseConflictsFolderPath + "/" + testLowerCaseFolder,
                                                                     fakeFolder.localPath() + diverseConflictsFolderPath + "/" + testUpperCaseFolder,
                                                                     QStringLiteral("/"),
                                                                     fakeFolder.localPath(),
                                                                     fakeFolder.account(),
                                                                     &fakeFolder.syncJournal());

            QSignalSpy conflictSolverCaseClashForFolderDone(&conflictSolverCaseClashForFolder, &CaseClashConflictSolver::done);
            conflictSolverCaseClashForFolder.solveConflict("testfolder1");
            QVERIFY(conflictSolverCaseClashForFolderDone.wait());
            QVERIFY(fakeFolder.syncOnce());

            // veriy invalid filename conflict folder item is still present
            invalidFilenameConflictFolderItem = completeSpy.findItem(invalidFolderPath);
            completeSpy.clear();
            QVERIFY(invalidFilenameConflictFolderItem);
            QVERIFY(invalidFilenameConflictFolderItem->_status == SyncFileItem::FileNameInvalid);
        }
    }

    void testExistingFolderBecameBig()
    {
        constexpr auto testFolder = "folder";
        constexpr auto testSmallFile = "folder/small_file.txt";
        constexpr auto testLargeFile = "folder/large_file.txt";

        QTemporaryDir dir;
        ConfigFile::setConfDir(dir.path()); // we don't want to pollute the user's config file
        auto config = ConfigFile();
        config.setNotifyExistingFoldersOverLimit(true);

        FakeFolder fakeFolder{FileInfo{}};
        QSignalSpy spy(&fakeFolder.syncEngine(), &SyncEngine::existingFolderNowBig);

        auto syncOptions = fakeFolder.syncEngine().syncOptions();
        syncOptions._newBigFolderSizeLimit = 128; // 128 bytes
        fakeFolder.syncEngine().setSyncOptions(syncOptions);

        fakeFolder.remoteModifier().mkdir(testFolder);
        fakeFolder.remoteModifier().insert(testSmallFile, 64);
        fakeFolder.syncEngine().setLocalDiscoveryOptions(OCC::LocalDiscoveryStyle::DatabaseAndFilesystem);
        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(spy.count(), 0);

        fakeFolder.remoteModifier().insert(testLargeFile, 256);
        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(spy.count(), 1);
    }

    void testFileDownloadWithUnicodeCharacterInName() {
        FakeFolder fakeFolder{FileInfo::A12_B12_C12_S12()};
        ItemCompletedSpy completeSpy(fakeFolder);
        fakeFolder.remoteModifier().insert("A/abcdęfg.txt");
        fakeFolder.syncOnce();
        QVERIFY(itemDidCompleteSuccessfully(completeSpy, "A/abcdęfg.txt"));
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());
    }

    void testRemoteTypeChangeExistingLocalMustGetRemoved()
    {
        FakeFolder fakeFolder{FileInfo{}};

        // test file change to directory on remote
        fakeFolder.remoteModifier().mkdir("a");
        fakeFolder.remoteModifier().insert("a/TESTFILE");
        QVERIFY(fakeFolder.syncOnce());

        fakeFolder.remoteModifier().remove("a/TESTFILE");
        fakeFolder.remoteModifier().mkdir("a/TESTFILE");
        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());

        // test directory change to file on remote
        fakeFolder.remoteModifier().mkdir("a/TESTDIR");
        QVERIFY(fakeFolder.syncOnce());

        fakeFolder.remoteModifier().remove("a/TESTDIR");
        fakeFolder.remoteModifier().insert("a/TESTDIR");
        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());
    }

    void testRemoveAllFilesWithNextcloudCmd()
    {
        FakeFolder fakeFolder{FileInfo{}};
        auto nextcloudCmdSyncOptions = fakeFolder.syncEngine().syncOptions();
        nextcloudCmdSyncOptions.setIsCmd(true);
        fakeFolder.syncEngine().setSyncOptions(nextcloudCmdSyncOptions);
        ConfigFile().setPromptDeleteFiles(true);
        QSignalSpy displayDialogSignal(&fakeFolder.syncEngine(), &SyncEngine::aboutToRemoveAllFiles);

        fakeFolder.remoteModifier().mkdir("folder");
        fakeFolder.remoteModifier().insert("folder/file1");
        fakeFolder.remoteModifier().insert("folder/file2");
        fakeFolder.remoteModifier().insert("folder/file3");
        fakeFolder.remoteModifier().mkdir("folder2");
        fakeFolder.remoteModifier().insert("file1");
        fakeFolder.remoteModifier().insert("file2");
        fakeFolder.remoteModifier().insert("file3");

        QVERIFY(fakeFolder.syncOnce());

        fakeFolder.remoteModifier().remove("folder");
        fakeFolder.remoteModifier().remove("folder2");
        fakeFolder.remoteModifier().remove("file1");
        fakeFolder.remoteModifier().remove("file2");
        fakeFolder.remoteModifier().remove("file3");

        QVERIFY(fakeFolder.syncOnce());
        // the signal to display the dialog should not be emitted
        QCOMPARE(displayDialogSignal.count(), 0);
        QCOMPARE(fakeFolder.remoteModifier().find("folder"), nullptr);
        QCOMPARE(fakeFolder.remoteModifier().find("folder2"), nullptr);
        QCOMPARE(fakeFolder.remoteModifier().find("file1"), nullptr);
    }

    void testRemoveAllFilesWithoutNextcloudCmd()
    {
        FakeFolder fakeFolder{FileInfo{}};
        auto nextcloudCmdSyncOptions = fakeFolder.syncEngine().syncOptions();
        nextcloudCmdSyncOptions.setIsCmd(false);
        fakeFolder.syncEngine().setSyncOptions(nextcloudCmdSyncOptions);
        ConfigFile().setPromptDeleteFiles(true);
        QSignalSpy displayDialogSignal(&fakeFolder.syncEngine(), &SyncEngine::aboutToRemoveAllFiles);

        fakeFolder.remoteModifier().mkdir("folder");
        fakeFolder.remoteModifier().insert("folder/file1");
        fakeFolder.remoteModifier().insert("folder/file2");
        fakeFolder.remoteModifier().insert("folder/file3");
        fakeFolder.remoteModifier().mkdir("folder2");
        fakeFolder.remoteModifier().insert("file1");
        fakeFolder.remoteModifier().insert("file2");
        fakeFolder.remoteModifier().insert("file3");

        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());

        fakeFolder.remoteModifier().remove("folder");
        fakeFolder.remoteModifier().remove("folder2");
        fakeFolder.remoteModifier().remove("file1");
        fakeFolder.remoteModifier().remove("file2");
        fakeFolder.remoteModifier().remove("file3");

        QVERIFY(fakeFolder.syncOnce());
        // the signal to show the dialog should be emitted
        QCOMPARE(displayDialogSignal.count(), 1);
        QCOMPARE(fakeFolder.remoteModifier().find("folder"), nullptr);
        QCOMPARE(fakeFolder.remoteModifier().find("folder2"), nullptr);
        QCOMPARE(fakeFolder.remoteModifier().find("file1"), nullptr);
    }

    void testSyncReadOnlyLnkWindowsShortcuts()
    {
        FakeFolder fakeFolder{FileInfo{}};
        auto nextcloudCmdSyncOptions = fakeFolder.syncEngine().syncOptions();

        fakeFolder.remoteModifier().mkdir("abcdefabcdefabcdefabcdefabcdefabcd");
        fakeFolder.remoteModifier().mkdir("abcdefabcdefabcdefabcdefabcdefabcd/abcdef abcdef abcdef a");
        fakeFolder.remoteModifier().mkdir("abcdefabcdefabcdefabcdefabcdefabcd/abcdef abcdef abcdef a/abcdef abcdef");
        fakeFolder.remoteModifier().mkdir("abcdefabcdefabcdefabcdefabcdefabcd/abcdef abcdef abcdef a/abcdef abcdef/abcdef acbdef abcd");
        fakeFolder.remoteModifier().mkdir("abcdefabcdefabcdefabcdefabcdefabcd/abcdef abcdef abcdef a/abcdef abcdef/abcdef acbdef abcd/123abcdefabcdef1");
        fakeFolder.remoteModifier().mkdir("abcdefabcdefabcdefabcdefabcdefabcd/abcdef abcdef abcdef a/abcdef abcdef/abcdef acbdef abcd/123abcdefabcdef1/123123abcdef123 abcdef1");
        fakeFolder.remoteModifier().mkdir("abcdefabcdefabcdefabcdefabcdefabcd/abcdef abcdef abcdef a/abcdef abcdef/abcdef acbdef abcd/123abcdefabcdef1/123123abcdef123 abcdef1/12abcabc");
        fakeFolder.remoteModifier().mkdir("abcdefabcdefabcdefabcdefabcdefabcd/abcdef abcdef abcdef a/abcdef abcdef/abcdef acbdef abcd/123abcdefabcdef1/123123abcdef123 abcdef1/12abcabc/12abcabd");
        fakeFolder.remoteModifier().insert("abcdefabcdefabcdefabcdefabcdefabcd/abcdef abcdef abcdef a/abcdef abcdef/abcdef acbdef abcd/123abcdefabcdef1/123123abcdef123 abcdef1/12abcabc/12abcabd/this is a long long long long long long long long long long long long long long long long l.docx - Sh.lnk");

        fakeFolder.remoteModifier().mkdir("folder");
        fakeFolder.remoteModifier().insert("folder/file1.lnk");
        fakeFolder.remoteModifier().insert("folder/file2.lnk");
        fakeFolder.remoteModifier().insert("folder/file3.lnk");
        fakeFolder.remoteModifier().mkdir("folder2");
        fakeFolder.remoteModifier().insert("file1");
        fakeFolder.remoteModifier().insert("file2");
        fakeFolder.remoteModifier().insert("file3");

        fakeFolder.remoteModifier().find("folder")->permissions = RemotePermissions::fromServerString("DNVSG");
        fakeFolder.remoteModifier().find("folder/file1.lnk")->permissions = RemotePermissions::fromServerString("SG");
        fakeFolder.remoteModifier().find("folder/file2.lnk")->permissions = RemotePermissions::fromServerString("SG");
        fakeFolder.remoteModifier().find("folder/file3.lnk")->permissions = RemotePermissions::fromServerString("SG");

        fakeFolder.remoteModifier().find("abcdefabcdefabcdefabcdefabcdefabcd")->permissions = RemotePermissions::fromServerString("DNVSG");
        fakeFolder.remoteModifier().find("abcdefabcdefabcdefabcdefabcdefabcd/abcdef abcdef abcdef a")->permissions = RemotePermissions::fromServerString("DNVSG");
        fakeFolder.remoteModifier().find("abcdefabcdefabcdefabcdefabcdefabcd/abcdef abcdef abcdef a/abcdef abcdef")->permissions = RemotePermissions::fromServerString("DNVSG");
        fakeFolder.remoteModifier().find("abcdefabcdefabcdefabcdefabcdefabcd/abcdef abcdef abcdef a/abcdef abcdef/abcdef acbdef abcd")->permissions = RemotePermissions::fromServerString("DNVSG");
        fakeFolder.remoteModifier().find("abcdefabcdefabcdefabcdefabcdefabcd/abcdef abcdef abcdef a/abcdef abcdef/abcdef acbdef abcd/123abcdefabcdef1")->permissions = RemotePermissions::fromServerString("DNVSG");
        fakeFolder.remoteModifier().find("abcdefabcdefabcdefabcdefabcdefabcd/abcdef abcdef abcdef a/abcdef abcdef/abcdef acbdef abcd/123abcdefabcdef1/123123abcdef123 abcdef1")->permissions = RemotePermissions::fromServerString("DNVSG");
        fakeFolder.remoteModifier().find("abcdefabcdefabcdefabcdefabcdefabcd/abcdef abcdef abcdef a/abcdef abcdef/abcdef acbdef abcd/123abcdefabcdef1/123123abcdef123 abcdef1/12abcabc")->permissions = RemotePermissions::fromServerString("DNVSG");
        fakeFolder.remoteModifier().find("abcdefabcdefabcdefabcdefabcdefabcd/abcdef abcdef abcdef a/abcdef abcdef/abcdef acbdef abcd/123abcdefabcdef1/123123abcdef123 abcdef1/12abcabc/12abcabd")->permissions = RemotePermissions::fromServerString("DNVSG");
        fakeFolder.remoteModifier().find("abcdefabcdefabcdefabcdefabcdefabcd/abcdef abcdef abcdef a/abcdef abcdef/abcdef acbdef abcd/123abcdefabcdef1/123123abcdef123 abcdef1/12abcabc/12abcabd/this is a long long long long long long long long long long long long long long long long l.docx - Sh.lnk")->permissions = RemotePermissions::fromServerString("SG");

        QVERIFY(fakeFolder.syncOnce());
    }

    void testSyncLongPaths()
    {
        FakeFolder fakeFolder{FileInfo{}};
        auto nextcloudCmdSyncOptions = fakeFolder.syncEngine().syncOptions();

        fakeFolder.remoteModifier().mkdir("abcdefabcdefabcdefabcdefabcdefabcd");
        fakeFolder.remoteModifier().mkdir("abcdefabcdefabcdefabcdefabcdefabcd/abcdef abcdef abcdef a");
        fakeFolder.remoteModifier().mkdir("abcdefabcdefabcdefabcdefabcdefabcd/abcdef abcdef abcdef a/abcdef abcdef");
        fakeFolder.remoteModifier().mkdir("abcdefabcdefabcdefabcdefabcdefabcd/abcdef abcdef abcdef a/abcdef abcdef/abcdef acbdef abcd");
        fakeFolder.remoteModifier().mkdir("abcdefabcdefabcdefabcdefabcdefabcd/abcdef abcdef abcdef a/abcdef abcdef/abcdef acbdef abcd/123abcdefabcdef1");
        fakeFolder.remoteModifier().mkdir("abcdefabcdefabcdefabcdefabcdefabcd/abcdef abcdef abcdef a/abcdef abcdef/abcdef acbdef abcd/123abcdefabcdef1/123123abcdef123 abcdef1");
        fakeFolder.remoteModifier().mkdir("abcdefabcdefabcdefabcdefabcdefabcd/abcdef abcdef abcdef a/abcdef abcdef/abcdef acbdef abcd/123abcdefabcdef1/123123abcdef123 abcdef1/12abcabc");
        fakeFolder.remoteModifier().mkdir("abcdefabcdefabcdefabcdefabcdefabcd/abcdef abcdef abcdef a/abcdef abcdef/abcdef acbdef abcd/123abcdefabcdef1/123123abcdef123 abcdef1/12abcabc/12abcabd");
        fakeFolder.remoteModifier().insert("abcdefabcdefabcdefabcdefabcdefabcd/abcdef abcdef abcdef a/abcdef abcdef/abcdef acbdef abcd/123abcdefabcdef1/123123abcdef123 abcdef1/12abcabc/12abcabd/this is a long long long long long long long long long long long long long long long long l.docx - Sh.md");

        fakeFolder.remoteModifier().mkdir("folder");
        fakeFolder.remoteModifier().insert("folder/file1.lnk");
        fakeFolder.remoteModifier().insert("folder/file2.lnk");
        fakeFolder.remoteModifier().insert("folder/file3.lnk");
        fakeFolder.remoteModifier().mkdir("folder2");
        fakeFolder.remoteModifier().insert("file1");
        fakeFolder.remoteModifier().insert("file2");
        fakeFolder.remoteModifier().insert("file3");

        fakeFolder.remoteModifier().find("folder")->permissions = RemotePermissions::fromServerString("DNVSG");
        fakeFolder.remoteModifier().find("folder/file1.lnk")->permissions = RemotePermissions::fromServerString("SG");
        fakeFolder.remoteModifier().find("folder/file2.lnk")->permissions = RemotePermissions::fromServerString("SG");
        fakeFolder.remoteModifier().find("folder/file3.lnk")->permissions = RemotePermissions::fromServerString("SG");

        fakeFolder.remoteModifier().find("abcdefabcdefabcdefabcdefabcdefabcd")->permissions = RemotePermissions::fromServerString("DNVSG");

        fakeFolder.remoteModifier().find("abcdefabcdefabcdefabcdefabcdefabcd/abcdef abcdef abcdef a")->permissions = RemotePermissions::fromServerString("SG");
        fakeFolder.remoteModifier().find("abcdefabcdefabcdefabcdefabcdefabcd/abcdef abcdef abcdef a/abcdef abcdef")->permissions = RemotePermissions::fromServerString("SG");
        fakeFolder.remoteModifier().find("abcdefabcdefabcdefabcdefabcdefabcd/abcdef abcdef abcdef a/abcdef abcdef/abcdef acbdef abcd")->permissions = RemotePermissions::fromServerString("SG");
        fakeFolder.remoteModifier().find("abcdefabcdefabcdefabcdefabcdefabcd/abcdef abcdef abcdef a/abcdef abcdef/abcdef acbdef abcd/123abcdefabcdef1")->permissions = RemotePermissions::fromServerString("SG");
        fakeFolder.remoteModifier().find("abcdefabcdefabcdefabcdefabcdefabcd/abcdef abcdef abcdef a/abcdef abcdef/abcdef acbdef abcd/123abcdefabcdef1/123123abcdef123 abcdef1")->permissions = RemotePermissions::fromServerString("SG");
        fakeFolder.remoteModifier().find("abcdefabcdefabcdefabcdefabcdefabcd/abcdef abcdef abcdef a/abcdef abcdef/abcdef acbdef abcd/123abcdefabcdef1/123123abcdef123 abcdef1/12abcabc")->permissions = RemotePermissions::fromServerString("SG");
        fakeFolder.remoteModifier().find("abcdefabcdefabcdefabcdefabcdefabcd/abcdef abcdef abcdef a/abcdef abcdef/abcdef acbdef abcd/123abcdefabcdef1/123123abcdef123 abcdef1/12abcabc/12abcabd")->permissions = RemotePermissions::fromServerString("SG");
        fakeFolder.remoteModifier().find("abcdefabcdefabcdefabcdefabcdefabcd/abcdef abcdef abcdef a/abcdef abcdef/abcdef acbdef abcd/123abcdefabcdef1/123123abcdef123 abcdef1/12abcabc/12abcabd/this is a long long long long long long long long long long long long long long long long l.docx - Sh.md")->permissions = RemotePermissions::fromServerString("GS");

        QVERIFY(fakeFolder.syncOnce());

        fakeFolder.remoteModifier().remove("abcdefabcdefabcdefabcdefabcdefabcd/abcdef abcdef abcdef a/abcdef abcdef/abcdef acbdef abcd/123abcdefabcdef1/123123abcdef123 abcdef1/12abcabc/12abcabd/this is a long long long long long long long long long long long long long long long long l.docx - Sh.md");

        QVERIFY(fakeFolder.syncOnce());

        fakeFolder.remoteModifier().insert("abcdefabcdefabcdefabcdefabcdefabcd/abcdef abcdef abcdef a/abcdef abcdef/abcdef acbdef abcd/123abcdefabcdef1/123123abcdef123 abcdef1/12abcabc/12abcabd/this is a long long long long long long long long long long long long long long long long l.docx - Sh.md");

        QVERIFY(fakeFolder.syncOnce());

        fakeFolder.remoteModifier().rename("abcdefabcdefabcdefabcdefabcdefabcd/abcdef abcdef abcdef a/abcdef abcdef/abcdef acbdef abcd/123abcdefabcdef1/123123abcdef123 abcdef1/12abcabc/12abcabd/this is a long long long long long long long long long long long long long long long long l.docx - Sh.md",
                                           "abcdefabcdefabcdefabcdefabcdefabcd/abcdef abcdef abcdef a/abcdef abcdef/abcdef acbdef abcd/123abcdefabcdef1/123123abcdef123 abcdef1/12abcabc/12abcabd/this is a long long long long long long long long long long hello.docx - Sh.md");

        QVERIFY(fakeFolder.syncOnce());

        fakeFolder.remoteModifier().rename("abcdefabcdefabcdefabcdefabcdefabcd/abcdef abcdef abcdef a/abcdef abcdef/abcdef acbdef abcd/123abcdefabcdef1/123123abcdef123 abcdef1/12abcabc/12abcabd/this is a long long long long long long long long long long hello.docx - Sh.md",
                                           "abcdefabcdefabcdefabcdefabcdefabcd/abcdef abcdef abcdef a/abcdef abcdef/abcdef acbdef abcd/123abcdefabcdef1/123123abcdef123 abcdef1/12abcabc/this is a long long long long long long long long long long hello.docx - Sh.md");

        QVERIFY(fakeFolder.syncOnce());

        fakeFolder.remoteModifier().appendByte("abcdefabcdefabcdefabcdefabcdefabcd/abcdef abcdef abcdef a/abcdef abcdef/abcdef acbdef abcd/123abcdefabcdef1/123123abcdef123 abcdef1/12abcabc/this is a long long long long long long long long long long hello.docx - Sh.md");

        QVERIFY(fakeFolder.syncOnce());

        fakeFolder.remoteModifier().remove("abcdefabcdefabcdefabcdefabcdefabcd/abcdef abcdef abcdef a/abcdef abcdef/abcdef acbdef abcd/123abcdefabcdef1/123123abcdef123 abcdef1/12abcabc/12abcabd/this is a long long long long long long long long long long long long long long long long l.docx - Sh.md");

        QVERIFY(fakeFolder.syncOnce());
    }

    void testCreateFileWithTrailingLeadingSpaces_local_automatedRenameBeforeUpload()
    {
        FakeFolder fakeFolder{FileInfo{}};
        fakeFolder.enableEnforceWindowsFileNameCompatibility();

        fakeFolder.syncEngine().setLocalDiscoveryEnforceWindowsFileNameCompatibility(true);

        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());

        const QString fileWithSpaces1(" foo");
        const QString fileWithSpaces2(" bar ");
        const QString fileWithSpaces3("bla ");
        const QString fileWithSpaces4("A/ foo");
        const QString fileWithSpaces5("A/ bar ");
        const QString fileWithSpaces6("A/bla ");
        const auto extraFileNameWithSpaces = QStringLiteral(" with spaces ");
        const QString fileWithoutSpaces1(" foo");
        const QString fileWithoutSpaces2(" bar");
        const QString fileWithoutSpaces3("bla");
        const QString fileWithoutSpaces4("A/ foo");
        const QString fileWithoutSpaces5("A/ bar");
        const QString fileWithoutSpaces6("A/bla");
        const auto extraFileNameWithoutSpaces = QStringLiteral(" with spaces");

        fakeFolder.localModifier().insert(fileWithSpaces1);
        fakeFolder.localModifier().insert(fileWithSpaces2);
        fakeFolder.localModifier().insert(fileWithSpaces3);
        fakeFolder.localModifier().mkdir("A");
        fakeFolder.localModifier().insert(fileWithSpaces4);
        fakeFolder.localModifier().insert(fileWithSpaces5);
        fakeFolder.localModifier().insert(fileWithSpaces6);
        fakeFolder.localModifier().mkdir(extraFileNameWithSpaces);

        ItemCompletedSpy completeSpy(fakeFolder);
        completeSpy.clear();

        QVERIFY(fakeFolder.syncOnce());

        QCOMPARE(completeSpy.findItem(fileWithSpaces1)->_status, SyncFileItem::Status::Success);
        QCOMPARE(completeSpy.findItem(fileWithSpaces2)->_status, SyncFileItem::Status::FileNameInvalid);
        QCOMPARE(completeSpy.findItem(fileWithSpaces3)->_status, SyncFileItem::Status::FileNameInvalid);
        QCOMPARE(completeSpy.findItem(fileWithSpaces4)->_status, SyncFileItem::Status::Success);
        QCOMPARE(completeSpy.findItem(fileWithSpaces5)->_status, SyncFileItem::Status::FileNameInvalid);
        QCOMPARE(completeSpy.findItem(fileWithSpaces6)->_status, SyncFileItem::Status::FileNameInvalid);
        QCOMPARE(completeSpy.findItem(extraFileNameWithSpaces)->_status, SyncFileItem::Status::FileNameInvalid);
        QCOMPARE(completeSpy.findItem(fileWithoutSpaces1)->_status, SyncFileItem::Status::Success);
        QCOMPARE(completeSpy.findItem(fileWithoutSpaces2)->_status, SyncFileItem::Status::NoStatus);
        QCOMPARE(completeSpy.findItem(fileWithoutSpaces3)->_status, SyncFileItem::Status::NoStatus);
        QCOMPARE(completeSpy.findItem(fileWithoutSpaces4)->_status, SyncFileItem::Status::Success);
        QCOMPARE(completeSpy.findItem(fileWithoutSpaces5)->_status, SyncFileItem::Status::NoStatus);
        QCOMPARE(completeSpy.findItem(fileWithoutSpaces6)->_status, SyncFileItem::Status::NoStatus);
        QCOMPARE(completeSpy.findItem(extraFileNameWithoutSpaces)->_status, SyncFileItem::Status::NoStatus);

        completeSpy.clear();

        fakeFolder.syncEngine().setLocalDiscoveryOptions(LocalDiscoveryStyle::DatabaseAndFilesystem, {QStringLiteral("foo"), QStringLiteral("bar"), QStringLiteral("bla"), QStringLiteral("A/foo"), QStringLiteral("A/bar"), QStringLiteral("A/bla")});
        QVERIFY(fakeFolder.syncOnce());

        QCOMPARE(completeSpy.findItem(fileWithSpaces1)->_status, SyncFileItem::Status::NoStatus);
        QCOMPARE(completeSpy.findItem(fileWithSpaces2)->_status, SyncFileItem::Status::NoStatus);
        QCOMPARE(completeSpy.findItem(fileWithSpaces3)->_status, SyncFileItem::Status::NoStatus);
        QCOMPARE(completeSpy.findItem(fileWithSpaces4)->_status, SyncFileItem::Status::NoStatus);
        QCOMPARE(completeSpy.findItem(fileWithSpaces5)->_status, SyncFileItem::Status::NoStatus);
        QCOMPARE(completeSpy.findItem(fileWithSpaces6)->_status, SyncFileItem::Status::NoStatus);
        QCOMPARE(completeSpy.findItem(extraFileNameWithSpaces)->_status, SyncFileItem::Status::NoStatus);
        QCOMPARE(completeSpy.findItem(fileWithoutSpaces1)->_status, SyncFileItem::Status::NoStatus);
        QCOMPARE(completeSpy.findItem(fileWithoutSpaces2)->_status, SyncFileItem::Status::Success);
        QCOMPARE(completeSpy.findItem(fileWithoutSpaces3)->_status, SyncFileItem::Status::Success);
        QCOMPARE(completeSpy.findItem(fileWithoutSpaces4)->_status, SyncFileItem::Status::NoStatus);
        QCOMPARE(completeSpy.findItem(fileWithoutSpaces5)->_status, SyncFileItem::Status::Success);
        QCOMPARE(completeSpy.findItem(fileWithoutSpaces6)->_status, SyncFileItem::Status::Success);
        QCOMPARE(completeSpy.findItem(extraFileNameWithoutSpaces)->_status, SyncFileItem::Status::Success);
    }

    void testTouchedFilesWhenChangingFolderPermissionsDuringSync()
    {
        FakeFolder fakeFolder{FileInfo{}};
        fakeFolder.localModifier().mkdir("directory");
        fakeFolder.localModifier().mkdir("directory/subdir");
        fakeFolder.remoteModifier().mkdir("directory");
        fakeFolder.remoteModifier().mkdir("directory/subdir");

        // perform an initial sync to ensure local and remote have the same state
        QVERIFY(fakeFolder.syncOnce());

        QStringList touchedFiles;

        // syncEngine->_propagator is only set during a sync, which doesn't work with QSignalSpy :(
        connect(&fakeFolder.syncEngine(), &SyncEngine::started, this, [&]() {
            // at this point we have a propagator to connect signals to
            connect(fakeFolder.syncEngine().getPropagator().get(), &OwncloudPropagator::touchedFile, this, [&touchedFiles](const QString& fileName) {
                touchedFiles.append(fileName);
            });
        });

        const auto syncAndExpectNoTouchedFiles = [&]() {
            touchedFiles.clear();
            QVERIFY(fakeFolder.syncOnce());
            QCOMPARE(touchedFiles.size(), 0);
        };

        // when nothing changed expect no files to be touched
        syncAndExpectNoTouchedFiles();

        // when the remote etag of a subsubdir changes expect the parent+subdirs to be touched
        fakeFolder.remoteModifier().findInvalidatingEtags("directory/subdir");
        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(touchedFiles.size(), 2);
        QVERIFY(touchedFiles.contains(fakeFolder.localModifier().find("directory/subdir").fileName()));
        QVERIFY(touchedFiles.contains(fakeFolder.localModifier().find("directory").fileName()));

        // nothing changed again, expect no files to be touched
        syncAndExpectNoTouchedFiles();

        // when subdir folder permissions change, expect the parent to be touched
        touchedFiles.clear();
        fakeFolder.remoteModifier().find("directory")->permissions = RemotePermissions::fromServerString("SG");
        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(touchedFiles.size(), 1);
        QVERIFY(touchedFiles.contains(fakeFolder.localModifier().find("directory").fileName()));

        // another sync without changes, expect no files to be touched
        syncAndExpectNoTouchedFiles();

        // remote etag of the subdir changed, expect the parent to be touched
        touchedFiles.clear();
        fakeFolder.remoteModifier().findInvalidatingEtags("directory");
        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(touchedFiles.size(), 1);
        QVERIFY(touchedFiles.contains(fakeFolder.localModifier().find("directory").fileName()));

        // same as usual, expect no files to be touched
        syncAndExpectNoTouchedFiles();

        // remote rename of the subdir folder, expect the new name to be touched
        touchedFiles.clear();
        fakeFolder.remoteModifier().rename("directory", "renamedDirectory");
        QVERIFY(fakeFolder.syncOnce());
        qDebug() << touchedFiles;
        QCOMPARE_GT(touchedFiles.size(), 1);
        QVERIFY(touchedFiles.contains(fakeFolder.localModifier().find("renamedDirectory").fileName()));

        // last sync without changes, expect no files to be touched
        syncAndExpectNoTouchedFiles();
    }

    void testSyncFolderNewDeleteConflictExpectDeletion()
    {
        FakeFolder fakeFolder{FileInfo{}};
        fakeFolder.remoteModifier().mkdir("directory");
        fakeFolder.remoteModifier().mkdir("directory/subdir");
        fakeFolder.remoteModifier().insert("directory/file1");
        fakeFolder.remoteModifier().insert("directory/file2");
        fakeFolder.remoteModifier().insert("directory/file3");
        fakeFolder.remoteModifier().insert("directory/subdir/fileTxt1.txt");
        fakeFolder.remoteModifier().insert("directory/subdir/fileTxt2.txt");
        fakeFolder.remoteModifier().insert("directory/subdir/fileTxt3.txt");

        // perform an initial sync to ensure local and remote have the same state
        QVERIFY(fakeFolder.syncOnce());

        fakeFolder.remoteModifier().remove("directory");
        fakeFolder.localModifier().mkdir("directory/subFolder");
        fakeFolder.localModifier().insert("directory/file4");
        fakeFolder.localModifier().insert("directory/subdir/fileTxt4.txt");

        QVERIFY(fakeFolder.syncOnce());
        const auto directoryItem = fakeFolder.remoteModifier().find("directory");
        QCOMPARE(directoryItem, nullptr);
    }

    void testLegacyChunkUploadRejectsPrematureFreshAcknowledgement_data()
    {
        QTest::addColumn<bool>("serverAssemblesChunks");
        QTest::addColumn<int>("resumeChunk");
        QTest::addColumn<bool>("parallelChunks");
        QTest::newRow("legacy endpoint stores individual chunks sequentially") << false << -1 << false;
        QTest::newRow("legacy endpoint stores individual chunks in parallel") << false << -1 << true;
        QTest::newRow("fresh legacy upload assembled") << true << -1 << true;
        QTest::newRow("resumed legacy upload assembled early") << true << 1 << false;
        QTest::newRow("wrapped resume assembled early") << true << 0 << false;
    }

    void testLegacyChunkUploadRejectsPrematureFreshAcknowledgement()
    {
        QFETCH(bool, serverAssemblesChunks);
        QFETCH(int, resumeChunk);
        QFETCH(bool, parallelChunks);
        const bool resume = resumeChunk >= 0;

        const auto path = u"file"_s;
        constexpr int chunkSize = 10;
        constexpr int chunkCount = 3;
        const QByteArray originalBytes(24, 'W');
        FakeFolder fakeFolder{FileInfo{}};
        fakeFolder.account()->setCapabilities({{QStringLiteral("dav"), QVariantMap{{QStringLiteral("chunkingParallelUploadDisabled"), !parallelChunks}}}});
        const auto previousParallelChunk = qgetenv("OWNCLOUD_PARALLEL_CHUNK");
        const bool parallelChunkWasSet = qEnvironmentVariableIsSet("OWNCLOUD_PARALLEL_CHUNK");
        const auto restoreParallelChunk = qScopeGuard([previousParallelChunk, parallelChunkWasSet] {
            if (parallelChunkWasSet) {
                qputenv("OWNCLOUD_PARALLEL_CHUNK", previousParallelChunk);
            } else {
                qunsetenv("OWNCLOUD_PARALLEL_CHUNK");
            }
        });
        qputenv("OWNCLOUD_PARALLEL_CHUNK", parallelChunks ? "true" : "false");

        auto options = fakeFolder.syncEngine().syncOptions();
        options._parallelNetworkJobs = parallelChunks ? 4 : 0;
        options._initialChunkSize = chunkSize;
        options.setMaxChunkSize(chunkSize);
        options.setMinChunkSize(chunkSize);
        fakeFolder.syncEngine().setSyncOptions(options);

        fakeFolder.localModifier().insert(path, originalBytes.size(), 'W');
        QMap<int, QByteArray> receivedChunks;
        if (resume) {
            // The legacy server already has all chunks except the resumed one.
            // Its first resumed PUT should complete the whole file, even when
            // the persisted chunk index wrapped back to zero.
            for (int index = 0; index < chunkCount; ++index) {
                if (index != resumeChunk) {
                    receivedChunks.insert(index, originalBytes.mid(index * chunkSize, chunkSize));
                }
            }

            SyncJournalDb::UploadInfo progress;
            progress._valid = true;
            progress._chunkUploadV1 = resumeChunk;
            progress._transferid = 1234;
            progress._modtime = FileSystem::getModTime(fakeFolder.localPath() + path);
            progress._size = originalBytes.size();
            fakeFolder.syncJournal().setUploadInfo(path, progress);
            QVERIFY(fakeFolder.syncJournal().commit(u"fixture resumed legacy upload"_s));
        }

        QStringList chunkPaths;
        QList<int> uploadedIndexes;
        bool invalidChunk = false;
        int abortedChunks = 0;
        bool hangingChunkTimedOut = false;
        QObject replyOwner;
        fakeFolder.setServerOverride([&](QNetworkAccessManager::Operation operation, const QNetworkRequest &request, QIODevice *outgoingData) -> QNetworkReply * {
            const auto requestPath = getFilePathFromUrl(request.url());
            if (operation != QNetworkAccessManager::PutOperation || request.rawHeader("OC-Chunked") != QByteArrayLiteral("1")) {
                return nullptr;
            }
            chunkPaths.append(requestPath);
            bool indexOk = false;
            const int chunkIndex = requestPath.section(QLatin1Char('-'), -1).toInt(&indexOk);
            if (!indexOk || chunkIndex < 0 || chunkIndex >= chunkCount || !outgoingData
                || !requestPath.startsWith(path + u"-chunking-"_s)) {
                invalidChunk = true;
                return new FakeErrorReply(operation, request, &replyOwner, 400);
            }
            uploadedIndexes.append(chunkIndex);
            if (!serverAssemblesChunks) {
                if (parallelChunks && chunkIndex == 1) {
                    // The first chunk returns its ETag while the second is still in flight.
                    auto hangingRequest = request;
                    hangingRequest.setTransferTimeout(0);
                    auto *reply = new FakeHangingReply(operation, hangingRequest, &replyOwner);
                    connect(reply, &QNetworkReply::finished, &replyOwner, [reply, &abortedChunks] {
                        if (reply->error() == QNetworkReply::OperationCanceledError) {
                            ++abortedChunks;
                        }
                    });
                    QTimer::singleShot(5000, reply, [reply, &hangingChunkTimedOut] {
                        if (!reply->isFinished()) {
                            hangingChunkTimedOut = true;
                            reply->abort();
                        }
                    });
                    return reply;
                }
                // The default fake server stores the suffixed chunk as an ordinary
                // file and returns a successful response with its own ETag.
                return nullptr;
            }

            const auto bytes = outgoingData->readAll();
            if (bytes != originalBytes.mid(chunkIndex * chunkSize, chunkSize)) {
                invalidChunk = true;
                return new FakeErrorReply(operation, request, &replyOwner, 400);
            }
            receivedChunks.insert(chunkIndex, bytes);
            auto *reply = new FakePayloadReply(operation, request, QByteArray(), &replyOwner);
            if (receivedChunks.size() == chunkCount) {
                QByteArray assembled;
                for (int index = 0; index < chunkCount; ++index) {
                    assembled.append(receivedChunks.value(index));
                }
                auto targetRequest = request;
                auto targetUrl = request.url();
                const auto urlPath = targetUrl.path();
                targetUrl.setPath(urlPath.left(urlPath.lastIndexOf(u"-chunking-"_s)));
                targetRequest.setUrl(targetUrl);
                const auto *remote = FakePutReply::perform(fakeFolder.remoteModifier(), targetRequest, assembled);
                if (!remote) {
                    invalidChunk = true;
                    return reply;
                }
                reply->setRawHeader("ETag", remote->etag);
                reply->setRawHeader("OC-ETag", remote->etag);
                reply->setRawHeader("OC-FileID", remote->fileId);
                reply->setRawHeader("X-OC-MTime", "accepted");
            }
            return reply;
        });

        ItemCompletedSpy completed(fakeFolder);
        const auto success = fakeFolder.syncOnce();
        fakeFolder.setServerOverride({});

        QVERIFY(!invalidChunk);
        QVERIFY(!hangingChunkTimedOut);
        QVERIFY(!chunkPaths.isEmpty());

        QFile localFile(fakeFolder.localPath() + path);
        QVERIFY(localFile.open(QIODevice::ReadOnly));
        QCOMPARE(localFile.readAll(), originalBytes);

        auto remoteState = fakeFolder.currentRemoteState();
        const auto *const remote = remoteState.find(path);
        QVERIFY(itemDidComplete(completed, path));
        const auto item = completed.findItem(path);
        QVERIFY(item);
        SyncJournalFileRecord record;
        QVERIFY(fakeFolder.syncJournal().getFileRecord(path, &record));

        if (!serverAssemblesChunks) {
            QCOMPARE(uploadedIndexes, parallelChunks ? (QList<int>{0, 1}) : QList<int>{0});
            QCOMPARE(abortedChunks, parallelChunks ? 1 : 0);
            QVERIFY(chunkPaths.constFirst().startsWith(path + u"-chunking-"_s));
            const auto *const firstChunk = remoteState.find(chunkPaths.constFirst());
            QVERIFY(firstChunk);
            QCOMPARE(firstChunk->size, qint64(chunkSize));
            QVERIFY(!remote);
            QCOMPARE(item->_status, SyncFileItem::NormalError);
            QCOMPARE(item->_errorString, u"The server acknowledged the upload before all chunks were sent."_s);
            QVERIFY(!success);
            QVERIFY(!record.isValid());
        } else {
            QCOMPARE(abortedChunks, 0);
            QCOMPARE(uploadedIndexes, resume ? QList<int>{resumeChunk} : (QList<int>{0, 1, 2}));
            if (resume) {
                QCOMPARE(chunkPaths, QStringList{QStringLiteral("%1-chunking-1240-3-%2").arg(path).arg(resumeChunk)});
            }
            QVERIFY(remote);
            QCOMPARE(remote->size, qint64(originalBytes.size()));
            QCOMPARE(item->_status, SyncFileItem::Success);
            QVERIFY(success);
            QVERIFY(record.isValid());
            QCOMPARE(record._fileSize, qint64(originalBytes.size()));
            QCOMPARE(record._etag, remote->etag);
        }
    }

    void testUploadWhileFileIsChanging()
    {
        // While files are still being copied/saved it is possible that the sync
        // engine discovers a new file while it's still being written to.
        // With a small enough file size during discovery the propagation will
        // be handled by a PropagateUploadFileV1 job.
        // This is fine as long as it stays at a small file size, otherwise its
        // implementation of the old chunking algorithm will be used.  That was
        // still available until Nextcloud 30, since then any chunked uploads
        // performed with the now-removed API will be finished right after the
        // first chunk was uploaded: with the old V1 chunking system the server
        // did not respond with an ETag until the final chunk was uploaded.
        // Since the removal the ETag is always present in the response, which
        // lead the client to believe that all chunks finished uploading, and
        // considers the upload to be done.

        FakeFolder fakeFolder{FileInfo{}};
        fakeFolder.syncEngine().account()->setCapabilities({ { "dav", QVariantMap{ {"chunking", "1.0"} } } });
        QVERIFY(fakeFolder.syncOnce());

        const auto changemePath = fakeFolder.localPath().append("/changeme");
        QFile changemeFile{changemePath};
        QVERIFY(changemeFile.open(QIODevice::WriteOnly | QIODevice::Unbuffered));
        QVERIFY(fakeFolder.localModifier().find("changeme").exists());
        QCOMPARE(changemeFile.write("AA"), 2);

        auto syncOptions = fakeFolder.syncEngine().syncOptions();
        syncOptions._initialChunkSize = 5_MiB;
        fakeFolder.syncEngine().setSyncOptions(syncOptions);

        // the file should be discovered with an initial size of 2 bytes
        // --> propagation is done by PropagateUploadFileV1
        QSignalSpy itemDiscoveredSpy(&fakeFolder.syncEngine(), &OCC::SyncEngine::itemDiscovered);
        fakeFolder.scheduleSync();
        fakeFolder.execUntilBeforePropagation();
        QCOMPARE(itemDiscoveredSpy.size(), 1);
        {
            const auto discoveredItem = itemDiscoveredSpy.takeFirst().takeFirst().value<OCC::SyncFileItemPtr>();
            QCOMPARE(discoveredItem->_size, 2);
        }

        // just before propagation starts, the file size changed!
        // the PropagateUploadFileV1 job would then try to upload the file in
        // chunks as it's now large enough to be chunked (25MiB).
        const QByteArray oneMegabyteOfScreaming = "A"_ba.repeated(1_MiB);
        for (auto i = 0; i < 25; i++) {
            changemeFile.write(oneMegabyteOfScreaming);
        }

        // finish the sync: the file should be reuploaded on the next sync run,
        // and nothing should have been uploaded
        ItemCompletedSpy itemCompleteSpy(fakeFolder);
        QVERIFY(!fakeFolder.execUntilFinished());
        QVERIFY(!itemDidCompleteSuccessfully(itemCompleteSpy, "changeme"));
        QCOMPARE(itemCompleteSpy.findItem("changeme")->_errorString, "Local file changed during sync.");
        QVERIFY(fakeFolder.syncEngine().isAnotherSyncNeeded());
        QCOMPARE(fakeFolder.currentRemoteState().children.size(), 0);

        // retry the sync again -- the file is still changing
        // this time as the file size is large enough the correct chunking
        // system from PropagateUploadFileNG would be used
        itemDiscoveredSpy.clear();
        itemCompleteSpy.clear();
        fakeFolder.scheduleSync();
        fakeFolder.execUntilBeforePropagation();
        QCOMPARE(itemDiscoveredSpy.size(), 1);
        {
            const auto discoveredItem = itemDiscoveredSpy.takeFirst().takeFirst().value<OCC::SyncFileItemPtr>();
            QCOMPARE(discoveredItem->_size, 25_MiB + 2);
        }
        for (auto i = 0; i < 25; i++) {
            changemeFile.write(oneMegabyteOfScreaming);
        }
        // and we fail again!
        QVERIFY(!fakeFolder.execUntilFinished());
        QVERIFY(!itemDidCompleteSuccessfully(itemCompleteSpy, "changeme"));
        QCOMPARE(itemCompleteSpy.findItem("changeme")->_errorString, "Local file changed during sync.");
        QVERIFY(fakeFolder.syncEngine().isAnotherSyncNeeded());
        QCOMPARE(fakeFolder.currentRemoteState().children.size(), 0);

        // the file is now complete, the next sync should work and result in the
        // same remote and local states.  again, still using the chunking from
        // the PropagateUploadFileNG job
        changemeFile.close();
        itemDiscoveredSpy.clear();
        itemCompleteSpy.clear();
        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(itemDiscoveredSpy.size(), 1);
        {
            const auto discoveredItem = itemDiscoveredSpy.takeFirst().takeFirst().value<OCC::SyncFileItemPtr>();
            QCOMPARE(discoveredItem->_size, 50_MiB + 2);
        }
        QVERIFY(itemDidCompleteSuccessfully(itemCompleteSpy, "changeme"));
        QVERIFY(!fakeFolder.syncEngine().isAnotherSyncNeeded());
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());
    }
};

QTEST_GUILESS_MAIN(TestSyncEngine)
#include "testsyncengine.moc"
