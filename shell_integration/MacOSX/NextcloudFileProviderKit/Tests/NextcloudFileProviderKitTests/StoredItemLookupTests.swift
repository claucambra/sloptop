//  SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors
//  SPDX-License-Identifier: GPL-2.0-or-later

@preconcurrency import Alamofire
@preconcurrency import FileProvider
import Foundation
@testable import NextcloudFileProviderKit
import NextcloudFileProviderKitMocks
@testable import NextcloudKit
import os
import Testing
@testable import TestInterface

struct StoredItemLookupTests {
    enum ChildState: CaseIterable {
        case live, deleted, absent
    }

    enum ParentResponse: CaseIterable {
        case folder, file, empty
    }

    @Test(arguments: ParentResponse.allCases)
    func itemLookupOnlyAcceptsADirectoryAsTheRemoteParent(response: ParentResponse) async throws {
        let host = "\(UUID().uuidString.lowercased()).example.invalid"
        let account = Account(user: "login", id: "user-id", serverUrl: "https://" + host, password: "test")
        let directory = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString, isDirectory: true)
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: directory) }
        let defaultsName = "StoredItemLookupTests.\(UUID().uuidString)"
        let defaults = try #require(UserDefaults(suiteName: defaultsName))
        defer { defaults.removePersistentDomain(forName: defaultsName) }
        let manager = try FilesDatabaseManager(
            account: account,
            databaseDirectory: directory,
            fileProviderDomainIdentifier: .init(UUID().uuidString),
            log: FileProviderLogMock(),
            defaults: defaults
        )
        let identifier = NSFileProviderItemIdentifier("known-child")
        let child = DatabaseTestSuites.makeFile(
            ocId: identifier.rawValue,
            fileName: "report.pdf",
            serverUrl: account.davFilesUrl + "/uncached-parent",
            account: account
        )
        try manager.insertForTesting(child)
        try #require(manager.parentItemIdentifierFromMetadata(child) == nil)

        let parentURL = try #require(URL(string: child.serverUrl))
        let capabilitiesURL = try #require(URL(string: account.serverUrl + "/ocs/v1.php/cloud/capabilities"))
        let capabilities = Data(#"{"ocs":{"meta":{"status":"ok","statuscode":100,"message":"OK"},"data":{"version":{"string":"32.0.5","minor":0,"micro":5,"major":32},"capabilities":{}}}}"#.utf8)
        let href = parentURL.path + (response == .folder ? "/" : "")
        let resourceType = response == .folder ? "<d:collection/>" : ""
        let result = response == .empty ? "" : """
        <d:response>
          <d:href>\(href)</d:href>
          <d:propstat>
            <d:prop>
              <d:resourcetype>\(resourceType)</d:resourcetype>
              <d:getetag>"parent-version"</d:getetag>
              <oc:id>remote-parent-id</oc:id>
              <oc:fileid>42</oc:fileid>
            </d:prop>
            <d:status>HTTP/1.1 200 OK</d:status>
          </d:propstat>
        </d:response>
        """
        let multistatus = """
        <d:multistatus xmlns:d="DAV:" xmlns:oc="http://owncloud.org/ns">
        \(result)
        </d:multistatus>
        """
        MockHTTPURLProtocol.setResponse(for: capabilitiesURL, statusCode: 200, body: capabilities)
        MockHTTPURLProtocol.setResponse(for: parentURL, statusCode: 207, body: Data(multistatus.utf8))
        defer {
            MockHTTPURLProtocol.removeResponse(for: capabilitiesURL)
            MockHTTPURLProtocol.removeResponse(for: parentURL)
        }

        let remote = NextcloudKit()
        let configuration = URLSessionConfiguration.ephemeral
        configuration.protocolClasses = [MockHTTPURLProtocol.self]
        let session = NKSession(
            nkCommonInstance: remote.nkCommonInstance,
            urlBase: account.serverUrl,
            user: account.username,
            userId: account.id,
            password: account.password,
            account: account.ncKitAccount,
            userAgent: "FileProvider-test",
            groupIdentifier: "",
            httpMaximumConnectionsPerHost: 1,
            httpMaximumConnectionsPerHostInDownload: 1,
            httpMaximumConnectionsPerHostInUpload: 1,
            sessionDataOverride: Alamofire.Session(configuration: configuration)
        )
        remote.nkCommonInstance.nksessions = SynchronizedNKSessionArray([session])

        // Verify the wire fixture independently, so a parser failure cannot pass the file case.
        let parsed = await remote.readFileOrFolderAsync(
            serverUrlFileName: child.serverUrl, depth: "0", account: account.ncKitAccount
        )
        try #require(parsed.error == .success)
        try #require(parsed.responseData?.response?.statusCode == 207)
        let listed = try #require(parsed.files)
        if response == .empty {
            try #require(listed.isEmpty)
        } else {
            try #require(listed.count == 1)
            let candidate = try #require(listed.first)
            try #require(candidate.ocId == "remote-parent-id")
            try #require(candidate.directory == (response == .folder))
            try #require(candidate.serverUrl + "/" + candidate.fileName == child.serverUrl)
        }

        do {
            let item = try await Item.resolveStoredItem(
                identifier: identifier,
                account: account,
                remoteInterface: remote,
                dbManager: manager,
                log: FileProviderLogMock()
            )
            #expect(response == .folder, "A non-directory or empty reply must not resolve as the child's parent.")
            #expect(item.parentItemIdentifier == NSFileProviderItemIdentifier("remote-parent-id"))
        } catch {
            #expect(response != .folder)
            #expect((error as? NSFileProviderError)?.code == .cannotSynchronize)
        }

        #expect(MockHTTPURLProtocol.requests(for: parentURL).map(\.httpMethod) == ["PROPFIND", "PROPFIND"])
        let storedChild = try #require(manager.itemMetadata(identifier))
        #expect(storedChild.remotePath() == child.remotePath())
        #expect(!storedChild.deleted)
        if response == .folder {
            #expect(manager.itemMetadata(ocId: "remote-parent-id")?.directory == true)
        } else {
            #expect(manager.itemMetadata(ocId: "remote-parent-id") == nil)
        }
    }

    @Test func parentFallbackKeepsTheCanonicalDirectoryOfAValidAlias() async throws {
        let account = Account(user: UUID().uuidString, id: "user-id", serverUrl: "https://lookup.invalid", password: "test")
        let directory = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString, isDirectory: true)
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: directory) }
        let defaultsName = "StoredItemLookupTests.\(UUID().uuidString)"
        let defaults = try #require(UserDefaults(suiteName: defaultsName))
        defer { defaults.removePersistentDomain(forName: defaultsName) }
        let manager = try FilesDatabaseManager(
            account: account,
            databaseDirectory: directory,
            fileProviderDomainIdentifier: .init(UUID().uuidString),
            log: FileProviderLogMock(),
            defaults: defaults
        )

        func makeRemoteFolder(_ id: String, named name: String, below parent: MockRemoteItem) -> MockRemoteItem {
            let folder = MockRemoteItem(
                identifier: id,
                versionIdentifier: "folder-version",
                name: name,
                remotePath: parent.remotePath + "/" + name,
                directory: true,
                account: account.ncKitAccount,
                username: account.username,
                userId: account.id,
                serverUrl: account.serverUrl
            )
            folder.parent = parent
            parent.children.append(folder)
            return folder
        }

        let root = MockRemoteItem.rootItem(account: account)
        let canonical = makeRemoteFolder("shared-folder", named: "Canonical", below: root)
        let otherParent = makeRemoteFolder("other-parent", named: "Other", below: root)
        let alias = makeRemoteFolder(canonical.identifier, named: canonical.name, below: otherParent)
        try manager.insertForTesting(canonical.toItemMetadata(account: account))
        let identifier = NSFileProviderItemIdentifier("known-child")
        let child = DatabaseTestSuites.makeFile(
            ocId: identifier.rawValue,
            fileName: "report.pdf",
            serverUrl: alias.remotePath,
            account: account
        )
        try manager.insertForTesting(child)
        try #require(manager.parentItemIdentifierFromMetadata(child) == nil)
        let storedCanonical = try #require(manager.itemMetadata(ocId: canonical.identifier))
        try #require(storedCanonical.remotePath() == canonical.remotePath)
        let storedChild = try #require(manager.itemMetadata(identifier))

        let remote = MockRemoteInterface(account: account, rootItem: root)
        let reads = OSAllocatedUnfairLock(initialState: [String]())
        remote.enumerateCallHandler = { path, _, _, _, _, _, _, _ in
            reads.withLock { $0.append(path) }
        }

        let item = try await Item.resolveStoredItem(
            identifier: identifier,
            account: account,
            remoteInterface: remote,
            dbManager: manager,
            log: FileProviderLogMock()
        )

        #expect(reads.withLock { $0 } == [alias.remotePath, canonical.remotePath])
        #expect(item.parentItemIdentifier == NSFileProviderItemIdentifier(canonical.identifier))
        #expect(manager.itemMetadata(ocId: canonical.identifier) == storedCanonical)
        #expect(manager.itemMetadata(identifier) == storedChild)
    }

    @Test(arguments: ChildState.allCases)
    func itemLookupDistinguishesAnUnresolvedParentFromAMissingChild(state: ChildState) async throws {
        let account = Account(user: UUID().uuidString, id: "current", serverUrl: "https://lookup.invalid", password: "password")
        let previous = Account(user: account.username, id: "previous", serverUrl: account.serverUrl, password: account.password)
        let domain = NSFileProviderDomain(identifier: .init(UUID().uuidString), displayName: "Lookup test")
        let directory = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString, isDirectory: true)
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: directory) }
        let manager = try FilesDatabaseManager(
            account: account,
            databaseDirectory: directory,
            fileProviderDomainIdentifier: domain.identifier,
            log: FileProviderLogMock()
        )
        let provider = FileProviderExtension(domain: domain)
        defer { provider.invalidate() }
        provider.ncAccount = account
        provider.dbManager = manager

        let identifier = NSFileProviderItemIdentifier("known-child")
        if state != .absent {
            var child = DatabaseTestSuites.makeFile(
                ocId: identifier.rawValue,
                fileName: "report.pdf",
                serverUrl: previous.davFilesUrl + "/uncached-parent",
                account: previous
            )
            child.deleted = state == .deleted
            try manager.insertForTesting(child)
            try #require(manager.parentItemIdentifierFromMetadata(child) == nil)
        }

        let (hasItem, errorCode): (Bool, NSFileProviderError.Code?) = await withCheckedContinuation { continuation in
            _ = provider.item(for: identifier, request: NSFileProviderRequest()) { item, error in
                continuation.resume(returning: (item != nil, (error as? NSFileProviderError)?.code))
            }
        }

        #expect(!hasItem)
        #expect(errorCode == (state == .live ? .cannotSynchronize : .noSuchItem))
        if state == .live {
            #expect(manager.itemMetadata(identifier)?.deleted == false)
        }
    }
}

