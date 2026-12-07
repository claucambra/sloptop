/*
 * SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "common/filesystembase.h"
#include "syncfileitem.h"
#include "vfs/openvfs/vfs_openvfs.h"

#include <QFile>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtTest>

#include <cerrno>
#include <sys/inotify.h>
#include <unistd.h>

using namespace OCC;

namespace
{
class UnmountedOpenVFS : public OpenVFS
{
protected:
    // Vfs::start stores the setup parameters; do not mount or start a daemon.
    void startImpl(const VfsSetupParams &) override
    {
    }
};
}

class TestOpenVfsPinState : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void testSetPinStateOnlyWritesChanges()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        VfsSetupParams params;
        params.rootPath = FileSystem::toFilesystemPath(dir.path());
        UnmountedOpenVFS vfs;
        vfs.start(params);

        SyncFileItem item;
        item._file = QStringLiteral("placeholder");
        item._etag = QByteArrayLiteral("test-etag");
        item._fileId = QByteArrayLiteral("test-id");
        item._modtime = 1700000000;
        QVERIFY(vfs.createPlaceholder(item));
        QVERIFY(vfs.setPinState(item._file, PinState::AlwaysLocal));

        const auto file = QFile::encodeName(dir.filePath(item._file));
        const int observer = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        QVERIFY(observer >= 0);
        const auto closeObserver = qScopeGuard([observer] {
            ::close(observer);
        });
        const int watch = inotify_add_watch(observer, file.constData(), IN_ATTRIB);
        QVERIFY(watch >= 0);

        struct inotify_event event{};
        QVERIFY(vfs.setPinState(item._file, PinState::AlwaysLocal));
        const auto unchangedRead = ::read(observer, &event, sizeof(event));
        const int unchangedError = errno;
        QCOMPARE(unchangedRead, ssize_t{-1});
        QCOMPARE(unchangedError, EAGAIN);

        // Positive control: the same observer must see a real metadata write.
        QVERIFY(vfs.setPinState(item._file, PinState::OnlineOnly));
        QCOMPARE(::read(observer, &event, sizeof(event)), static_cast<ssize_t>(sizeof(event)));
        QCOMPARE(event.wd, watch);
        QVERIFY(event.mask & IN_ATTRIB);
        const auto changedState = vfs.pinState(item._file);
        QVERIFY(changedState);
        QCOMPARE(*changedState, PinState::OnlineOnly);

        // Stored Inherited is not the same as the state resolved from ancestors.
        QVERIFY(vfs.setPinState(item._file, PinState::Inherited));
        QCOMPARE(::read(observer, &event, sizeof(event)), static_cast<ssize_t>(sizeof(event)));
        QCOMPARE(event.wd, watch);
        QVERIFY(event.mask & IN_ATTRIB);
        QVERIFY(vfs.setPinState(item._file, PinState::Inherited));
        const auto inheritedRead = ::read(observer, &event, sizeof(event));
        const int inheritedError = errno;
        QCOMPARE(inheritedRead, ssize_t{-1});
        QCOMPARE(inheritedError, EAGAIN);
    }

    void testSetPinStateRejectsNonPlaceholder()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto name = QStringLiteral("not-a-placeholder");
        QFile ordinaryFile(dir.filePath(name));
        QVERIFY(ordinaryFile.open(QIODevice::WriteOnly));
        ordinaryFile.close();

        VfsSetupParams params;
        params.rootPath = FileSystem::toFilesystemPath(dir.path());
        UnmountedOpenVFS vfs;
        vfs.start(params);

        QVERIFY(!vfs.setPinState(name, PinState::Unspecified));
    }
};

QTEST_GUILESS_MAIN(TestOpenVfsPinState)

#include "testopenvfspinstate.moc"
