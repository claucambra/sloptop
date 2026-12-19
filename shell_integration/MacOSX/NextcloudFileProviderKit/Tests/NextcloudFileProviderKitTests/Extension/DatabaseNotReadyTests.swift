//  SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors
//  SPDX-License-Identifier: GPL-2.0-or-later

import FileProvider
import Foundation
@testable import NextcloudFileProviderKit
import Testing

@Suite("Requests before the database manager is available")
final class DatabaseNotReadyTests {
    private static let account = Account(
        user: "testUser", id: "testUserId", serverUrl: "https://mock.nc.com", password: "abcd"
    )

    private let suiteName = "com.nextcloud.DatabaseNotReadyTests.\(UUID().uuidString)"
    private let globalDefaults: UserDefaults
    private let fileProviderExtension: FileProviderExtension

    init() throws {
        globalDefaults = try #require(UserDefaults(suiteName: suiteName))
        let domain = NSFileProviderDomain(identifier: NSFileProviderDomainIdentifier(UUID().uuidString), displayName: "Test")
        fileProviderExtension = FileProviderExtension(domain: domain, ncKit: .shared, globalDefaults: globalDefaults)
        fileProviderExtension.ncAccount = Self.account
    }

    deinit {
        fileProviderExtension.invalidate()
        globalDefaults.removePersistentDomain(forName: suiteName)
    }

    @Test("Providing an enumerator is refused as not authenticated.")
    func enumerator() throws {
        // Setup has published the account but not yet assigned the database manager.
        try #require(fileProviderExtension.ncAccount == Self.account)
        try #require(fileProviderExtension.dbManager == nil)
        #expect(throws: NSFileProviderError(.notAuthenticated)) {
            _ = try fileProviderExtension.enumerator(for: .workingSet, request: NSFileProviderRequest())
        }
    }
}