/// The mutation callbacks read the same process-wide blockSync setting as the tests in this serialized suite.
extension BlockSyncTests {
    enum StoredItemMutation {
        case modify, delete
    }

    @Test(arguments: [
        (StoredItemMutation.modify, false),
        (.modify, true),
        (.delete, true)
    ])
    func mutationDistinguishesAnUnresolvedParentFromAMissingChild(
        mutation: StoredItemMutation,
        childExists: Bool
    ) async throws {
        let host = "\(UUID().uuidString.lowercased()).example.invalid"
        let account = Account(user: "login", id: "user-id", serverUrl: "https://" + host, password: "test")
        let domain = NSFileProviderDomain(identifier: .init(UUID().uuidString), displayName: "Lookup test")
        let directory = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString, isDirectory: true)
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: directory) }
        let manager = try FilesDatabaseManager(
            account: account,
            databaseDirectory: directory,
            fileProviderDomainIdentifier: domain.identifier,
            log: FileProviderLogMock()
        )
        let remote = NextcloudKit()
        let provider = FileProviderExtension(domain: domain, ncKit: remote)
        defer { provider.invalidate() }
        provider.ncAccount = account
        provider.dbManager = manager
        provider.ignoredFiles = IgnoredFilesMatcher(ignoreList: [], log: FileProviderLogMock())

        let identifier = NSFileProviderItemIdentifier("known-child")
        let child = DatabaseTestSuites.makeFile(
            ocId: identifier.rawValue,
            fileName: "report.pdf",
            serverUrl: account.davFilesUrl + "/uncached-parent",
            account: account
        )
        if childExists {
            try manager.insertForTesting(child)
            try #require(manager.parentItemIdentifierFromMetadata(child) == nil)
        }

        let parentURL = try #require(URL(string: child.serverUrl))
        let childURL = try #require(URL(string: child.remotePath()))
        let capabilitiesURL = try #require(URL(string: account.serverUrl + "/ocs/v1.php/cloud/capabilities"))
        let capabilities = Data(#"{"ocs":{"meta":{"status":"ok","statuscode":100,"message":"OK"},"data":{"version":{"string":"32.0.5","minor":0,"micro":5,"major":32},"capabilities":{}}}}"#.utf8)
        MockHTTPURLProtocol.setResponse(for: capabilitiesURL, statusCode: 200, body: capabilities)
        MockHTTPURLProtocol.setResponse(for: parentURL, statusCode: 503, body: Data())
        MockHTTPURLProtocol.setResponse(for: childURL, statusCode: 204, body: Data())
        defer {
            MockHTTPURLProtocol.removeResponse(for: capabilitiesURL)
            MockHTTPURLProtocol.removeResponse(for: parentURL)
            MockHTTPURLProtocol.removeResponse(for: childURL)
        }

        let configuration = URLSessionConfiguration.ephemeral
        configuration.protocolClasses = [MockHTTPURLProtocol.self]
        let common = remote.nkCommonInstance
        let session = NKSession(
            nkCommonInstance: common,
            urlBase: account.serverUrl,
            user: account.username,
            userId: account.id,
            password: account.password,
            account: account.ncKitAccount,
            userAgent: "FileProvider-test",
            groupIdentifier: "",
            httpMaximumConnectionsPerHost: 1,
            httpMaximumConnectionsPerHostInDownload: 1,
            httpMaximumConnectionsPerHostInUpload: 1,
            sessionDataOverride: Alamofire.Session(configuration: configuration)
        )
        remote.nkCommonInstance.nksessions = SynchronizedNKSessionArray([session])

        let error: (any Error)? = await withCheckedContinuation { continuation in
            switch mutation {
                case .modify:
                    let renamedItem = MockFileProviderItem(identifier: identifier, filename: "renamed.pdf", isUploaded: true)
                    _ = provider.modifyItem(
                        renamedItem,
                        baseVersion: NSFileProviderItemVersion(),
                        changedFields: [.filename],
                        contents: nil,
                        request: NSFileProviderRequest()
                    ) { _, _, _, error in
                        continuation.resume(returning: error)
                    }
                case .delete:
                    _ = provider.deleteItem(
                        identifier: identifier,
                        baseVersion: NSFileProviderItemVersion(),
                        request: NSFileProviderRequest()
                    ) { error in
                        continuation.resume(returning: error)
                    }
            }
        }

        let reportedError = try #require(error as NSError?)
        #expect(MockHTTPURLProtocol.requests(for: childURL).isEmpty)
        if childExists {
            #expect(reportedError.domain == NSCocoaErrorDomain)
            #expect(reportedError.code == CocoaError.Code.xpcConnectionReplyInvalid.rawValue)
            let underlyingError = reportedError.userInfo[NSUnderlyingErrorKey] as? NSError
            #expect(underlyingError?.domain == NSFileProviderErrorDomain)
            #expect(underlyingError?.code == NSFileProviderError.cannotSynchronize.rawValue)
            #expect(MockHTTPURLProtocol.requests(for: parentURL).map(\.httpMethod) == ["PROPFIND"])
            let stored = try #require(manager.itemMetadata(identifier))
            #expect(stored.remotePath() == child.remotePath())
            #expect(!stored.deleted)
        } else {
            #expect(reportedError.domain == NSFileProviderErrorDomain)
            #expect(reportedError.code == NSFileProviderError.noSuchItem.rawValue)
            #expect(MockHTTPURLProtocol.requests(for: parentURL).isEmpty)
            #expect(manager.itemMetadata(identifier) == nil)
        }
    }

    private struct DeleteOptionsRows {
        let identifier: NSFileProviderItemIdentifier
        let child: SendableItemMetadata
        let folderBefore: SendableItemMetadata
        let childBefore: SendableItemMetadata?
    }

    private func makeDeleteOptionsRows(
        account: Account,
        manager: FilesDatabaseManager,
        hasKnownChild: Bool
    ) throws -> DeleteOptionsRows {
        let identifier = NSFileProviderItemIdentifier("folder")
        var folder = DatabaseTestSuites.makeFile(ocId: identifier.rawValue, fileName: "folder", account: account)
        folder.directory = true
        folder.visitedDirectory = hasKnownChild
        folder.uploaded = true
        folder.etag = "folder-etag"
        folder.fileId = "1234"
        try manager.insertForTesting(folder)
        try #require(manager.parentItemIdentifierFromMetadata(folder) == .rootContainer)

        let child = DatabaseTestSuites.makeFile(
            ocId: "child",
            fileName: "child.txt",
            serverUrl: folder.remotePath(),
            account: account
        )
        if hasKnownChild {
            try manager.insertForTesting(child)
        }
        let folderBefore = try #require(manager.itemMetadata(identifier))
        let childBefore = manager.itemMetadata(ocId: child.ocId)
        try #require((childBefore != nil) == hasKnownChild)
        return DeleteOptionsRows(
            identifier: identifier,
            child: child,
            folderBefore: folderBefore,
            childBefore: childBefore
        )
    }

    private func installDeleteOptionsHandlers(
        host: String,
        account: Account,
        requests: OSAllocatedUnfairLock<[URLRequest]>
    ) throws {
        let capabilitiesURL = try #require(URL(string: account.serverUrl + "/ocs/v1.php/cloud/capabilities"))
        let capabilities = Data((
            #"{"ocs":{"meta":{"status":"ok","statuscode":100,"message":"OK"},"# +
                #""data":{"version":{"string":"32.0.5","minor":0,"micro":5,"major":32},"capabilities":{}}}}"#
        ).utf8)
        MockHTTPURLProtocol.setHandlers(
            forHost: host,
            start: { http in
                requests.withLock { $0.append(http.request) }
                if http.request.url == capabilitiesURL {
                    http.respond(status: 200, headers: ["Content-Type": "application/json"], body: capabilities)
                } else if http.request.httpMethod == "DELETE" {
                    http.respond(status: 204)
                } else {
                    http.respond(status: 503)
                }
            },
            stop: { _ in }
        )
    }

    private func configureDeleteOptionsRemote(_ remote: NextcloudKit, account: Account) {
        let configuration = URLSessionConfiguration.ephemeral
        configuration.protocolClasses = [MockHTTPURLProtocol.self]
        let session = NKSession(
            nkCommonInstance: remote.nkCommonInstance,
            urlBase: account.serverUrl,
            user: account.username,
            userId: account.id,
            password: account.password,
            account: account.ncKitAccount,
            userAgent: "FileProvider-test",
            groupIdentifier: "",
            httpMaximumConnectionsPerHost: 1,
            httpMaximumConnectionsPerHostInDownload: 1,
            httpMaximumConnectionsPerHostInUpload: 1,
            sessionDataOverride: Alamofire.Session(configuration: configuration)
        )
        remote.nkCommonInstance.nksessions = SynchronizedNKSessionArray([session])
    }

    @Test(arguments: [true, false])
    func deleteItemWithoutRecursiveOptionsPreservesDirectory(hasKnownChild: Bool) async throws {
        let host = "\(UUID().uuidString.lowercased()).example.invalid"
        let account = Account(user: "login", id: "user-id", serverUrl: "https://" + host, password: "test")
        let domain = NSFileProviderDomain(identifier: .init(UUID().uuidString), displayName: "Delete options test")
        let directory = FileManager.default.temporaryDirectory
            .appendingPathComponent(UUID().uuidString, isDirectory: true)
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: directory) }
        let manager = try FilesDatabaseManager(
            account: account,
            databaseDirectory: directory,
            fileProviderDomainIdentifier: domain.identifier,
            log: FileProviderLogMock()
        )
        let remote = NextcloudKit()
        let provider = FileProviderExtension(domain: domain, ncKit: remote)
        defer { provider.invalidate() }
        provider.ncAccount = account
        provider.dbManager = manager
        provider.ignoredFiles = IgnoredFilesMatcher(ignoreList: [], log: FileProviderLogMock())

        let rows = try makeDeleteOptionsRows(account: account, manager: manager, hasKnownChild: hasKnownChild)
        let requests = OSAllocatedUnfairLock(initialState: [URLRequest]())
        try installDeleteOptionsHandlers(host: host, account: account, requests: requests)
        defer { MockHTTPURLProtocol.removeHandlers(forHost: host) }
        configureDeleteOptionsRemote(remote, account: account)

        let error: (any Error)? = await withCheckedContinuation { continuation in
            _ = provider.deleteItem(
                identifier: rows.identifier,
                baseVersion: NSFileProviderItemVersion(),
                options: [],
                request: NSFileProviderRequest()
            ) { error in
                continuation.resume(returning: error)
            }
        }

        #expect((error as? NSFileProviderError)?.code == .directoryNotEmpty)
        #expect(requests.withLock { $0.filter { $0.httpMethod == "DELETE" || $0.httpMethod == "PROPFIND" }.isEmpty })
        #expect(manager.itemMetadata(rows.identifier) == rows.folderBefore)
        #expect(manager.itemMetadata(ocId: rows.child.ocId) == rows.childBefore)
    }
}
