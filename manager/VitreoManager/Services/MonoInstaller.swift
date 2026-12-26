// SPDX-License-Identifier: LGPL-2.1-only

import CryptoKit
import Foundation

/// Installs Mono into a capsule: downloads the Mono project's installer,
/// checks it against the pinned digest, runs it in the capsule, then builds
/// Vitreo's browser engine for Mono's Windows Forms (src/dotnet/mono-webkit)
/// with the compiler that installer just put there.
///
/// The engine is compiled in the capsule rather than shipped as a binary
/// because it is built against the installed Mono's own
/// System.Windows.Forms and Mono.WebBrowser assemblies.
struct MonoInstaller: Sendable {
    enum Phase: Equatable, Sendable {
        /// Fraction in 0...1.
        case downloading(Double)
        case verifying
        case installing
        case buildingBrowserEngine
    }

    enum Failure: LocalizedError, Equatable {
        case download(String)
        case digestMismatch(expected: String, actual: String)
        case installerFailed(exitCode: Int32)
        case notInstalled(String)
        case browserEngine(String)

        var errorDescription: String? {
            switch self {
            case .download(let reason):
                return "Mono could not be downloaded: \(reason)"
            case .digestMismatch(let expected, let actual):
                return "The downloaded Mono installer is not the published file "
                    + "(SHA-256 \(actual), expected \(expected)). It was deleted "
                    + "and nothing was installed."
            case .installerFailed(let exitCode):
                return "The Mono installer exited with code "
                    + "\(VitreoService.formatWindowsExitCode(exitCode))."
            case .notInstalled(let path):
                return "The Mono installer finished, but \(path) is missing."
            case .browserEngine(let reason):
                return "Mono is installed, but Vitreo's web page component for "
                    + "it could not be built: \(reason) Programs that show web "
                    + "pages in their windows will not show them."
            }
        }
    }

    /// Fetch `url` into `destination`, reporting the fraction received.
    typealias Download = @Sendable (
        _ url: URL, _ destination: URL, _ progress: @escaping @Sendable (Double) -> Void
    ) async throws -> Void
    /// Run the engine: `vitreo run --capsule <capsule> <arguments>`; returns
    /// the guest's exit code.
    typealias RunGuest = @Sendable (_ title: String, _ arguments: [String]) async -> Int32

    /// Where downloaded installers are kept between installs.
    let cacheDirectory: URL
    /// The directory holding the browser engine's C# sources, or nil when
    /// this build of the app does not carry them.
    let browserEngineSources: URL?
    let download: Download
    let runGuest: RunGuest

    static var defaultCacheDirectory: URL {
        let caches = FileManager.default.urls(for: .cachesDirectory, in: .userDomainMask)
            .first ?? FileManager.default.temporaryDirectory
        return caches.appendingPathComponent("Vitreo/Runtimes", isDirectory: true)
    }

    static var bundledBrowserEngineSources: URL? {
        guard let url = Bundle.main.resourceURL?
            .appendingPathComponent("mono-webkit", isDirectory: true),
              !sourceFiles(in: url).isEmpty else { return nil }
        return url
    }

    // MARK: - Install

    /// Install Mono for `architecture` into the capsule whose drive C is
    /// `cDrive`. Throws `Failure`; a `.browserEngine` failure leaves Mono
    /// installed and usable.
    func install(
        _ architecture: MonoArchitecture, cDrive: URL,
        progress: @escaping @Sendable (Phase) -> Void
    ) async throws {
        let package = MonoDistribution.package(for: architecture)
        if !MonoDistribution.isInstalled(architecture, cDrive: cDrive) {
            let installer = try await fetch(package, progress: progress)
            progress(.installing)
            let exitCode = await runGuest(
                "Install Mono \(MonoDistribution.version)",
                ["--app-name", "Mono Setup", installer.path, "--", "/qn", "/norestart"])
            // msiexec: 0 is success, 3010 is success with a restart wanted.
            guard exitCode == 0 || exitCode == 3010 else {
                throw Failure.installerFailed(exitCode: exitCode)
            }
            let library = MonoDistribution.runtimeLibrary(for: architecture, cDrive: cDrive)
            guard FileManager.default.fileExists(atPath: library.path) else {
                throw Failure.notInstalled(library.path)
            }
        }
        progress(.buildingBrowserEngine)
        try await installBrowserEngine(architecture, cDrive: cDrive)
    }

