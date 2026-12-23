/*
 * SPDX-FileCopyrightText: 2022 Nextcloud GmbH and Nextcloud contributors
 * SPDX-FileCopyrightText: 2018 ownCloud GmbH
 * SPDX-License-Identifier: CC0-1.0
 *
 * This software is in the public domain, furnished "as is", without technical
 * support, and with no warranty, express or implied, as to its usefulness for
 * any purpose.
 */

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QtTest>
#include "syncenginetestutils.h"
#include <syncengine.h>

using namespace OCC;

SyncJournalFileRecord journalRecord(FakeFolder &folder, const QByteArray &path)
{
    SyncJournalFileRecord rec;
    [[maybe_unused]] const auto result = folder.syncJournal().getFileRecord(path, &rec);
    return rec;
}

class TestBlacklist : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        OCC::Logger::instance()->setLogFlush(true);
        OCC::Logger::instance()->setLogDebug(true);

        QStandardPaths::setTestModeEnabled(true);
    }

    void testChangedUploadSizeRetries_data()
    {
        QTest::addColumn<bool>("existing");
        QTest::newRow("new") << false;
        QTest::newRow("existing") << true;
    }

    void testChangedUploadSizeRetries()
    {
        QFETCH(bool, existing);
        FakeFolder fakeFolder{ FileInfo::A12_B12_C12_S12() };
        const QString changed = QStringLiteral("A/replaced");
        const QString unchanged = QStringLiteral("A/unchanged");
        auto &local = fakeFolder.localModifier();
        if (existing) {
            local.insert(changed, 32, 'A');
            local.insert(unchanged, 32, 'A');
            QVERIFY(fakeFolder.syncOnce());
            local.setContents(changed, 'B');
            local.setContents(unchanged, 'B');
        } else {
            local.insert(changed, 32, 'B');
            local.insert(unchanged, 32, 'B');
        }
        const auto timestamp = QDateTime::fromSecsSinceEpoch(1700000000);
        local.setModTime(changed, timestamp);
        local.setModTime(unchanged, timestamp);

        fakeFolder.serverErrorPaths().append(changed, 500);
        fakeFolder.serverErrorPaths().append(unchanged, 500);
        QVERIFY(!fakeFolder.syncOnce());
        const auto failed = fakeFolder.syncJournal().errorBlacklistEntry(changed);
        QVERIFY(failed.isValid());
        QCOMPARE(failed._lastTryUploadSize, 32);

        QFile replacement(QDir(fakeFolder.localPath()).filePath(changed));
        QVERIFY(replacement.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QByteArray payload(65, 'C');
        QCOMPARE(replacement.write(payload), payload.size());
        replacement.close();
        local.setModTime(changed, timestamp);
        QCOMPARE(QFileInfo(replacement).lastModified().toSecsSinceEpoch(), failed._lastTryModtime);

        fakeFolder.serverErrorPaths().clear();
        QStringList retriedPaths;
        QByteArray retriedPayload;
        fakeFolder.setServerOverride([&](QNetworkAccessManager::Operation operation, const QNetworkRequest &request, QIODevice *outgoingData) -> QNetworkReply * {
            if (operation == QNetworkAccessManager::PutOperation) {
                retriedPaths.append(request.url().path());
                if (outgoingData && request.url().path().endsWith(changed)) {
                    retriedPayload = outgoingData->peek(payload.size());
                }
            }
            return nullptr;
        });
        ItemCompletedSpy completeSpy(fakeFolder);
        QVERIFY(!fakeFolder.syncOnce()); // The unchanged control is still blocked.
        QCOMPARE(retriedPaths.size(), 1);
        QVERIFY(retriedPaths.constFirst().endsWith(changed));
        QCOMPARE(retriedPayload, payload);
        const auto retried = completeSpy.findItem(changed);
        QVERIFY(retried);
        QCOMPARE(retried->_status, SyncFileItem::Success);
        const auto current = fakeFolder.currentRemoteState().findRecursive(PathComponents(changed));
        QCOMPARE(current.size, payload.size());
        QCOMPARE(current.contentChar, 'C');
        QVERIFY(!fakeFolder.syncJournal().errorBlacklistEntry(changed).isValid());
        QCOMPARE(fakeFolder.syncJournal().errorBlacklistEntry(unchanged)._retryCount, 1);
    }

    void testLegacyBlacklistUploadSize()
    {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const auto databasePath = directory.filePath(QStringLiteral("journal.db"));
        {
            SqlDatabase legacy;
            QVERIFY(legacy.openOrCreateReadWrite(databasePath));
            SqlQuery query(legacy);
            query.prepare("CREATE TABLE blacklist (path TEXT PRIMARY KEY, lastTryEtag TEXT, lastTryModtime INTEGER, "
                          "retrycount INTEGER, errorstring TEXT, lastTryTime INTEGER, ignoreDuration INTEGER, "
                          "renameTarget TEXT, errorCategory INTEGER, requestId TEXT);");
            QVERIFY(query.exec());
            query.prepare("INSERT INTO blacklist (path, lastTryModtime, retrycount, lastTryTime) VALUES ('legacy', 42, 1, 100);");
            QVERIFY(query.exec());
        }
        {
            SyncJournalDb journal(databasePath);
            auto record = journal.errorBlacklistEntry(QStringLiteral("legacy"));
            QVERIFY(record.isValid());
            QCOMPARE(record._lastTryModtime, 42);
            QCOMPARE(record._lastTryUploadSize, -1);
            record._lastTryUploadSize = 0;
            journal.setErrorBlacklistEntry(record);
            QVERIFY(journal.commit(QStringLiteral("test blacklist size round trip")));
        }
        SyncJournalDb reopened(databasePath);
        const auto record = reopened.errorBlacklistEntry(QStringLiteral("legacy"));
        QVERIFY(record.isValid());
        QCOMPARE(record._lastTryModtime, 42);
        QCOMPARE(record._lastTryUploadSize, 0);
    }

    void testBlacklistBasic_data()
    {
        QTest::addColumn<bool>("remote");
        QTest::newRow("remote") << true;
        QTest::newRow("local") << false;
    }

    void testBlacklistBasic()
    {
        QFETCH(bool, remote);

        FakeFolder fakeFolder{ FileInfo::A12_B12_C12_S12() };
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());
        ItemCompletedSpy completeSpy(fakeFolder);

        auto &modifier = remote ? fakeFolder.remoteModifier() : static_cast<FileModifier&>(fakeFolder.localModifier());

        int counter = 0;
        const QByteArray testFileName = QByteArrayLiteral("A/new");
        QByteArray reqId;
        fakeFolder.setServerOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &req, QIODevice *) -> QNetworkReply * {
            if (req.url().path().endsWith(testFileName)) {
                reqId = req.rawHeader("X-Request-ID");
            }
            if (!remote && op == QNetworkAccessManager::PutOperation) {
                ++counter;
            }
            if (remote && op == QNetworkAccessManager::GetOperation) {
                ++counter;
            }
            return nullptr;
        });

        auto cleanup = [&]() {
            completeSpy.clear();
        };

        auto initialEtag = journalRecord(fakeFolder, "A")._etag;
        QVERIFY(!initialEtag.isEmpty());

        // The first sync and the download will fail - the item will be blacklisted
        modifier.insert(testFileName);
        fakeFolder.serverErrorPaths().append(testFileName, 500); // will be blacklisted
        QVERIFY(!fakeFolder.syncOnce());
        {
            auto it = completeSpy.findItem(testFileName);
            QVERIFY(it);
            QCOMPARE(it->_status, SyncFileItem::NormalError); // initial error visible
            QCOMPARE(it->_instruction, CSYNC_INSTRUCTION_NEW);

            auto entry = fakeFolder.syncJournal().errorBlacklistEntry(testFileName);
            QVERIFY(entry.isValid());
            QCOMPARE(entry._errorCategory, SyncJournalErrorBlacklistRecord::Normal);
            QCOMPARE(entry._retryCount, 1);
            QCOMPARE(counter, 1);
            QVERIFY(entry._ignoreDuration > 0);
            QCOMPARE(entry._requestId, reqId);

            if (remote) {
                QCOMPARE(journalRecord(fakeFolder, "A")._etag, initialEtag);
            }
        }
        cleanup();

        // Ignored during the second run - but soft errors are also errors
        QVERIFY(!fakeFolder.syncOnce());
        {
            auto it = completeSpy.findItem(testFileName);
            QVERIFY(it);
            QCOMPARE(it->_status, SyncFileItem::BlacklistedError);
            QCOMPARE(it->_instruction, CSYNC_INSTRUCTION_IGNORE); // no retry happened!

            auto entry = fakeFolder.syncJournal().errorBlacklistEntry(testFileName);
            QVERIFY(entry.isValid());
            QCOMPARE(entry._errorCategory, SyncJournalErrorBlacklistRecord::Normal);
            QCOMPARE(entry._retryCount, 1);
            QCOMPARE(counter, 1);
            QVERIFY(entry._ignoreDuration > 0);
            QCOMPARE(entry._requestId, reqId);

            if (remote) {
                QCOMPARE(journalRecord(fakeFolder, "A")._etag, initialEtag);
            }
        }
        cleanup();

        // Let's expire the blacklist entry to verify it gets retried
        {
            auto entry = fakeFolder.syncJournal().errorBlacklistEntry(testFileName);
            entry._ignoreDuration = 1;
            entry._lastTryTime -= 1;
            fakeFolder.syncJournal().setErrorBlacklistEntry(entry);
        }
        QVERIFY(!fakeFolder.syncOnce());
        {
            auto it = completeSpy.findItem(testFileName);
            QVERIFY(it);
            QCOMPARE(it->_status, SyncFileItem::BlacklistedError); // blacklisted as it's just a retry
            QCOMPARE(it->_instruction, CSYNC_INSTRUCTION_NEW); // retry!

            auto entry = fakeFolder.syncJournal().errorBlacklistEntry(testFileName);
            QVERIFY(entry.isValid());
            QCOMPARE(entry._errorCategory, SyncJournalErrorBlacklistRecord::Normal);
            QCOMPARE(entry._retryCount, 2);
            QCOMPARE(counter, 2);
            QVERIFY(entry._ignoreDuration > 0);
            QCOMPARE(entry._requestId, reqId);

            if (remote) {
                QCOMPARE(journalRecord(fakeFolder, "A")._etag, initialEtag);
            }
        }
        cleanup();

        // When the file changes a retry happens immediately
        modifier.appendByte(testFileName);
        QVERIFY(!fakeFolder.syncOnce());
        {
            auto it = completeSpy.findItem(testFileName);
            QVERIFY(it);
            QCOMPARE(it->_status, SyncFileItem::BlacklistedError);
            QCOMPARE(it->_instruction, CSYNC_INSTRUCTION_NEW); // retry!

            auto entry = fakeFolder.syncJournal().errorBlacklistEntry(testFileName);
            QVERIFY(entry.isValid());
            QCOMPARE(entry._errorCategory, SyncJournalErrorBlacklistRecord::Normal);
            QCOMPARE(entry._retryCount, 3);
            QCOMPARE(counter, 3);
            QVERIFY(entry._ignoreDuration > 0);
            QCOMPARE(entry._requestId, reqId);

            if (remote) {
                QCOMPARE(journalRecord(fakeFolder, "A")._etag, initialEtag);
            }
        }
        cleanup();

        // When the error goes away and the item is retried, the sync succeeds
        fakeFolder.serverErrorPaths().clear();
        {
            auto entry = fakeFolder.syncJournal().errorBlacklistEntry(testFileName);
            entry._ignoreDuration = 1;
            entry._lastTryTime -= 1;
            fakeFolder.syncJournal().setErrorBlacklistEntry(entry);
        }
        QVERIFY(fakeFolder.syncOnce());
        {
            auto it = completeSpy.findItem(testFileName);
            QVERIFY(it);
            QCOMPARE(it->_status, SyncFileItem::Success);
            QCOMPARE(it->_instruction, CSYNC_INSTRUCTION_NEW);

            auto entry = fakeFolder.syncJournal().errorBlacklistEntry(testFileName);
            QVERIFY(!entry.isValid());
            QCOMPARE(counter, 4);

            if (remote) {
                QCOMPARE(journalRecord(fakeFolder, "A")._etag, fakeFolder.currentRemoteState().find("A")->etag);
            }
        }
        cleanup();

        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());
    }

    void testUploadRetriesAfterRemoteQuotaError()
    {
        QObject replyOwner;
        FakeFolder fakeFolder{ FileInfo{} };
        const auto path = QStringLiteral("quota-blocked.txt");
        const QByteArray content(64, 'Q');
        fakeFolder.localModifier().insert(path, content.size(), 'Q');
        fakeFolder.localModifier().setModTime(path, QDateTime::currentDateTimeUtc().addDays(-1));
        const auto localPath = QDir(fakeFolder.localPath()).filePath(path);
        const auto readLocalFile = [&localPath]() {
            QFile file(localPath);
            return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
        };
        QCOMPARE(readLocalFile(), content);

        bool quotaExhausted = true;
        QList<QByteArray> putBodies;
        fakeFolder.setServerOverride([&](QNetworkAccessManager::Operation operation, const QNetworkRequest &request, QIODevice *outgoingData) -> QNetworkReply * {
            if (operation != QNetworkAccessManager::PutOperation || getFilePathFromUrl(request.url()) != path) {
                return nullptr;
            }
            // Observe the request without consuming the bytes read by the fake server.
            putBodies.append(outgoingData ? outgoingData->peek(content.size()) : QByteArray());
            if (quotaExhausted) {
                return new FakeErrorReply(operation, request, &replyOwner, 507);
            }
            return nullptr;
        });

        ItemCompletedSpy completed(fakeFolder);
        QVERIFY(!fakeFolder.syncOnce());
        QCOMPARE(putBodies, (QList<QByteArray>{ content }));
        const auto rejectedItem = completed.findItem(path);
        QVERIFY(rejectedItem);
        QCOMPARE(rejectedItem->_status, SyncFileItem::DetailError);
        QCOMPARE(rejectedItem->_httpErrorCode, 507);
        QCOMPARE(readLocalFile(), content);
        QVERIFY(!fakeFolder.remoteModifier().find(path));
        auto quotaError = fakeFolder.syncJournal().errorBlacklistEntry(path);
        QVERIFY(quotaError.isValid());
        QCOMPARE(quotaError._errorCategory, SyncJournalErrorBlacklistRecord::InsufficientRemoteStorage);
        QCOMPARE(quotaError._retryCount, 1);
        QVERIFY(quotaError._ignoreDuration > 0);

        // Space is available again. Let the existing backoff elapse without changing the file.
        quotaExhausted = false;
        quotaError._lastTryTime -= quotaError._ignoreDuration + 1;
        fakeFolder.syncJournal().setErrorBlacklistEntry(quotaError);
        completed.clear();

        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(putBodies, (QList<QByteArray>{ content, content }));
        const auto uploadedItem = completed.findItem(path);
        QVERIFY(uploadedItem);
        QCOMPARE(uploadedItem->_status, SyncFileItem::Success);
        const auto *remoteFile = fakeFolder.remoteModifier().find(path);
        QVERIFY(remoteFile);
        QCOMPARE(remoteFile->size, content.size());
        QCOMPARE(remoteFile->contentChar, content.at(0));
        QCOMPARE(readLocalFile(), content);
        SyncJournalFileRecord uploadedRecord;
        QVERIFY(fakeFolder.syncJournal().getFileRecord(path, &uploadedRecord));
        QVERIFY(uploadedRecord.isValid());
        QCOMPARE(uploadedRecord._etag, remoteFile->etag);
        QVERIFY(!fakeFolder.syncJournal().errorBlacklistEntry(path).isValid());
    }
};

QTEST_GUILESS_MAIN(TestBlacklist)
#include "testblacklist.moc"
