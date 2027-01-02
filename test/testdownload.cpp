/*
 * SPDX-FileCopyrightText: 2020 Nextcloud GmbH and Nextcloud contributors
 * SPDX-FileCopyrightText: 2019 ownCloud GmbH
 * SPDX-License-Identifier: CC0-1.0
 *
 * This software is in the public domain, furnished "as is", without technical
 * support, and with no warranty, express or implied, as to its usefulness for
 * any purpose.
 */

#include <QtTest>
#include <QBuffer>
#include <memory>
#include <propagatedownload.h>
#include <QScopeGuard>
#include <algorithm>
#include "syncenginetestutils.h"
#include <syncengine.h>
#include <owncloudpropagator.h>

using namespace OCC;
using namespace Qt::StringLiterals;

static constexpr qint64 stopAfter = 3'123'668;

/* A FakeGetReply that sends max 'fakeSize' bytes, but whose ContentLength has the correct size */
class BrokenFakeGetReply : public FakeGetReply
{
    Q_OBJECT
public:
    using FakeGetReply::FakeGetReply;
    int fakeSize = stopAfter;

    [[nodiscard]] qint64 bytesAvailable() const override
    {
        if (aborted) {
            return 0;
        }
        return std::min(size, fakeSize) + QIODevice::bytesAvailable(); // NOLINT: This is intended to simulate the brokenness
    }

    qint64 readData(char *data, qint64 maxlen) override
    {
        qint64 len = std::min(qint64{ fakeSize }, maxlen);
        std::fill_n(data, len, payload);
        size -= len;
        fakeSize -= len;
        return len;
    }
};


class InterruptedDownloadReply final : public FakeGetReply
{
public:
    InterruptedDownloadReply(FileInfo &remote, QNetworkAccessManager::Operation operation, const QNetworkRequest &request, QObject *parent,
        const QByteArray &content, qsizetype start, qsizetype end, bool disconnect, const QByteArray &etag = {})
        : FakeGetReply(remote, operation, request, parent, false)
        , _body(content.mid(start, end - start))
    {
        QMetaObject::invokeMethod(this, [this, start, end, total = content.size(), disconnect, etag] {
            if (!aborted && end > start) {
                setHeader(QNetworkRequest::ContentLengthHeader, start == 0 ? total : total - start);
                setAttribute(QNetworkRequest::HttpStatusCodeAttribute, start == 0 ? 200 : 206);
                setRawHeader("ETag", etag.isEmpty() ? fileInfo->etag : etag);
                if (start != 0) {
                    setRawHeader("Content-Range", "bytes " + QByteArray::number(start) + '-' + QByteArray::number(end - 1) + '/' + QByteArray::number(total));
                }
                Q_EMIT metaDataChanged();
                if (!aborted) {
                    Q_EMIT readyRead();
                }
            }
            if (disconnect && !aborted) {
                setError(RemoteHostClosedError, QStringLiteral("Remote host closed connection"));
                Q_EMIT errorOccurred(error());
            }
            setFinished(true);
            Q_EMIT finished();
        }, Qt::QueuedConnection);
    }

    [[nodiscard]] qint64 bytesAvailable() const override
    {
        return aborted ? 0 : _body.size() - _offset + QIODevice::bytesAvailable();
    }

    qint64 readData(char *data, qint64 maxlen) override
    {
        const auto length = std::min<qint64>(_body.size() - _offset, maxlen);
        std::copy_n(_body.constData() + _offset, length, data);
        _offset += length;
        return length;
    }

private:
    const QByteArray _body;
    qsizetype _offset = 0;
};

SyncFileItemPtr getItem(const QSignalSpy &spy, const QString &path)
{
    for (const QList<QVariant> &args : spy) {
        auto item = args[0].value<SyncFileItemPtr>();
        if (item->destination() == path) {
            return item;
        }
    }
    return {};
}

// SHA1 content checksum of a FakeFolder file filled with 'C'
constexpr auto contentCSha1Checksum = "SHA1:56900fb1d337cf7237ff766276b9c1e8ce507427";
constexpr auto syncTimeout = std::chrono::seconds(10);

/* Turns "A/a1" into a conflict whose local content matches the server checksum but whose
 * server mtime differs, so propagation only applies the server mtime to the local file. */
void makeA1ConflictWithMatchingChecksum(FakeFolder &fakeFolder)
{
    const auto serverMtime = QDateTime::fromSecsSinceEpoch(QDateTime::currentSecsSinceEpoch());
    fakeFolder.localModifier().setContents("A/a1", 'C');
    fakeFolder.localModifier().setModTime("A/a1", serverMtime.addDays(-1));
    fakeFolder.remoteModifier().setContents("A/a1", 'C');
    fakeFolder.remoteModifier().setModTime("A/a1", serverMtime);
    fakeFolder.remoteModifier().find("A/a1")->checksums = contentCSha1Checksum;
}

/* Runs one sync and aborts it if it has not finished within syncTimeout.
 * Returns whether the sync finished on its own. */
bool syncFinishesInTime(FakeFolder &fakeFolder)
{
    bool timedOut = false;
    QTimer watchdog;
    watchdog.setSingleShot(true);
    QObject::connect(&watchdog, &QTimer::timeout, &fakeFolder.syncEngine(), [&] {
        timedOut = true;
        fakeFolder.syncEngine().abort();
    });
    watchdog.start(syncTimeout);
    fakeFolder.syncOnce();
    return !timedOut;
}

class DownloadBufferPolicyReply : public FakeReply
{
public:
    explicit DownloadBufferPolicyReply(QObject *parent)
        : FakeReply(parent)
    {
        open(QIODevice::ReadOnly | QIODevice::Unbuffered);
    }

    void publishHeaders(int status, qint64 size)
    {
        setAttribute(QNetworkRequest::HttpStatusCodeAttribute, status);
        setHeader(QNetworkRequest::ContentLengthHeader, size);
        setRawHeader("ETag", "\"fixture-etag\"");
        Q_EMIT metaDataChanged();
    }

    void publishPayload(qint64 size)
    {
        _remaining = size;
        Q_EMIT readyRead();
    }

