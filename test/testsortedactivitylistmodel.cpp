/*
 * SPDX-FileCopyrightText: 2023 Nextcloud GmbH and Nextcloud contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "activitylistmodeltestutils.h"
#include "syncenginetestutils.h"
#include "syncresult.h"
#include "activity/sortedactivitylistmodel.h"

#include <QAbstractItemModelTester>
#include <QDesktopServices>
#include <QSignalSpy>
#include <QStandardItemModel>
#include <QTest>

using namespace ActivityListModelTestUtils;

class TestSortedActivityListModel : public QObject
{
    Q_OBJECT

public:
    TestSortedActivityListModel() = default;
    ~TestSortedActivityListModel() override
    {
        OCC::AccountManager::instance()->deleteAccount(accountState.data());
    }

    QScopedPointer<FakeQNAM> fakeQnam;
    OCC::AccountPtr account;
    QScopedPointer<OCC::AccountState> accountState;

    OCC::Activity testNotificationActivity;
    OCC::Activity testSyncResultErrorActivity;
    OCC::Activity testSyncFileItemActivity;

    QSharedPointer<OCC::SortedActivityListModel> testingSortedALM()
    {
        const auto model = new TestingALM;
        model->setAccountState(accountState.data());

        QSharedPointer<OCC::SortedActivityListModel> sortedModel(new OCC::SortedActivityListModel);
        sortedModel->setSourceModel(model);
        QAbstractItemModelTester sortedModelTester(sortedModel.data());

        return sortedModel;
    }

    void addActivity(QSharedPointer<OCC::SortedActivityListModel> model,
                     void(OCC::ActivityListModel::*addingMethod)(const OCC::Activity&),
                     OCC::Activity &activity)
    {
        const auto originalRowCount = model->rowCount();
        const auto sourceModel = dynamic_cast<TestingALM*>(model->sourceModel());

        (sourceModel->*addingMethod)(activity);
        QCOMPARE(model->rowCount(), originalRowCount + 1);
    }

    void addActivity(QSharedPointer<OCC::SortedActivityListModel> model,
                     void (OCC::ActivityListModel::*addingMethod)(const OCC::Activity &, OCC::ActivityListModel::ErrorType),
                     OCC::Activity &activity,
                     OCC::ActivityListModel::ErrorType type)
    {
        const auto originalRowCount = model->rowCount();
        const auto sourceModel = dynamic_cast<TestingALM *>(model->sourceModel());

        (sourceModel->*addingMethod)(activity, type);
        QCOMPARE(model->rowCount(), originalRowCount + 1);

        const auto index = model->index(0, 0);
        QVERIFY(index.isValid());
    }

private Q_SLOTS:
    void initTestCase()
    {
        OCC::Logger::instance()->setLogFlush(true);
        OCC::Logger::instance()->setLogDebug(true);

        QStandardPaths::setTestModeEnabled(true);

        fakeQnam.reset(new FakeQNAM({}));
        account = OCC::Account::create();
        account->setCredentials(new FakeCredentials{fakeQnam.data()});
        account->setUrl(QUrl(("http://example.de")));

        accountState.reset(new OCC::AccountState(account));

        fakeQnam->setOverride([this](QNetworkAccessManager::Operation op, const QNetworkRequest &req, QIODevice *device) {
            Q_UNUSED(device)
            return almTestQnamOverride(fakeQnam.data(),
                                       op,
                                       req,
                                       accountState->account()->url().toString(),
                                       this);
        });

        OCC::AccountManager::instance()->addAccount(account);

        const auto accName = accountState->account()->displayName();
        const auto accUrl = accountState->account()->url();

        testNotificationActivity = exampleNotificationActivity(accName);
        testSyncResultErrorActivity = exampleSyncResultErrorActivity(accName);
        testSyncFileItemActivity = exampleSyncFileItemActivity(accName, accUrl);
    };

    void testMatchingRowCounts()
    {
        const auto model = testingSortedALM();
        const auto sourceModel = dynamic_cast<TestingALM*>(model->sourceModel());
        QCOMPARE(sourceModel->rowCount(), 0);
        QCOMPARE(model->rowCount(), sourceModel->rowCount());

        sourceModel->setCurrentItem(FakeRemoteActivityStorage::instance()->startingIdLast());
        sourceModel->startFetchJob();
        QSignalSpy activitiesJob(sourceModel, &TestingALM::activitiesProcessed);
        QVERIFY(activitiesJob.wait(3000));
        QCOMPARE(sourceModel->rowCount(), 50);
        QCOMPARE(model->rowCount(), sourceModel->rowCount());
    }

    void testUpdate()
    {
        const auto model = testingSortedALM();
        const auto sourceModel = dynamic_cast<TestingALM*>(model->sourceModel());

        sourceModel->setCurrentItem(FakeRemoteActivityStorage::instance()->startingIdLast());
        sourceModel->startFetchJob();
        QSignalSpy activitiesJob(sourceModel, &TestingALM::activitiesProcessed);
        QVERIFY(activitiesJob.wait(3000));
        QCOMPARE(sourceModel->rowCount(), 50);

        addActivity(model, &TestingALM::addSyncFileItemToActivityList, testSyncFileItemActivity);
        addActivity(model, &TestingALM::addNotificationToActivityList, testNotificationActivity);
        addActivity(model, &TestingALM::addErrorToActivityList, testSyncResultErrorActivity, OCC::ActivityListModel::ErrorType::SyncError);
    }

    void testSortSyncFileItemSeverity()
    {
        using OCC::Activity;
        using OCC::ActivityListModel;
        using OCC::SyncFileItem;
        using OCC::SyncResult;

        QStandardItemModel sourceModel;
        const auto appendActivity = [&sourceModel](const Activity &activity) {
            auto *item = new QStandardItem;
            item->setData(QVariant::fromValue(activity), ActivityListModel::ActivityRole);
            sourceModel.appendRow(item);
        };
        const auto appendFileItem = [&appendActivity](const qint64 id, const SyncFileItem::Status status, const qint64 timestamp = 1000) {
            Activity activity;
            activity._type = Activity::SyncFileItemType;
            activity._id = id;
            activity._syncFileItemStatus = status;
            activity._dateTime = QDateTime::fromSecsSinceEpoch(timestamp);
            appendActivity(activity);
        };

        appendFileItem(13, SyncFileItem::FileIgnored);
        appendFileItem(4, SyncFileItem::BlacklistedError);
        appendFileItem(5, SyncFileItem::SoftError);
        appendFileItem(14, SyncFileItem::Success);
        appendFileItem(1, SyncFileItem::FatalError);
        appendFileItem(7, SyncFileItem::FileLocked);
        appendFileItem(3, SyncFileItem::DetailError);
        appendFileItem(10, SyncFileItem::FileNameInvalidOnServer);
        appendFileItem(2, SyncFileItem::NormalError);
        appendFileItem(6, SyncFileItem::Conflict);
        appendFileItem(11, SyncFileItem::FileNameClash);
        appendFileItem(12, SyncFileItem::NoStatus);
        appendFileItem(8, SyncFileItem::Restoration);
        appendFileItem(9, SyncFileItem::FileNameInvalid);
        appendFileItem(15, SyncFileItem::DetailError, 2000);

        Activity summary;
        summary._type = Activity::SyncResultType;
        summary._id = 102;
        summary._syncResultStatus = SyncResult::Error;
        appendActivity(summary);

        Activity security;
        security._type = Activity::ActivityType;
        security._id = 101;
        security._fileAction = QStringLiteral("security");
        appendActivity(security);

        Activity interactive;
        interactive._type = Activity::NotificationType;
        interactive._id = 100;
        OCC::ActivityLink link;
        link._verb = QByteArrayLiteral("POST");
        interactive._links.append(link);
        appendActivity(interactive);

        Activity notification;
        notification._type = Activity::NotificationType;
        notification._id = 103;
        appendActivity(notification);

        OCC::SortedActivityListModel sortedModel;
        sortedModel.setSourceModel(&sourceModel);
        QCOMPARE(sortedModel.rowCount(), sourceModel.rowCount());

        QList<qint64> actualIds;
        for (int row = 0; row < sortedModel.rowCount(); ++row) {
            const auto value = sortedModel.index(row, 0).data(ActivityListModel::ActivityRole);
            QVERIFY(value.canConvert<Activity>());
            actualIds.append(value.value<Activity>()._id);
        }

        const QList<qint64> expectedIds{
            // Existing interactive, security, and sync-result error priorities.
            100, 101, 102,
            // Errors, then warnings; enum order within each group, newer equal-status first.
            1, 2, 15, 3, 4,
            5, 6, 7, 8, 9, 10, 11,
            // Existing type order for nonissues.
            103, 12, 13, 14,
        };
        QCOMPARE(actualIds, expectedIds);
    }

    void testSentinelComparison()
    {
        using OCC::Activity;
        using OCC::ActivityListModel;
        using OCC::SyncResult;

        class ExposedSortedActivityListModel : public OCC::SortedActivityListModel
        {
        public:
            using OCC::SortedActivityListModel::lessThan;
        };

        // Exercise the comparison directly. Do not attach this source model to the proxy:
        // sorting with a broken comparator would violate the sorting algorithm's requirements.
        QStandardItemModel sourceModel;
        ExposedSortedActivityListModel comparator;
        const auto appendActivity = [&sourceModel](const Activity &activity) {
            auto *item = new QStandardItem;
            item->setData(QVariant::fromValue(activity), ActivityListModel::ActivityRole);
            sourceModel.appendRow(item);
            return sourceModel.rowCount() - 1;
        };

        Activity fetching;
        fetching._type = Activity::DummyFetchingActivityType;
        fetching._id = -2;
        const auto fetchingRow = appendActivity(fetching);
        fetching._id = -3;
        const auto otherFetchingRow = appendActivity(fetching);

        Activity interactive;
        interactive._type = Activity::NotificationType;
        interactive._id = 1;
        OCC::ActivityLink link;
        link._verb = QByteArrayLiteral("POST");
        interactive._links.append(link);
        const auto interactiveRow = appendActivity(interactive);

        Activity summary;
        summary._type = Activity::SyncResultType;
        summary._id = 2;
        summary._syncResultStatus = SyncResult::Error;
        const auto summaryRow = appendActivity(summary);

        Activity ordinary;
        ordinary._type = Activity::ActivityType;
        ordinary._id = 3;
        const auto ordinaryRow = appendActivity(ordinary);

        Activity more;
        more._type = Activity::DummyMoreActivitiesAvailableType;
        more._id = -1;
        const auto moreRow = appendActivity(more);
        more._id = -4;
        const auto otherMoreRow = appendActivity(more);

        const auto fetchingIndex = sourceModel.index(fetchingRow, 0);
        const auto otherFetchingIndex = sourceModel.index(otherFetchingRow, 0);
        const auto interactiveIndex = sourceModel.index(interactiveRow, 0);
        const auto summaryIndex = sourceModel.index(summaryRow, 0);
        const auto ordinaryIndex = sourceModel.index(ordinaryRow, 0);
        const auto moreIndex = sourceModel.index(moreRow, 0);
        const auto otherMoreIndex = sourceModel.index(otherMoreRow, 0);

        const QList<QModelIndex> fetchingEntries{fetchingIndex, otherFetchingIndex};
        const QList<QModelIndex> ordinaryEntries{interactiveIndex, summaryIndex, ordinaryIndex};
        const QList<QModelIndex> moreEntries{moreIndex, otherMoreIndex};
        for (const auto &index : fetchingEntries + ordinaryEntries + moreEntries) {
            QVERIFY(index.isValid());
            QVERIFY(!comparator.lessThan(index, index));
        }

        for (const auto &left : fetchingEntries) {
            for (const auto &right : fetchingEntries) {
                QVERIFY(!comparator.lessThan(left, right));
            }
            for (const auto &right : ordinaryEntries + moreEntries) {
                QVERIFY(comparator.lessThan(left, right));
                QVERIFY(!comparator.lessThan(right, left));
            }
        }

        for (const auto &left : moreEntries) {
            for (const auto &right : moreEntries) {
                QVERIFY(!comparator.lessThan(left, right));
            }
            for (const auto &right : ordinaryEntries) {
                QVERIFY(!comparator.lessThan(left, right));
                QVERIFY(comparator.lessThan(right, left));
            }
        }

        QVERIFY(comparator.lessThan(interactiveIndex, summaryIndex));
        QVERIFY(!comparator.lessThan(summaryIndex, interactiveIndex));
        QVERIFY(comparator.lessThan(summaryIndex, ordinaryIndex));
        QVERIFY(!comparator.lessThan(ordinaryIndex, summaryIndex));
        QVERIFY(!comparator.lessThan({}, fetchingIndex));
        QVERIFY(!comparator.lessThan(fetchingIndex, {}));
    }

    void testSort()
    {
        const auto model = testingSortedALM();
        const auto sourceModel = dynamic_cast<TestingALM*>(model->sourceModel());

        sourceModel->setCurrentItem(FakeRemoteActivityStorage::instance()->startingIdLast());
        sourceModel->startMaxActivitiesFetchJob();
        QSignalSpy activitiesJob(sourceModel, &TestingALM::activitiesProcessed);
        QVERIFY(activitiesJob.wait(3000));
        QCOMPARE(sourceModel->rowCount(), FakeRemoteActivityStorage::instance()->totalNumActivites());

        auto errorSyncFileItemActivity = exampleSyncFileItemActivity(accountState->account()->displayName(), {});
        errorSyncFileItemActivity._message = QStringLiteral("Something went wrong and everything exploded!");
        errorSyncFileItemActivity._syncFileItemStatus = OCC::SyncFileItem::FatalError;

        addActivity(model, &TestingALM::addSyncFileItemToActivityList, errorSyncFileItemActivity);
        addActivity(model, &TestingALM::addSyncFileItemToActivityList, testSyncFileItemActivity);
        addActivity(model, &TestingALM::addNotificationToActivityList, testNotificationActivity);
        addActivity(model, &TestingALM::addErrorToActivityList, testSyncResultErrorActivity, OCC::ActivityListModel::ErrorType::SyncError);

        // first let's go through priority activities (interactive ones and those with _fileAction == "security"
        auto i = 0;
        for (; i < model->rowCount(); ++i) {
            const auto index = model->index(i, 0);
            const auto activity = index.data(OCC::ActivityListModel::ActivityRole).value<OCC::Activity>();

            const auto foundIt = std::find_if(std::cbegin(activity._links), std::cend(activity._links), [](const auto &link) {
                return link._verb == QByteArrayLiteral("POST") || link._verb == QByteArrayLiteral("REPLY") || link._verb == QByteArrayLiteral("WEB")
                    || link._verb == QByteArrayLiteral("DELETE");
            });
            const auto isInteractiveOrSecurityActivity = foundIt != std::cend(activity._links) || activity._fileAction == QStringLiteral("security");
            if (!isInteractiveOrSecurityActivity) {
                break;
            }
        }
        auto lasIndex = i;

        // now, let's check if activity is an error
        for (; i < lasIndex + 1 && i < model->rowCount(); ++i) {
            const auto index = model->index(i, 0);
            const auto activity = index.data(OCC::ActivityListModel::ActivityRole).value<OCC::Activity>();

            QCOMPARE(activity._type, OCC::Activity::SyncResultType);
            QCOMPARE(activity._syncResultStatus, OCC::SyncResult::Error);
        }
        lasIndex = i;

        // now, let's check if activity is a fatal error
        for (; i < lasIndex + 1 && i < model->rowCount(); ++i) {
            const auto index = model->index(i, 0);
            const auto activity = index.data(OCC::ActivityListModel::ActivityRole).value<OCC::Activity>();

            QCOMPARE(activity._type, OCC::Activity::SyncFileItemType);
            QCOMPARE(activity._syncFileItemStatus, OCC::SyncFileItem::FatalError);
        }
        lasIndex = i;

        const QVector<OCC::Activity::Type> activityDefaultTypeOrder{OCC::Activity::DummyFetchingActivityType,
                                                                    OCC::Activity::SyncResultType,
                                                                    OCC::Activity::NotificationType,
                                                                    OCC::Activity::SyncFileItemType,
                                                                    OCC::Activity::ActivityType,
                                                                    OCC::Activity::DummyMoreActivitiesAvailableType};
        auto currentTypeSection = 1;
        auto previousType = activityDefaultTypeOrder[currentTypeSection];

        // let's go through rest of activities (Now normal type order)
        for (; i < model->rowCount(); ++i) {
            const auto index = model->index(i, 0);
            const auto activity = index.data(OCC::ActivityListModel::ActivityRole).value<OCC::Activity>();

            qDebug() << i << activity._type << activity._subject << activity._message;
            
            while (activity._type != previousType) {
                ++currentTypeSection;
                previousType = activityDefaultTypeOrder[currentTypeSection];
            }
            QCOMPARE(activity._type, activityDefaultTypeOrder[currentTypeSection]);
        }
    }
};

QTEST_MAIN(TestSortedActivityListModel)
#include "testsortedactivitylistmodel.moc"
