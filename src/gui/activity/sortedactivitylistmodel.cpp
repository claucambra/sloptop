/*
 * SPDX-FileCopyrightText: 2022 Nextcloud GmbH and Nextcloud contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "activitylistmodel.h"
#include <QVector>

#include "sortedactivitylistmodel.h"

namespace
{
    enum class SyncFileItemSeverity {
        None,
        Warning,
        Error,
    };

    // Match the severity used for the activity icons and account sync-issue indicator.
    SyncFileItemSeverity syncFileItemSeverity(const OCC::SyncFileItem::Status status)
    {
        switch (status) {
        case OCC::SyncFileItem::FatalError:
        case OCC::SyncFileItem::NormalError:
        case OCC::SyncFileItem::DetailError:
        case OCC::SyncFileItem::BlacklistedError:
            return SyncFileItemSeverity::Error;
        case OCC::SyncFileItem::SoftError:
        case OCC::SyncFileItem::Conflict:
        case OCC::SyncFileItem::FileLocked:
        case OCC::SyncFileItem::Restoration:
        case OCC::SyncFileItem::FileNameInvalid:
        case OCC::SyncFileItem::FileNameInvalidOnServer:
        case OCC::SyncFileItem::FileNameClash:
            return SyncFileItemSeverity::Warning;
        case OCC::SyncFileItem::NoStatus:
        case OCC::SyncFileItem::FileIgnored:
        case OCC::SyncFileItem::Success:
            return SyncFileItemSeverity::None;
        }
        return SyncFileItemSeverity::None;
    }

    struct ActivityLinksSearchResult {
        bool hasPOST = false;
        bool hasREPLY = false;
        bool hasWEB = false;
        bool hasDELETE = false;
    };

    ActivityLinksSearchResult searchForVerbsInLinks(const QVector<OCC::ActivityLink> &links)
    {
        ActivityLinksSearchResult result;
        for (const auto &link : links) {
            if (link._verb == QByteArrayLiteral("POST")) {
                result.hasPOST = true;
            } else if (link._verb == QByteArrayLiteral("REPLY")) {
                result.hasREPLY = true;
            } else if (link._verb == QByteArrayLiteral("WEB")) {
                result.hasWEB = true;
            } else if (link._verb == QByteArrayLiteral("DELETE")) {
                result.hasDELETE = true;
            }
        }
        return result;
    }
}

namespace OCC {

SortedActivityListModel::SortedActivityListModel(QObject *parent)
    : QSortFilterProxyModel(parent)
{
    sort(0, Qt::AscendingOrder);
}

bool SortedActivityListModel::lessThan(const QModelIndex &sourceLeft, const QModelIndex &sourceRight) const
{
    if (!sourceLeft.isValid() || !sourceRight.isValid()) {
        return false;
    }

    const auto leftActivity = sourceLeft.data(ActivityListModel::ActivityRole).value<Activity>();
    const auto rightActivity = sourceRight.data(ActivityListModel::ActivityRole).value<Activity>();

    // First compare by general activity type
    const auto leftType = leftActivity._type;
    const auto rightType = rightActivity._type;

    // Fetching entries always precede ordinary entries, and more-activities entries follow them.
    // Equal sentinel types are equivalent, so both comparison directions return false.
    if (leftType == Activity::DummyFetchingActivityType || rightType == Activity::DummyFetchingActivityType) {
        return leftType == Activity::DummyFetchingActivityType && rightType != Activity::DummyFetchingActivityType;
    }
    if (leftType == Activity::DummyMoreActivitiesAvailableType || rightType == Activity::DummyMoreActivitiesAvailableType) {
        return rightType == Activity::DummyMoreActivitiesAvailableType && leftType != Activity::DummyMoreActivitiesAvailableType;
    }

    const auto leftActivityVerbsSearchResult = searchForVerbsInLinks(leftActivity._links);
    const auto rightActivityVerbsSearchResult = searchForVerbsInLinks(rightActivity._links);

    if (leftActivityVerbsSearchResult.hasPOST != rightActivityVerbsSearchResult.hasPOST) {
        return leftActivityVerbsSearchResult.hasPOST;
    }

    if (leftActivityVerbsSearchResult.hasREPLY != rightActivityVerbsSearchResult.hasREPLY) {
        return leftActivityVerbsSearchResult.hasREPLY;
    }

    if (leftActivityVerbsSearchResult.hasWEB != rightActivityVerbsSearchResult.hasWEB) {
        return leftActivityVerbsSearchResult.hasWEB;
    }

    if (leftActivityVerbsSearchResult.hasDELETE != rightActivityVerbsSearchResult.hasDELETE) {
        return leftActivityVerbsSearchResult.hasDELETE;
    }

    const auto leftActivityIsSecurityAction = leftActivity._fileAction == QStringLiteral("security");
    const auto rightActivityIsSecurityAction = rightActivity._fileAction == QStringLiteral("security");
    if (leftActivityIsSecurityAction != rightActivityIsSecurityAction) {
        return leftActivityIsSecurityAction;
    }

    // Let's now check for errors as we want those near the top too
    // Sync result errors go first
    const auto leftSyncResultStatus = leftActivity._syncResultStatus;
    const auto rightSyncResultStatus = rightActivity._syncResultStatus;

    const auto leftIsSyncResultError = leftSyncResultStatus == SyncResult::Error ||
                                       leftSyncResultStatus == SyncResult::SetupError ||
                                       leftSyncResultStatus == SyncResult::Problem;

    const auto rightIsSyncResultError = rightSyncResultStatus == SyncResult::Error ||
                                        rightSyncResultStatus == SyncResult::SetupError ||
                                        rightSyncResultStatus == SyncResult::Problem;

    if (leftIsSyncResultError != rightIsSyncResultError) {
        return leftIsSyncResultError;
    } // If they are both errors then we will order the errors according to enum order later

    // Then sync file item status errors
    const auto leftSyncFileItemStatus = leftActivity._syncFileItemStatus;
    const auto rightSyncFileItemStatus = rightActivity._syncFileItemStatus;
    const auto leftSeverity = syncFileItemSeverity(leftSyncFileItemStatus);
    const auto rightSeverity = syncFileItemSeverity(rightSyncFileItemStatus);
    if (leftSeverity != rightSeverity) {
        return leftSeverity > rightSeverity;
    }

    // Let's go back to more broadly comparing by type
    if (leftType != rightType) {
        return leftType < rightType;
    }

    if (leftSyncResultStatus != rightSyncResultStatus) {
        return leftSyncResultStatus < rightSyncResultStatus;
    }

    if (leftSyncFileItemStatus != rightSyncFileItemStatus) {
        return leftSyncFileItemStatus < rightSyncFileItemStatus;
    }

    // Finally sort by time, latest first
    const auto leftDateTime = leftActivity._dateTime;
    const auto rightDateTime = rightActivity._dateTime;

    return leftDateTime > rightDateTime;
}

}