    /// The verified installer file, downloaded unless a verified copy is
    /// already cached.
    func fetch(
        _ package: MonoPackage, progress: @escaping @Sendable (Phase) -> Void
    ) async throws -> URL {
        let fileManager = FileManager.default
        let destination = cacheDirectory.appendingPathComponent(package.fileName)
        if fileManager.fileExists(atPath: destination.path) {
            progress(.verifying)
            if (try? await Self.sha256(of: destination)) == package.sha256 {
                return destination
            }
            try? fileManager.removeItem(at: destination)
        }
        do {
            try fileManager.createDirectory(
                at: cacheDirectory, withIntermediateDirectories: true)
            progress(.downloading(0))
            try await download(package.url, destination) { fraction in
                progress(.downloading(min(max(fraction, 0), 1)))
            }
        } catch {
            try? fileManager.removeItem(at: destination)
            throw Failure.download(error.localizedDescription)
        }
        progress(.verifying)
        let actual: String
        do {
            actual = try await Self.sha256(of: destination)
        } catch {
            try? fileManager.removeItem(at: destination)
            throw Failure.download(error.localizedDescription)
        }
        guard actual == package.sha256 else {
            try? fileManager.removeItem(at: destination)
            throw Failure.digestMismatch(expected: package.sha256, actual: actual)
        }
        return destination
    }

    static func sha256(of file: URL) async throws -> String {
        try await Task.detached(priority: .utility) {
            let handle = try FileHandle(forReadingFrom: file)
            defer { try? handle.close() }
            var hasher = SHA256()
            while let chunk = try handle.read(upToCount: 1 << 20), !chunk.isEmpty {
                hasher.update(data: chunk)
            }
            return hasher.finalize().map { String(format: "%02x", $0) }.joined()
        }.value
    }

    // MARK: - Browser engine

    /// Where the engine looks for the browser engine beside an installed
    /// Mono (dll_registry_mscoree.cpp: `<Mono>\lib\mono\vitreo\mono-webkit.dll`).
    static func browserEngineLibrary(_ architecture: MonoArchitecture, cDrive: URL) -> URL {
        MonoDistribution.installRoot(for: architecture, cDrive: cDrive)
            .appendingPathComponent("lib/mono/vitreo/mono-webkit.dll")
    }

    /// The stamp beside an installed engine: the digest of the sources it
    /// was built from, so a newer Vitreo rebuilds it.
    static func browserEngineStamp(_ architecture: MonoArchitecture, cDrive: URL) -> URL {
        browserEngineLibrary(architecture, cDrive: cDrive)
            .deletingLastPathComponent()
            .appendingPathComponent("mono-webkit.sources.sha256")
    }

    static func sourceFiles(in directory: URL) -> [URL] {
        ((try? FileManager.default.contentsOfDirectory(
            at: directory, includingPropertiesForKeys: nil)) ?? [])
            .filter { $0.pathExtension.lowercased() == "cs" }
            .sorted { $0.lastPathComponent < $1.lastPathComponent }
    }

    /// One digest over the names and contents of the sources, in name order.
    static func sourcesDigest(_ files: [URL]) throws -> String {
        var hasher = SHA256()
        for file in files {
            hasher.update(data: Data(file.lastPathComponent.utf8))
            hasher.update(data: Data([0]))
            hasher.update(data: try Data(contentsOf: file))
        }
        return hasher.finalize().map { String(format: "%02x", $0) }.joined()
    }

    /// True when the engine built from the current sources is installed.
    static func browserEngineIsCurrent(
        _ architecture: MonoArchitecture, cDrive: URL, sources: URL
    ) -> Bool {
        guard FileManager.default.fileExists(
                atPath: browserEngineLibrary(architecture, cDrive: cDrive).path),
              let stamp = try? String(
                contentsOf: browserEngineStamp(architecture, cDrive: cDrive), encoding: .utf8),
              let digest = try? sourcesDigest(sourceFiles(in: sources))
        else { return false }
        return stamp.trimmingCharacters(in: .whitespacesAndNewlines) == digest
    }

    /// The arguments after `vitreo run --capsule <name>` that compile the
    /// engine with the installed Mono's C# compiler. The output is a managed
    /// library (IL), the same for either Mono build.
    static func compileArguments(
        _ architecture: MonoArchitecture, cDrive: URL, sourceNames: [String]
    ) -> [String] {
        let root = MonoDistribution.installRoot(for: architecture, cDrive: cDrive)
        let guestRoot = "C:\\" + MonoDistribution.package(for: architecture)
            .installDirectory.joined(separator: "\\")
        return [
            "--app-name", "Vitreo Web Component",
            "--guest-cwd", guestBuildDirectory,
            root.appendingPathComponent("bin/mono.exe").path,
            "--",
            guestRoot + "\\lib\\mono\\4.5\\mcs.exe",
            "-nologo", "-target:library", "-out:mono-webkit.dll",
            "-r:" + guestRoot + "\\lib\\mono\\4.5\\Mono.WebBrowser.dll",
            "-r:System.Windows.Forms.dll",
        ] + sourceNames
    }