    void finish()
    {
        setFinished(true);
        Q_EMIT finished();
    }

    void abort() override
    {
        setError(QNetworkReply::OperationCanceledError, QStringLiteral("Cancelled"));
    }

    qint64 bytesAvailable() const override
    {
        return _remaining + QIODevice::bytesAvailable();
    }

protected:
    qint64 readData(char *data, qint64 maxlen) override
    {
        const auto count = qMin(_remaining, maxlen);
        std::fill_n(data, count, 'D');
        _remaining -= count;
        return count;
    }

private:
    qint64 _remaining = 0;
};

class TestDownload : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void testGetFileReadBufferFollowsBandwidthPolicy()
    {
        FakeFolder folder{FileInfo{}};
        QBuffer destination;
        QVERIFY(destination.open(QIODevice::WriteOnly));
        const std::unique_ptr<GETFileJob> job(new GETFileJob(folder.account(), QStringLiteral("file"), &destination, {}, {}, 0));
        QSignalSpy finished(job.get(), &GETFileJob::finishedSignal);
        const auto reply = new DownloadBufferPolicyReply(job.get());
        job->setReply(reply);
        job->newReplyHook(reply);

        QCOMPARE(reply->readBufferSize(), qint64(64 * 1024));
        job->setBandwidthLimited(true);
        QCOMPARE(reply->readBufferSize(), qint64(16 * 1024));
        job->setBandwidthLimited(false);
        QCOMPARE(reply->readBufferSize(), qint64(64 * 1024));
        job->setChoked(true);
        QCOMPARE(reply->readBufferSize(), qint64(16 * 1024));
        job->setChoked(false);
        QCOMPARE(reply->readBufferSize(), qint64(64 * 1024));

        constexpr qint64 payloadSize = 20 * 1024;
        reply->publishHeaders(200, payloadSize);
        QCOMPARE(reply->readBufferSize(), qint64(64 * 1024));
        job->setBandwidthLimited(true);
        QCOMPARE(reply->readBufferSize(), qint64(16 * 1024));
        job->giveBandwidthQuota(4096);
        reply->publishPayload(payloadSize);
        QCOMPARE(destination.size(), qint64(4096));
        job->setChoked(true);
        job->giveBandwidthQuota(2048);
        QVERIFY(QMetaObject::invokeMethod(job.get(), "slotReadyRead", Qt::DirectConnection));
        QCOMPARE(destination.size(), qint64(4096));
        job->setChoked(false);
        QVERIFY(QMetaObject::invokeMethod(job.get(), "slotReadyRead", Qt::DirectConnection));
        QCOMPARE(destination.size(), qint64(6144));

        // Finishing with buffered data and no quota must not complete early.
        reply->finish();
        QCOMPARE(finished.count(), 0);
        job->setBandwidthLimited(false);
        QCOMPARE(reply->readBufferSize(), qint64(64 * 1024));
        QVERIFY(QMetaObject::invokeMethod(job.get(), "slotReadyRead", Qt::DirectConnection));
        QCOMPARE(finished.count(), 1);
        QCOMPARE(destination.data(), QByteArray(payloadSize, 'D'));
    }

    void testGetFileReadBufferPreservesErrorAndReplacementPolicy()
    {
        FakeFolder folder{FileInfo{}};
        QBuffer destination;
        QVERIFY(destination.open(QIODevice::WriteOnly));
        GETFileJob job(folder.account(), QStringLiteral("file"), &destination, {}, {}, 0);
        const auto errorReply = new DownloadBufferPolicyReply(&job);
        job.setReply(errorReply);
        job.newReplyHook(errorReply);
        errorReply->publishHeaders(503, 1);
        QCOMPARE(errorReply->readBufferSize(), qint64(0));
        job.setBandwidthLimited(true);
        QCOMPARE(errorReply->readBufferSize(), qint64(0));
        errorReply->publishPayload(1);
        QVERIFY(destination.data().isEmpty());

        // A fresh reply uses the current policy, not the preceding error's limit.
        const auto nextReply = new DownloadBufferPolicyReply(&job);
        job.setReply(nextReply);
        job.newReplyHook(nextReply);
        QCOMPARE(nextReply->readBufferSize(), qint64(16 * 1024));
        nextReply->publishHeaders(200, 1);
        QCOMPARE(nextReply->readBufferSize(), qint64(16 * 1024));
        job.setBandwidthLimited(false);
        QCOMPARE(nextReply->readBufferSize(), qint64(64 * 1024));
        nextReply->publishPayload(1);
        QCOMPARE(destination.data(), QByteArray("D"));
    }

    void initTestCase()
    {
        OCC::Logger::instance()->setLogFlush(true);
        OCC::Logger::instance()->setLogDebug(true);

        QStandardPaths::setTestModeEnabled(true);
    }

    void testCompleteResumeChecksCurrentContent_data()
    {
        QTest::addColumn<bool>("matchesChecksum");
        QTest::addColumn<bool>("hasChecksum");
        QTest::newRow("matching checksum") << true << true;
        QTest::newRow("mismatching checksum") << false << true;
        QTest::newRow("missing checksum") << false << false;
    }

    void testCompleteResumeChecksCurrentContent()
    {
        QFETCH(bool, matchesChecksum);
        QFETCH(bool, hasChecksum);
        const auto path = u"complete-resume"_s;
        const QByteArray originalBytes(4, 'A');
        const QByteArray remoteBytes(4, 'C');
        const QByteArray wrongBytes(4, 'X');
        const auto originalTime = QDateTime::fromSecsSinceEpoch(QDateTime::currentSecsSinceEpoch()).addDays(-2);
        QObject replyOwner;
        FakeFolder fakeFolder{FileInfo{}};
        auto &engine = fakeFolder.syncEngine();
        engine.setIgnoreHiddenFiles(true);
        auto &remote = fakeFolder.remoteModifier();
        auto &journal = fakeFolder.syncJournal();

        remote.insert(path, originalBytes.size(), 'A');
        remote.setModTime(path, originalTime);
        QVERIFY(fakeFolder.syncOnce());

        const QDir localDirectory(fakeFolder.localPath());
        const auto localPath = localDirectory.filePath(path);
        const auto readLocalBytes = [localPath] {
            QFile file(localPath);
            return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
        };
        QCOMPARE(readLocalBytes(), originalBytes);
        SyncJournalFileRecord originalRecord;
        QVERIFY(journal.getFileRecord(path, &originalRecord));
        QVERIFY(originalRecord.isValid());

        remote.setContents(path, 'C');
        remote.setModTime(path, originalTime.addDays(1));
        auto *remoteFile = remote.find(path);
        QVERIFY(remoteFile);
        const QByteArray expectedChecksum = hasChecksum ? QByteArray(contentCSha1Checksum) : QByteArray();
        remoteFile->checksums = expectedChecksum;
        const auto currentEtag = remoteFile->etag;
        QVERIFY(!currentEtag.isEmpty());
        QVERIFY(currentEtag != originalRecord._etag);
        QCOMPARE(remoteFile->size, qint64(remoteBytes.size()));

        // Model a complete temporary file left before successful transmission validation.
        // All rows have the same current ETag and length, but vary the contents and checksum availability.
        SyncJournalDb::DownloadInfo info;
        info._tmpfile = u".complete-resume.~resume"_s;
        info._etag = currentEtag;
        info._valid = true;
        QFile temp(localDirectory.filePath(info._tmpfile));
        QVERIFY(temp.open(QIODevice::WriteOnly));
        QCOMPARE(temp.write(matchesChecksum ? remoteBytes : wrongBytes), qint64(remoteBytes.size()));
        temp.close();
        journal.setDownloadInfo(path, info);
        journal.commit("seed complete download");
        QCOMPARE(temp.size(), qint64(remoteBytes.size()));

        QByteArray discoveredChecksum;
        qint64 discoveredSize = -1;
        QObject observationContext;
        connect(&engine, &SyncEngine::aboutToPropagate, &observationContext, [&](const SyncFileItemVector &items) {
            for (const auto &item : items) {
                if (item->destination() == path && item->_direction == SyncFileItem::Down && item->_instruction == CSYNC_INSTRUCTION_SYNC) {
                    discoveredChecksum = item->_checksumHeader;
                    discoveredSize = item->_size;
                }
            }
        });

        QList<QByteArray> requestedRanges;
        int uploads = 0;
        bool preservedBeforeGet = true;
        const auto clearOverride = qScopeGuard([&fakeFolder] { fakeFolder.setServerOverride({}); });
        fakeFolder.setServerOverride([&](QNetworkAccessManager::Operation operation, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (getFilePathFromUrl(request.url()) != path) {
                return nullptr;
            }
            if (operation == QNetworkAccessManager::PutOperation) {
                ++uploads;
            } else if (operation == QNetworkAccessManager::GetOperation) {
                preservedBeforeGet = preservedBeforeGet && readLocalBytes() == originalBytes;
                requestedRanges.append(request.rawHeader("Range"));
                auto *reply = new FakeGetReply(remote, operation, request, &replyOwner);
                if (hasChecksum) {
                    reply->setRawHeader("OC-Checksum", expectedChecksum);
                }
                return reply;
            }
            return nullptr;
        });

        QSignalSpy finished(&engine, &SyncEngine::finished);
        QVERIFY(syncFinishesInTime(fakeFolder));
        QCOMPARE(finished.count(), 1);
        QCOMPARE(discoveredChecksum, expectedChecksum);
        QCOMPARE(discoveredSize, qint64(remoteBytes.size()));

        // A complete retained temp has no durable validation receipt, even if its bytes match.
        QVERIFY(finished.first().first().toBool());
        QCOMPARE(readLocalBytes(), remoteBytes);
        QCOMPARE(uploads, 0);
        QVERIFY(preservedBeforeGet);
        QCOMPARE(requestedRanges.size(), 1);
        QVERIFY(requestedRanges.first().isEmpty());
        SyncJournalFileRecord updatedRecord;
        QVERIFY(journal.getFileRecord(path, &updatedRecord));
        QVERIFY(updatedRecord.isValid());
        QCOMPARE(updatedRecord._etag, currentEtag);
        QCOMPARE(updatedRecord._fileSize, qint64(remoteBytes.size()));
    }

    void testResume()
    {
        FakeFolder fakeFolder{ FileInfo::A12_B12_C12_S12() };
        fakeFolder.syncEngine().setIgnoreHiddenFiles(true);
        QSignalSpy completeSpy(&fakeFolder.syncEngine(), &OCC::SyncEngine::itemCompleted);
        auto size = 30 * 1000 * 1000;
        fakeFolder.remoteModifier().insert("A/a0", size);

        // First, download only the first 3 MB of the file
        fakeFolder.setServerOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (op == QNetworkAccessManager::GetOperation && request.url().path().endsWith("A/a0")) {
                return new BrokenFakeGetReply(fakeFolder.remoteModifier(), op, request, this);
            }
            return nullptr;
        });

        QVERIFY(!fakeFolder.syncOnce()); // The sync must fail because not all the file was downloaded
        QCOMPARE(getItem(completeSpy, "A/a0")->_status, SyncFileItem::SoftError);
        QCOMPARE(getItem(completeSpy, "A/a0")->_errorString, QStringLiteral("The file could not be downloaded completely."));
        QVERIFY(fakeFolder.syncEngine().isAnotherSyncNeeded());

        // Now, we need to restart, this time, it should resume.
        QByteArray ranges;
        fakeFolder.setServerOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (op == QNetworkAccessManager::GetOperation && request.url().path().endsWith("A/a0")) {
                ranges = request.rawHeader("Range");
            }
            return nullptr;
        });
        QVERIFY(fakeFolder.syncOnce()); // now this succeeds
        QCOMPARE(ranges, QByteArray("bytes=" + QByteArray::number(stopAfter) + "-"));
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());
    }

    void testResumeRejectsChangedEtagBeforeDownloadingNewVersion()
    {
        QObject replyOwner;
        FakeFolder fakeFolder{ FileInfo{} };
        const auto path = u"changing-file"_s;
        constexpr auto fileSize = qsizetype{ 256 };
        constexpr auto prefixSize = qsizetype{ 17 };
        const QByteArray originalContent(fileSize, 'A');
        const QByteArray replacementContent(fileSize, 'B');
        const auto replacementEtag = "resume-test-v2"_ba;
        fakeFolder.remoteModifier().insert(path, fileSize, 'A');
        const auto originalEtag = fakeFolder.remoteModifier().find(path)->etag;
        QVERIFY(!originalEtag.isEmpty());
        QVERIFY(originalEtag != replacementEtag);

        QSignalSpy completed(&fakeFolder.syncEngine(), &SyncEngine::itemCompleted);
        QList<QByteArray> requestedRanges;
        fakeFolder.setServerOverride([&](QNetworkAccessManager::Operation operation, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (operation != QNetworkAccessManager::GetOperation || getFilePathFromUrl(request.url()) != path) {
                return nullptr;
            }
            requestedRanges.append(request.rawHeader("Range"));
            if (requestedRanges.size() == 1) {
                auto *reply = new BrokenFakeGetReply(fakeFolder.remoteModifier(), operation, request, &replyOwner);
                reply->fakeSize = prefixSize;
                return reply;
            }
            if (requestedRanges.size() == 2) {
                // The Range request sees a newer version than the preceding directory listing.
                return new InterruptedDownloadReply(fakeFolder.remoteModifier(), operation, request, &replyOwner,
                    replacementContent, prefixSize, fileSize, false, replacementEtag);
            }
            return nullptr;
        });

        QVERIFY(!fakeFolder.syncOnce());
        QCOMPARE(requestedRanges, (QList<QByteArray>{ QByteArray() }));
        const auto incompleteItem = getItem(completed, path);
        QVERIFY(incompleteItem);
        QCOMPARE(incompleteItem->_status, SyncFileItem::SoftError);
        const auto partialInfo = fakeFolder.syncJournal().getDownloadInfo(path);
        QVERIFY(partialInfo._valid);
        QCOMPARE(partialInfo._etag, originalEtag);
        const QDir localDirectory(fakeFolder.localPath());
        const auto localPath = localDirectory.filePath(path);
        const auto partialPath = localDirectory.filePath(partialInfo._tmpfile);
        {
            QFile partial(partialPath);
            QVERIFY(partial.open(QIODevice::ReadOnly));
            QCOMPARE(partial.readAll(), originalContent.first(prefixSize));
        }
        QVERIFY(!QFile::exists(localPath));

        completed.clear();
        QVERIFY(!fakeFolder.syncOnce());
        QCOMPARE(requestedRanges, (QList<QByteArray>{ QByteArray(), "bytes=" + QByteArray::number(prefixSize) + '-' }));
        QCOMPARE(completed.count(), 1);
        const auto rejectedItem = getItem(completed, path);
        QVERIFY(rejectedItem);
        QCOMPARE(rejectedItem->_status, SyncFileItem::BlacklistedError);
        QCOMPARE(rejectedItem->_errorString, u"We received a different E-Tag for resuming. Retrying next time."_s);
        QCOMPARE(fakeFolder.remoteModifier().find(path)->etag, originalEtag);
        const auto blacklistEntry = fakeFolder.syncJournal().errorBlacklistEntry(path);
        QVERIFY(blacklistEntry.isValid());
        QCOMPARE(blacklistEntry._lastTryEtag, originalEtag);
        QVERIFY(blacklistEntry._ignoreDuration > 0);
        const auto retainedInfo = fakeFolder.syncJournal().getDownloadInfo(path);
        QVERIFY(retainedInfo._valid);
        QCOMPARE(retainedInfo._etag, partialInfo._etag);
        QCOMPARE(retainedInfo._tmpfile, partialInfo._tmpfile);
        QCOMPARE(retainedInfo._errorCount, partialInfo._errorCount);
        {
            QFile partial(partialPath);
            QVERIFY(partial.open(QIODevice::ReadOnly));
            QCOMPARE(partial.readAll(), originalContent.first(prefixSize));
        }
        QVERIFY(!QFile::exists(localPath));

        // Let discovery see the same new version that rejected the Range request.
        fakeFolder.remoteModifier().setContents(path, 'B');
        fakeFolder.remoteModifier().find(path)->etag = replacementEtag;
        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(requestedRanges, (QList<QByteArray>{ QByteArray(), "bytes=" + QByteArray::number(prefixSize) + '-', QByteArray() }));
        QFile finalFile(localPath);
        QVERIFY(finalFile.open(QIODevice::ReadOnly));
        QCOMPARE(finalFile.readAll(), replacementContent);
    }

    void testLocalEditDuringDownloadPreservesExistingFile()
    {
        const auto path = u"existing-file"_s;
        const QByteArray originalBytes(64, 'A');
        const QByteArray remoteBytes(64, 'B');
        const QByteArray localEdit("D");
        QList<QByteArray> ranges;
        bool appended = false;
        FakeFolder fakeFolder{ FileInfo{} };
        const auto initialTime = QDateTime::currentDateTimeUtc().addDays(-2);
        fakeFolder.remoteModifier().insert(path, originalBytes.size(), 'A');
        fakeFolder.remoteModifier().setModTime(path, initialTime);
        QVERIFY(fakeFolder.syncOnce());

        const QDir localDirectory(fakeFolder.localPath());
        const auto localPath = localDirectory.filePath(path);
        const auto readBytes = [](const QString &filePath) {
            QFile file(filePath);
            return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
        };
        QCOMPARE(readBytes(localPath), originalBytes);
        SyncJournalFileRecord originalRecord;
        QVERIFY(fakeFolder.syncJournal().getFileRecord(path, &originalRecord));
        QVERIFY(originalRecord.isValid());
        QVERIFY(!originalRecord._etag.isEmpty());

        fakeFolder.remoteModifier().setContents(path, 'B');
        fakeFolder.remoteModifier().setModTime(path, initialTime.addDays(1));
        const auto remoteEtag = fakeFolder.remoteModifier().find(path)->etag;
        QVERIFY(remoteEtag != originalRecord._etag);

        int scheduledDownloads = 0;
        QObject observationContext;
        auto &engine = fakeFolder.syncEngine();
        connect(&engine, &SyncEngine::aboutToPropagate, &observationContext, [&](const SyncFileItemVector &items) {
            for (const auto &item : items) {
                if (item->destination() == path && item->_direction == SyncFileItem::Down && item->_instruction == CSYNC_INSTRUCTION_SYNC) {
                    ++scheduledDownloads;
                }
            }
        });
        QSignalSpy completed(&engine, &SyncEngine::itemCompleted);
        QSignalSpy finished(&engine, &SyncEngine::finished);
        fakeFolder.setServerOverride([&, localPath](QNetworkAccessManager::Operation operation, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (operation == QNetworkAccessManager::GetOperation && getFilePathFromUrl(request.url()) == path) {
                ranges.append(request.rawHeader("Range"));
                if (ranges.size() == 1) {
                    // Discovery already recorded the original local state, but the GET has not delivered its body.
                    QFile file(localPath);
                    appended = file.open(QIODevice::Append) && file.write(localEdit) == localEdit.size() && file.flush();
                }
            }
            return nullptr;
        });

        QVERIFY(syncFinishesInTime(fakeFolder));
        QVERIFY(appended);
        QCOMPARE(scheduledDownloads, 1);
        QCOMPARE(ranges, (QList<QByteArray>{ QByteArray() }));
        QCOMPARE(completed.count(), 1);
        const auto item = getItem(completed, path);
        QVERIFY(item);
        QCOMPARE(item->_status, SyncFileItem::SoftError);
        QCOMPARE(item->_errorString, u"File has changed since discovery"_s);
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.first().first().toBool(), false);
        QCOMPARE(engine.isAnotherSyncNeeded(), ImmediateFollowUp);

        QCOMPARE(readBytes(localPath), originalBytes + localEdit);
        SyncJournalFileRecord retainedRecord;
        QVERIFY(fakeFolder.syncJournal().getFileRecord(path, &retainedRecord));
        QVERIFY(retainedRecord.isValid());
        QCOMPARE(retainedRecord._etag, originalRecord._etag);
        const auto staged = fakeFolder.syncJournal().getDownloadInfo(path);
        QVERIFY(staged._valid);
        QVERIFY(!staged._tmpfile.isEmpty());
        QCOMPARE(staged._etag, remoteEtag);
        QCOMPARE(readBytes(localDirectory.filePath(staged._tmpfile)), remoteBytes);
    }

    void testRestoredRemoteVersionKeepsActualJournalSize()
    {
        class RestoredVersionReply : public FakeGetReply
        {
        public:
            RestoredVersionReply(FileInfo &remote, QNetworkAccessManager::Operation operation, const QNetworkRequest &request,
                QObject *parent, const QDateTime &modTime)
                : FakeGetReply(remote, operation, request, parent)
            {
                setHeader(QNetworkRequest::LastModifiedHeader, modTime);
                setRawHeader("OC-Checksum", contentCSha1Checksum);
            }
        };

        const auto path = u"restored-file"_s;
        const QByteArray originalBytes(4, 'C');
        const auto originalMtime = QDateTime::fromSecsSinceEpoch(QDateTime::currentSecsSinceEpoch()).addDays(-2);
        QObject replyOwner;
        FakeFolder fakeFolder{FileInfo{}};
        auto &remote = fakeFolder.remoteModifier();
        remote.insert(path, originalBytes.size(), 'C');
        remote.setModTime(path, originalMtime);
        QVERIFY(fakeFolder.syncOnce());

        SyncJournalFileRecord originalRecord;
        QVERIFY(fakeFolder.syncJournal().getFileRecord(path, &originalRecord));
        QVERIFY(originalRecord.isValid());
        QCOMPARE(originalRecord._fileSize, qint64(originalBytes.size()));

        remote.appendByte(path);
        remote.setModTime(path, originalMtime.addDays(1));
        const auto listedEtag = remote.find(path)->etag;
        const auto listedSize = remote.find(path)->size;
        QVERIFY(listedEtag != originalRecord._etag);
        QVERIFY(listedSize != originalRecord._fileSize);

        int downloads = 0;
        QByteArray requestedRange;
        QByteArray restoredEtag;
        fakeFolder.setServerOverride([&](QNetworkAccessManager::Operation operation, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (operation != QNetworkAccessManager::GetOperation || getFilePathFromUrl(request.url()) != path) {
                return nullptr;
            }
            ++downloads;
            requestedRange = request.rawHeader("Range");
            // Discovery listed a larger version. Restore the old contents before answering the GET.
            remote.setModTime(path, originalMtime);
            auto *restored = remote.find(path);
            restored->size = originalBytes.size();
            restoredEtag = restored->etag;
            return new RestoredVersionReply(remote, operation, request, &replyOwner, originalMtime);
        });

        qint64 scheduledSize = -1;
        QObject observationContext;
        auto &engine = fakeFolder.syncEngine();
        connect(&engine, &SyncEngine::aboutToPropagate, &observationContext, [&](const SyncFileItemVector &items) {
            for (const auto &item : items) {
                if (item->destination() == path && item->_direction == SyncFileItem::Down && item->_instruction == CSYNC_INSTRUCTION_SYNC) {
                    scheduledSize = item->_size;
                }
            }
        });
        QSignalSpy completed(&engine, &SyncEngine::itemCompleted);
        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(scheduledSize, listedSize);
        QCOMPARE(downloads, 1);
        QVERIFY(requestedRange.isEmpty());
        QVERIFY(restoredEtag != listedEtag);
        QVERIFY(restoredEtag != originalRecord._etag);

        const auto item = getItem(completed, path);
        QVERIFY(item);
        QCOMPARE(item->_status, SyncFileItem::Success);
        QCOMPARE(item->_checksumHeader, QByteArray(contentCSha1Checksum));

        QFile localFile(QDir(fakeFolder.localPath()).filePath(path));
        QVERIFY(localFile.open(QIODevice::ReadOnly));
        QCOMPARE(localFile.readAll(), originalBytes);

        SyncJournalFileRecord restoredRecord;
        QVERIFY(fakeFolder.syncJournal().getFileRecord(path, &restoredRecord));
        QVERIFY(restoredRecord.isValid());
        QCOMPARE(restoredRecord._etag, restoredEtag);
        QCOMPARE(restoredRecord._modtime, originalRecord._modtime);
        QCOMPARE(restoredRecord._fileSize, qint64(originalBytes.size()));
    }

    void testRetryAfterRemoteHostClosed_data()
    {
        QTest::addColumn<bool>("afterBody");
        QTest::newRow("before headers") << false;
        QTest::newRow("after partial body") << true;
    }

    void testRetryAfterRemoteHostClosed()
    {
        QFETCH(bool, afterBody);
        FakeFolder fakeFolder{ FileInfo::A12_B12_C12_S12() };
        fakeFolder.syncEngine().setIgnoreHiddenFiles(true);
        const auto path = QStringLiteral("A/interrupted");
        const QByteArray content("the initial bytes | then the different remainder");
        const auto prefixSize = qsizetype{ 17 };
        fakeFolder.remoteModifier().insert(path, content.size());

        QList<QByteArray> requestedRanges;
        fakeFolder.setServerOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (op != QNetworkAccessManager::GetOperation || getFilePathFromUrl(request.url()) != path) {
                return nullptr;
            }
            requestedRanges.append(request.rawHeader("Range"));
            if (requestedRanges.size() == 1) {
                return new InterruptedDownloadReply(fakeFolder.remoteModifier(), op, request, this, content, 0,
                    afterBody ? prefixSize : 0, true);
            }
            const auto start = requestedRanges.last().isEmpty() ? 0 : prefixSize;
            return new InterruptedDownloadReply(fakeFolder.remoteModifier(), op, request, this, content, start, content.size(), false);
        });

        QVERIFY(syncFinishesInTime(fakeFolder));
        if (afterBody) {
            // Unlike a close before headers, the partial reply must not be replayed in this sync.
            QCOMPARE(requestedRanges, (QList<QByteArray>{ QByteArray() }));
            QVERIFY(!QFile::exists(QDir(fakeFolder.localPath()).filePath(path)));
            const auto info = fakeFolder.syncJournal().getDownloadInfo(path);
            QVERIFY(info._valid);
            QFile partial(QDir(fakeFolder.localPath()).filePath(info._tmpfile));
            QVERIFY(partial.open(QIODevice::ReadOnly));
            QCOMPARE(partial.readAll(), content.first(prefixSize));
            partial.close();

            // Simulate the user immediately retrying, rather than waiting out any error backoff.
            fakeFolder.syncJournal().wipeErrorBlacklistEntry(path);
            QVERIFY(syncFinishesInTime(fakeFolder));
            QCOMPARE(requestedRanges, (QList<QByteArray>{ QByteArray(), "bytes=" + QByteArray::number(prefixSize) + '-' }));
        } else {
            QCOMPARE(requestedRanges, (QList<QByteArray>{ QByteArray(), QByteArray() }));
        }

        QFile downloaded(QDir(fakeFolder.localPath()).filePath(path));
        QVERIFY(downloaded.open(QIODevice::ReadOnly));
        QCOMPARE(downloaded.readAll(), content);
    }

    void testErrorMessage () {
        // This test's main goal is to test that the error string from the server is shown in the UI

        FakeFolder fakeFolder{FileInfo::A12_B12_C12_S12()};
        fakeFolder.syncEngine().setIgnoreHiddenFiles(true);
        QSignalSpy completeSpy(&fakeFolder.syncEngine(), &OCC::SyncEngine::itemCompleted);
        auto size = 3'500'000;
        fakeFolder.remoteModifier().insert("A/broken", size);

        QByteArray serverMessage = "The file was not downloaded because the tests wants so!";

        // First, download only the first 3 MB of the file
        fakeFolder.setServerOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (op == QNetworkAccessManager::GetOperation && request.url().path().endsWith("A/broken")) {
                return new FakeErrorReply(op, request, this, 400,
                    "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
                    "<d:error xmlns:d=\"DAV:\" xmlns:s=\"http://sabredav.org/ns\">\n"
                    "<s:exception>Sabre\\DAV\\Exception\\Forbidden</s:exception>\n"
                    "<s:message>"+serverMessage+"</s:message>\n"
                    "</d:error>");
            }
            return nullptr;
        });

        bool timedOut = false;
        QTimer::singleShot(10000, &fakeFolder.syncEngine(), [&]() { timedOut = true; fakeFolder.syncEngine().abort(); });
        QVERIFY(!fakeFolder.syncOnce());  // Fail because A/broken
        QVERIFY(!timedOut);
        QCOMPARE(getItem(completeSpy, "A/broken")->_status, SyncFileItem::NormalError);
        QVERIFY(getItem(completeSpy, "A/broken")->_errorString.contains(serverMessage));
    }

    void serverMaintenence() {
        // Server in maintenance must abort the sync.

        FakeFolder fakeFolder{FileInfo::A12_B12_C12_S12()};
        fakeFolder.remoteModifier().insert("A/broken");
        fakeFolder.setServerOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (op == QNetworkAccessManager::GetOperation) {
                return new FakeErrorReply(op, request, this, 503,
                    "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
                    "<d:error xmlns:d=\"DAV:\" xmlns:s=\"http://sabredav.org/ns\">\n"
                    "<s:exception>Sabre\\DAV\\Exception\\ServiceUnavailable</s:exception>\n"
                    "<s:message>System in maintenance mode.</s:message>\n"
                    "</d:error>");
            }
            return nullptr;
        });

        QSignalSpy completeSpy(&fakeFolder.syncEngine(), &SyncEngine::itemCompleted);
        QVERIFY(!fakeFolder.syncOnce()); // Fail because A/broken
        // FatalError means the sync was aborted, which is what we want
        QCOMPARE(getItem(completeSpy, "A/broken")->_status, SyncFileItem::FatalError);
        QVERIFY(getItem(completeSpy, "A/broken")->_errorString.contains("System in maintenance mode"));
    }

    void testMoveFailsInAConflict() {
#ifdef Q_OS_WIN
        QSKIP("Not run on windows because permission on directory does not do what is expected");
#endif
        // Test for https://github.com/owncloud/client/issues/7015
        // We want to test the case in which the renaming of the original to the conflict file succeeds,
        // but renaming the temporary file fails.
        // This tests uses the fact that a "touchedFile" notification will be sent at the right moment.
        // Note that there will be first a notification on the file and the conflict file before.

        FakeFolder fakeFolder{ FileInfo::A12_B12_C12_S12() };
        fakeFolder.syncEngine().setIgnoreHiddenFiles(true);
        fakeFolder.remoteModifier().setContents("A/a1", 'A');
        fakeFolder.localModifier().setContents("A/a1", 'B');

        bool propConnected = false;
        QString conflictFile;
        auto transProgress = connect(&fakeFolder.syncEngine(), &SyncEngine::transmissionProgress,
                                     [&](const ProgressInfo &pi) {
            auto propagator = fakeFolder.syncEngine().getPropagator();
            if (pi.status() != ProgressInfo::Propagation || propConnected || !propagator) {
                return;
            }
            propConnected = true;
            connect(propagator.data(), &OwncloudPropagator::touchedFile, [&](const QString &s) {
                if (s.contains("conflicted copy")) {
                    QCOMPARE(conflictFile, QString());
                    conflictFile = s;
                    return;
                }
                if (!conflictFile.isEmpty()) {
                    // Check that the temporary file is still there
                    QCOMPARE(QDir(fakeFolder.localPath() + "A/").entryList({"*.~*"}, QDir::Files | QDir::Hidden).count(), 1);
                    // Set the permission to read only on the folder, so the rename of the temporary file will fail
                    QFile(fakeFolder.localPath() + "A/").setPermissions(QFile::Permissions(0x5555));
                }
            });
        });

        QVERIFY(!fakeFolder.syncOnce()); // The sync must fail because the rename failed
        QVERIFY(!conflictFile.isEmpty());

        // restore permissions
        QFile(fakeFolder.localPath() + "A/").setPermissions(QFile::Permissions(0x7777));

        QObject::disconnect(transProgress);
        fakeFolder.setServerOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &, QIODevice *) -> QNetworkReply * {
            if (op == QNetworkAccessManager::GetOperation) {
                QTest::qFail("There shouldn't be any download", __FILE__, __LINE__);
            }
            return nullptr;
        });
        QVERIFY(fakeFolder.syncOnce());

        // The a1 file is still tere and have the right content
        QVERIFY(fakeFolder.currentRemoteState().find("A/a1"));
        QCOMPARE(fakeFolder.currentRemoteState().find("A/a1")->contentChar, 'A');

        QVERIFY(QFile::remove(conflictFile)); // So the comparison succeeds;
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());
    }

    void testHttp2Resend() {
        FakeFolder fakeFolder{FileInfo::A12_B12_C12_S12()};
        fakeFolder.remoteModifier().insert("A/resendme", 300);

        QByteArray serverMessage = "An unexpected error occurred. Please try syncing again or contact your server administrator if the issue continues.";
        int resendActual = 0;
        int resendExpected = 2;

        // First, download only the first 3 MB of the file
        fakeFolder.setServerOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (op == QNetworkAccessManager::GetOperation && request.url().path().endsWith("A/resendme") && resendActual < resendExpected) {
                auto errorReply = new FakeErrorReply(op, request, this, 400, "ignore this body");
                errorReply->setError(QNetworkReply::ContentReSendError, serverMessage);
                errorReply->setAttribute(QNetworkRequest::Http2WasUsedAttribute, true);
                errorReply->setAttribute(QNetworkRequest::HttpStatusCodeAttribute, QVariant());
                resendActual += 1;
                return errorReply;
            }
            return nullptr;
        });

        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(fakeFolder.currentLocalState(), fakeFolder.currentRemoteState());
        QCOMPARE(resendActual, 2);

        fakeFolder.remoteModifier().appendByte("A/resendme");
        resendActual = 0;
        resendExpected = 10;

        QSignalSpy completeSpy(&fakeFolder.syncEngine(), &OCC::SyncEngine::itemCompleted);
        QVERIFY(!fakeFolder.syncOnce());
        QCOMPARE(resendActual, 4); // the 4th fails because it only resends 3 times
        QCOMPARE(getItem(completeSpy, "A/resendme")->_status, SyncFileItem::NormalError);
        QVERIFY(getItem(completeSpy, "A/resendme")->_errorString.contains(serverMessage));
    }

    void testChangedRemoteDownloadWithoutChecksum()
    {
        const char *const checksumEnvironment = "OWNCLOUD_CONTENT_CHECKSUM_TYPE";
        const auto previousChecksumEnvironment = qgetenv(checksumEnvironment);
        const auto restoreChecksumEnvironment = qScopeGuard([&] {
            if (previousChecksumEnvironment.isNull()) {
                qunsetenv(checksumEnvironment);
            } else {
                qputenv(checksumEnvironment, previousChecksumEnvironment);
            }
        });
        QVERIFY(qunsetenv(checksumEnvironment));

        const auto path = u"file-without-checksum"_s;
        const QByteArray originalBytes(64, 'A');
        const QByteArray changedBytes(64, 'B');
        const auto originalMtime = QDateTime::fromSecsSinceEpoch(QDateTime::currentSecsSinceEpoch()).addDays(-2);
        FakeFolder fakeFolder{FileInfo{}};
        auto &engine = fakeFolder.syncEngine();
        engine.account()->setCapabilities(QVariantMap{
            {u"checksums"_s, QVariantMap{{u"preferredUploadType"_s, QStringLiteral("")}}}
        });
        QVERIFY(engine.account()->capabilities().preferredUploadChecksumType().isEmpty());

        auto &remote = fakeFolder.remoteModifier();
        remote.insert(path, originalBytes.size(), 'A');
        remote.setModTime(path, originalMtime);
        QVERIFY(fakeFolder.syncOnce());

        const auto localPath = QDir(fakeFolder.localPath()).filePath(path);
        const auto readBytes = [&localPath] {
            QFile file(localPath);
            return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
        };
        QCOMPARE(readBytes(), originalBytes);

        auto &journal = fakeFolder.syncJournal();
        SyncJournalFileRecord original;
        QVERIFY(journal.getFileRecord(path, &original));
        QVERIFY(original.isValid());
        QVERIFY(!original._etag.isEmpty());
        QVERIFY(original._checksumHeader.isEmpty());
        QCOMPARE(original._modtime, originalMtime.toSecsSinceEpoch());
        QCOMPARE(original._fileSize, qint64(originalBytes.size()));

        // Change the remote contents and ETag but keep the original timestamp.
        remote.setContents(path, 'B');
        remote.setModTime(path, originalMtime);
        const auto changedEtag = remote.find(path)->etag;
        QVERIFY(changedEtag != original._etag);
        QVERIFY(remote.find(path)->checksums.isEmpty());

        int scheduledDownloads = 0;
        QObject observationContext;
        connect(&engine, &SyncEngine::aboutToPropagate, &observationContext, [&](const SyncFileItemVector &items) {
            for (const auto &item : items) {
                if (item->destination() == path && item->_direction == SyncFileItem::Down && item->_instruction == CSYNC_INSTRUCTION_SYNC) {
                    ++scheduledDownloads;
                }
            }
        });
        int downloads = 0;
        int uploads = 0;
        const auto clearOverride = qScopeGuard([&fakeFolder] { fakeFolder.setServerOverride({}); });
        fakeFolder.setServerOverride([&](QNetworkAccessManager::Operation operation, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (getFilePathFromUrl(request.url()) == path) {
                if (operation == QNetworkAccessManager::GetOperation) {
                    ++downloads;
                } else if (operation == QNetworkAccessManager::PutOperation) {
                    ++uploads;
                }
            }
            // The standard FakeGetReply does not send a checksum header.
            return nullptr;
        });

        QSignalSpy completed(&engine, &SyncEngine::itemCompleted);
        QSignalSpy finished(&engine, &SyncEngine::finished);
        QVERIFY(syncFinishesInTime(fakeFolder));
        QCOMPARE(scheduledDownloads, 1);
        QCOMPARE(downloads, 1);
        QCOMPARE(uploads, 0);
        QCOMPARE(finished.count(), 1);
        QVERIFY(finished.first().first().toBool());
        const auto item = getItem(completed, path);
        QVERIFY(item);
        QCOMPARE(item->_status, SyncFileItem::Success);
        QCOMPARE(item->_etag, changedEtag);
        QVERIFY(item->_checksumHeader.isEmpty());

        SyncJournalFileRecord updated;
        QVERIFY(journal.getFileRecord(path, &updated));
        QVERIFY(updated.isValid());
        QCOMPARE(updated._etag, changedEtag);
        QCOMPARE(updated._modtime, original._modtime);
        QCOMPARE(updated._fileSize, original._fileSize);
        QVERIFY(updated._checksumHeader.isEmpty());
        // Missing checksums cannot establish that local and remote contents match.
        QCOMPARE(readBytes(), changedBytes);
    }

    void testConflictChecksumMatchWithVanishedLocalFile()
    {
        FakeFolder fakeFolder{FileInfo::A12_B12_C12_S12()};
        makeA1ConflictWithMatchingChecksum(fakeFolder);
        const auto expectedServerState = fakeFolder.currentRemoteState();

        // Remove the local file right after the server mtime was applied to it,
        // so its mtime cannot be read back.
        const auto removeA1WhenTouched = connect(&fakeFolder.syncEngine(), &SyncEngine::started, this, [&fakeFolder] {
            connect(fakeFolder.syncEngine().getPropagator().data(), &OwncloudPropagator::touchedFile, [](const QString &fileName) {
                if (fileName.endsWith(QStringLiteral("/A/a1"))) {
                    QVERIFY(QFile::remove(fileName));
                }
            });
        });

        QSignalSpy completeSpy(&fakeFolder.syncEngine(), &SyncEngine::itemCompleted);
        QVERIFY(syncFinishesInTime(fakeFolder));
        disconnect(removeA1WhenTouched);
        const auto a1Item = getItem(completeSpy, "A/a1");
        QVERIFY(a1Item);
        QCOMPARE(a1Item->_status, SyncFileItem::SoftError);
        QVERIFY(fakeFolder.syncEngine().isAnotherSyncNeeded());

        // The next sync downloads the vanished file again
        QVERIFY(fakeFolder.syncOnce());
        QCOMPARE(fakeFolder.currentRemoteState(), expectedServerState);
        QCOMPARE(fakeFolder.currentLocalState(), expectedServerState);
    }

    void testConflictChecksumMatchWithInvalidServerModtime()
    {
        FakeFolder fakeFolder{FileInfo::A12_B12_C12_S12()};
        makeA1ConflictWithMatchingChecksum(fakeFolder);

        auto fileDownloadRequested = false;
        fakeFolder.setServerOverride(
            [&fileDownloadRequested](QNetworkAccessManager::Operation operation, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
                if (operation == QNetworkAccessManager::GetOperation && getFilePathFromUrl(request.url()) == "A/a1"_L1) {
                    fileDownloadRequested = true;
                }
                return nullptr;
            });

        // Discovery already rejects invalid server mtimes, so invalidate it right before propagation
        connect(&fakeFolder.syncEngine(), &SyncEngine::aboutToPropagate, [](SyncFileItemVector &items) {
            for (const auto &item : items) {
                if (item->_file == QStringLiteral("A/a1")) {
                    item->_modtime = 0;
                }
            }
        });

        QSignalSpy completeSpy(&fakeFolder.syncEngine(), &SyncEngine::itemCompleted);
        QVERIFY(syncFinishesInTime(fakeFolder));
        const auto a1Item = getItem(completeSpy, "A/a1");
        QVERIFY(a1Item);
        QCOMPARE(a1Item->_status, SyncFileItem::NormalError);
        QVERIFY(a1Item->_errorString.contains("invalid modified time"));
        QVERIFY(!fileDownloadRequested);
    }
};

QTEST_GUILESS_MAIN(TestDownload)
#include "testdownload.moc"
