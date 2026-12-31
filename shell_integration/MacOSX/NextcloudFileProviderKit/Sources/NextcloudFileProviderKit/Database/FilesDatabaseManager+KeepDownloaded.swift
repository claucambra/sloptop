//  SPDX-FileCopyrightText: 2025 Nextcloud GmbH and Nextcloud contributors
//  SPDX-License-Identifier: LGPL-3.0-or-later

import Foundation
import GRDB

public extension FilesDatabaseManager {
    func set(keepDownloaded: Bool, for metadata: SendableItemMetadata) throws -> SendableItemMetadata? {
        try write(durability: .full) { db in
            guard var record = try itemMetadata(ocId: metadata.ocId, in: db) else {
                let error = "Did not update keepDownloaded for item metadata as it was not found."
                logger.error(error, [.item: metadata.ocId, .name: metadata.fileName])

                throw NSError(
                    domain: Self.errorDomain,
                    code: ErrorCode.metadataNotFound.rawValue,
                    userInfo: [NSLocalizedDescriptionKey: error]
                )
            }

            record.keepDownloaded = keepDownloaded
            try record.upsertRow(db)

            logger.debug("Updated keepDownloaded status for item metadata.", [.item: metadata.ocId, .name: metadata.fileName])

            return record.metadata
        }
    }
}

extension FilesDatabaseManager {
    /// Clear the selected item's pin and fragment its pinned ancestors without losing inherited pins on off-path items.
    func clearKeepDownloadedAndFragmentPath(
        from metadata: SendableItemMetadata
    ) throws -> (unpinnedAncestors: [SendableItemMetadata], newlyPinnedCousins: [SendableItemMetadata]) {
        try write(durability: .full) { db in
            guard var target = try itemMetadata(ocId: metadata.ocId, in: db) else {
                let error = "Did not update keepDownloaded for item metadata as it was not found."
                throw NSError(
                    domain: Self.errorDomain,
                    code: ErrorCode.metadataNotFound.rawValue,
                    userInfo: [NSLocalizedDescriptionKey: error]
                )
            }

            var ancestors: [ItemMetadataRecord] = []
            var cousins: [ItemMetadataRecord] = []
            var cursor = target
            while let parent = try parentDirectoryMetadataForItem(cursor, in: db), parent.keepDownloaded {
                let children = try ItemMetadataRecord
                    .filter(ItemMetadataRecord.hasServerUrl(equalTo: parent.remotePath(), includingDescendants: false))
                    .fetchRecords(db, logger: logger)
                cousins.append(contentsOf: children.filter { $0.ocId != cursor.ocId && !$0.keepDownloaded })
                ancestors.append(parent)
                cursor = parent
            }

            // Plan the entire path from current rows and commit all flag changes together.
            var newlyPinnedCousins: [SendableItemMetadata] = []
            for var cousin in cousins {
                cousin.keepDownloaded = true
                try cousin.upsertRow(db)
                newlyPinnedCousins.append(cousin.metadata)
            }

            var unpinnedAncestors: [SendableItemMetadata] = []
            for var ancestor in ancestors {
                ancestor.keepDownloaded = false
                try ancestor.upsertRow(db)
                unpinnedAncestors.append(ancestor.metadata)
            }

            target.keepDownloaded = false
            try target.upsertRow(db)
            return (unpinnedAncestors, newlyPinnedCousins)
        }
    }
}