    static let guestBuildDirectory = "C:\\ProgramData\\Vitreo\\mono-webkit"
    static func hostBuildDirectory(cDrive: URL) -> URL {
        cDrive.appendingPathComponent("ProgramData/Vitreo/mono-webkit", isDirectory: true)
    }

    func installBrowserEngine(_ architecture: MonoArchitecture, cDrive: URL) async throws {
        guard let sources = browserEngineSources else {
            throw Failure.browserEngine("this copy of Vitreo does not include it.")
        }
        if Self.browserEngineIsCurrent(architecture, cDrive: cDrive, sources: sources) {
            return
        }
        let fileManager = FileManager.default
        let files = Self.sourceFiles(in: sources)
        let digest: String
        let buildDirectory = Self.hostBuildDirectory(cDrive: cDrive)
        let output = buildDirectory.appendingPathComponent("mono-webkit.dll")
        do {
            digest = try Self.sourcesDigest(files)
            try? fileManager.removeItem(at: buildDirectory)
            try fileManager.createDirectory(
                at: buildDirectory, withIntermediateDirectories: true)
            for file in files {
                try fileManager.copyItem(
                    at: file,
                    to: buildDirectory.appendingPathComponent(file.lastPathComponent))
            }
        } catch {
            throw Failure.browserEngine(error.localizedDescription)
        }
        let exitCode = await runGuest(
            "Build Vitreo web component",
            Self.compileArguments(
                architecture, cDrive: cDrive,
                sourceNames: files.map(\.lastPathComponent)))
        guard exitCode == 0, fileManager.fileExists(atPath: output.path) else {
            throw Failure.browserEngine(
                "the C# compiler exited with code "
                + "\(VitreoService.formatWindowsExitCode(exitCode)).")
        }
        do {
            let library = Self.browserEngineLibrary(architecture, cDrive: cDrive)
            try fileManager.createDirectory(
                at: library.deletingLastPathComponent(), withIntermediateDirectories: true)
            try? fileManager.removeItem(at: library)
            try fileManager.copyItem(at: output, to: library)
            try digest.write(
                to: Self.browserEngineStamp(architecture, cDrive: cDrive),
                atomically: true, encoding: .utf8)
            try? fileManager.removeItem(at: buildDirectory)
        } catch {
            throw Failure.browserEngine(error.localizedDescription)
        }
    }
}

/// `MonoInstaller.Download` on URLSession, reporting progress from the
/// download task.
enum MonoDownload {
    static let urlSession: MonoInstaller.Download = { url, destination, progress in
        let delegate = ProgressDelegate(progress: progress)
        var request = URLRequest(url: url)
        request.timeoutInterval = 60
        let (temporary, response) = try await URLSession.shared.download(
            for: request, delegate: delegate)
        if let http = response as? HTTPURLResponse, !(200..<300).contains(http.statusCode) {
            try? FileManager.default.removeItem(at: temporary)
            throw URLError(
                .badServerResponse,
                userInfo: [NSLocalizedDescriptionKey: "the server answered \(http.statusCode)."])
        }
        try? FileManager.default.removeItem(at: destination)
        try FileManager.default.moveItem(at: temporary, to: destination)
    }

    private final class ProgressDelegate: NSObject, URLSessionDownloadDelegate, @unchecked Sendable {
        let progress: @Sendable (Double) -> Void
        init(progress: @escaping @Sendable (Double) -> Void) { self.progress = progress }

        func urlSession(
            _ session: URLSession, downloadTask: URLSessionDownloadTask,
            didWriteData bytesWritten: Int64, totalBytesWritten: Int64,
            totalBytesExpectedToWrite: Int64
        ) {
            guard totalBytesExpectedToWrite > 0 else { return }
            progress(Double(totalBytesWritten) / Double(totalBytesExpectedToWrite))
        }

        func urlSession(
            _ session: URLSession, downloadTask: URLSessionDownloadTask,
            didFinishDownloadingTo location: URL
        ) {}
    }
}
