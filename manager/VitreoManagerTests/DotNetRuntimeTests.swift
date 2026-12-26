// SPDX-License-Identifier: LGPL-2.1-only

import Foundation
import XCTest
@testable import VitreoManager

final class RuntimeNeedLineTests: XCTestCase {
    // The engine's format, from src/winapi/system/mscoree/mscoree_shim.hpp
    // (`runtime_needed_line`) and its test MscoreeShim.RuntimeNeededLine.
    func testParsesTheEngineLine() {
        let line = "[vitreo] runtime-needed: mono arch=x86 clr=v2.0.50727 "
            + "image=C:\\Program Files (x86)\\App\\a b.exe"
        XCTAssertEqual(
            RuntimeNeedDetector.parse(line: line),
            RuntimeNeed(
                architecture: .x86, clrVersion: "v2.0.50727",
                image: "C:\\Program Files (x86)\\App\\a b.exe"))
        XCTAssertEqual(
            RuntimeNeedDetector.parse(
                line: "[vitreo] runtime-needed: mono arch=x64 clr=v4.0.30319 image=C:\\a.exe\r"),
            RuntimeNeed(architecture: .x64, clrVersion: "v4.0.30319", image: "C:\\a.exe"))
    }

    func testRejectsOtherLines() {
        for line in [
            "",
            "[vitreo] mscoree: no Microsoft .NET runtime in this capsule runs C:\\a.exe",
            "[vitreo] runtime-needed: mono arch=arm64 clr=v2.0.50727 image=C:\\a.exe",
            "[vitreo] runtime-needed: mono arch=x86 image=C:\\a.exe",
            "[vitreo] runtime-needed: mono arch=x86 clr=v2.0.50727",
            "[vitreo] runtime-needed: mono arch=x86 clr=v2.0.50727 image=",
        ] {
            XCTAssertNil(RuntimeNeedDetector.parse(line: line), line)
        }
    }

    func testScansLogOutput() {
        let text = """
            [module] loaded mscoree.dll
            [1234.log]
            [vitreo] runtime-needed: mono arch=x64 clr=v2.0.50727 image=C:\\Tools\\t.exe
            guest-exit pid=1 exit_code=0x80131701
            """
        XCTAssertEqual(
            RuntimeNeedDetector.scan(text),
            [RuntimeNeed(architecture: .x64, clrVersion: "v2.0.50727", image: "C:\\Tools\\t.exe")])
        XCTAssertTrue(RuntimeNeedDetector.scan("nothing here\n").isEmpty)
    }

    func testFrameworkNames() {
        XCTAssertEqual(
            RuntimeNeed(architecture: .x86, clrVersion: "v2.0.50727", image: "a").frameworkName,
            ".NET Framework 3.5")
        XCTAssertEqual(
            RuntimeNeed(architecture: .x86, clrVersion: "v1.1.4322", image: "a").frameworkName,
            ".NET Framework runtime v1.1.4322")
    }

    func testMissingRuntimeExitCodes() {
        XCTAssertTrue(WindowsExitCode.isMissingRuntime(Int32(bitPattern: 0x8013_1700)))
        XCTAssertTrue(WindowsExitCode.isMissingRuntime(Int32(bitPattern: 0x8013_1701)))
        XCTAssertFalse(WindowsExitCode.isMissingRuntime(0))
        XCTAssertFalse(WindowsExitCode.isMissingRuntime(Int32(bitPattern: 0xC000_0005)))
    }
}

final class RuntimePreflightTests: XCTestCase {
    private var root: URL!
    private var cDrive: URL { root.appendingPathComponent("drives/c") }

    override func setUpWithError() throws {
        root = FileManager.default.temporaryDirectory
            .appendingPathComponent("vitreo-runtime-tests-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: cDrive, withIntermediateDirectories: true)
    }

    override func tearDownWithError() throws {
        try? FileManager.default.removeItem(at: root)
    }

    @discardableResult
    private func put(_ relative: String, _ data: Data = Data([0])) throws -> URL {
        let url = cDrive.appendingPathComponent(relative)
        try FileManager.default.createDirectory(
            at: url.deletingLastPathComponent(), withIntermediateDirectories: true)
        try data.write(to: url)
        return url
    }

    // COMIMAGE_FLAGS_ILONLY 0x1, _32BITREQUIRED 0x2, _32BITPREFERRED 0x20000
    // (ECMA-335 II.25.3.3.1, corhdr.h).
    func testProcessArchitecture() {
        func arch(plus: Bool, flags: UInt32) -> MonoArchitecture {
            RuntimeNeedDetector.processArchitecture(of: PEInspector.CLRImage(
                metadataVersion: "v2.0.50727", flags: flags, isPE32Plus: plus))
        }
        XCTAssertEqual(arch(plus: true, flags: 0x1), .x64)
        XCTAssertEqual(arch(plus: false, flags: 0x1), .x64, "AnyCPU runs 64-bit")
        XCTAssertEqual(arch(plus: false, flags: 0x3), .x86, "/platform:x86")
        XCTAssertEqual(arch(plus: false, flags: 0x2_0003), .x86, "32-bit preferred")
        XCTAssertEqual(arch(plus: false, flags: 0x0), .x86, "mixed mode is a native image")
    }

    func testReadsFlagsAndFormat() throws {
        let x86 = try put("a.exe", SyntheticPE.image(
            plus: false, metadataVersion: "v2.0.50727", corFlags: 0x3))
        XCTAssertEqual(
            PEInspector.clrImage(at: x86),
            PEInspector.CLRImage(metadataVersion: "v2.0.50727", flags: 0x3, isPE32Plus: false))
        let x64 = try put("b.exe", SyntheticPE.image(
            plus: true, metadataVersion: "v4.0.30319", corFlags: 0x1))
        XCTAssertEqual(
            PEInspector.clrImage(at: x64),
            PEInspector.CLRImage(metadataVersion: "v4.0.30319", flags: 0x1, isPE32Plus: true))
    }

    func testNativeProgramNeedsNothing() throws {
        let exe = try put("native.exe", SyntheticPE.image(plus: false, metadataVersion: nil))
        XCTAssertNil(RuntimeNeedDetector.preflight(executable: exe, cDrive: cDrive))
    }

    func testV2ProgramInBareCapsuleNeedsMono() throws {
        let exe = try put("App/app.exe", SyntheticPE.image(
            plus: false, metadataVersion: "v2.0.50727", corFlags: 0x3))
        XCTAssertEqual(
            RuntimeNeedDetector.preflight(executable: exe, cDrive: cDrive),
            RuntimeNeed(architecture: .x86, clrVersion: "v2.0.50727", image: exe.path))
    }

    func testV2ProgramWithOnlyNet4StillNeedsMono() throws {
        try put("Windows/Microsoft.NET/Framework/v4.0.30319/mscoreei.dll")
        try put("Windows/Microsoft.NET/Framework/v4.0.30319/clr.dll")
        let exe = try put("App/app.exe", SyntheticPE.image(
            plus: false, metadataVersion: "v2.0.50727", corFlags: 0x3))
        XCTAssertNotNil(RuntimeNeedDetector.preflight(executable: exe, cDrive: cDrive))
    }

    func testConfigAcceptingV4IsServedByNet4() throws {
        try put("Windows/Microsoft.NET/Framework/v4.0.30319/mscoreei.dll")
        let exe = try put("App/app.exe", SyntheticPE.image(
            plus: false, metadataVersion: "v2.0.50727", corFlags: 0x3))
        try put("App/app.exe.config", Data("""
            <configuration><startup>
              <supportedRuntime version="v2.0.50727"/>
              <supportedRuntime version="v4.0" sku=".NETFramework,Version=v4.0"/>
            </startup></configuration>
            """.utf8))
        XCTAssertNil(RuntimeNeedDetector.preflight(executable: exe, cDrive: cDrive))
    }

    func testConfigCommentsAreSkipped() {
        XCTAssertTrue(RuntimeNeedDetector.configSupportsV4(
            "<startup><supportedRuntime version='v4.0.30319'/></startup>"))
        XCTAssertFalse(RuntimeNeedDetector.configSupportsV4(
            "<startup><!-- <supportedRuntime version=\"v4.0\"/> -->"
            + "<supportedRuntime version=\"v2.0.50727\"/></startup>"))
        XCTAssertFalse(RuntimeNeedDetector.configSupportsV4("<startup><!-- unterminated"))
    }

    func testInstalledBuiltForRuntimeServesIt() throws {
        try put("Windows/Microsoft.NET/Framework/v4.0.30319/mscoreei.dll")
        try put("Windows/Microsoft.NET/Framework/v2.0.50727/mscorwks.dll")
        let exe = try put("App/app.exe", SyntheticPE.image(
            plus: false, metadataVersion: "v2.0.50727", corFlags: 0x3))
        XCTAssertNil(RuntimeNeedDetector.preflight(executable: exe, cDrive: cDrive))
    }

    func testV4ProgramIsServedByNet4AndNeedsMonoWithoutIt() throws {
        let exe = try put("App/app.exe", SyntheticPE.image(
            plus: true, metadataVersion: "v4.0.30319", corFlags: 0x1))
        XCTAssertEqual(
            RuntimeNeedDetector.preflight(executable: exe, cDrive: cDrive)?.architecture, .x64)
        // The 32-bit framework does not serve a 64-bit process.
        try put("Windows/Microsoft.NET/Framework/v4.0.30319/mscoreei.dll")
        XCTAssertNotNil(RuntimeNeedDetector.preflight(executable: exe, cDrive: cDrive))
        try put("Windows/Microsoft.NET/Framework64/v4.0.30319/mscoreei.dll")
        XCTAssertNil(RuntimeNeedDetector.preflight(executable: exe, cDrive: cDrive))
    }

    func testInstalledMonoOfTheSameBitnessServesIt() throws {
        let exe = try put("App/app.exe", SyntheticPE.image(
            plus: false, metadataVersion: "v2.0.50727", corFlags: 0x3))
        try put("Program Files/Mono/bin/mono-2.0-sgen.dll")  // 64-bit Mono: wrong one
        XCTAssertNotNil(RuntimeNeedDetector.preflight(executable: exe, cDrive: cDrive))
        try put("Program Files (x86)/Mono/bin/mono-2.0-sgen.dll")
        XCTAssertNil(RuntimeNeedDetector.preflight(executable: exe, cDrive: cDrive))
    }
}

final class MonoInstallerTests: XCTestCase {
    private var root: URL!
    private var cDrive: URL { root.appendingPathComponent("drives/c") }
    private var cache: URL { root.appendingPathComponent("cache") }
    private var sources: URL { root.appendingPathComponent("sources") }

    override func setUpWithError() throws {
        root = FileManager.default.temporaryDirectory
            .appendingPathComponent("vitreo-mono-tests-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: cDrive, withIntermediateDirectories: true)
        try FileManager.default.createDirectory(at: sources, withIntermediateDirectories: true)
        try Data("class A {}".utf8).write(to: sources.appendingPathComponent("A.cs"))
        try Data("class B {}".utf8).write(to: sources.appendingPathComponent("B.cs"))
    }

    override func tearDownWithError() throws {
        try? FileManager.default.removeItem(at: root)
    }

    /// Records guest runs; `onRun` plays the guest's part on the file system.
    private final class Recorder: @unchecked Sendable {
        var runs: [[String]] = []
        var downloads = 0
        var phases: [MonoInstaller.Phase] = []
        let lock = NSLock()
    }

    private func installer(
        _ recorder: Recorder, payload: Data,
        onRun: @escaping @Sendable ([String]) -> Int32,
        sources: URL?
    ) -> MonoInstaller {
        MonoInstaller(
            cacheDirectory: cache, browserEngineSources: sources,
            download: { _, destination, progress in
                recorder.lock.withLock { recorder.downloads += 1 }
                progress(1)
                try payload.write(to: destination)
            },
            runGuest: { _, arguments in
                recorder.lock.withLock { recorder.runs.append(arguments) }
                return onRun(arguments)
            })
    }

    func testPinnedPackages() {
        let x86 = MonoDistribution.package(for: .x86)
        let x64 = MonoDistribution.package(for: .x64)
        XCTAssertEqual(x86.url.host, "download.mono-project.com")
        XCTAssertEqual(x64.url.host, "download.mono-project.com")
        XCTAssertEqual(x86.url.scheme, "https")
        XCTAssertEqual(x86.sha256.count, 64)
        XCTAssertEqual(x64.sha256.count, 64)
        XCTAssertEqual(x86.installDirectory, ["Program Files (x86)", "Mono"])
        XCTAssertEqual(x64.installDirectory, ["Program Files", "Mono"])
    }

    func testWrongDownloadIsDeletedAndNeverRun() async throws {
        let recorder = Recorder()
        let subject = installer(
            recorder, payload: Data("not the installer".utf8), onRun: { _ in 0 },
            sources: sources)
        do {
            try await subject.install(.x86, cDrive: cDrive, progress: { _ in })
            XCTFail("a download with the wrong digest must not be installed")
        } catch let failure as MonoInstaller.Failure {
            guard case .digestMismatch(let expected, _) = failure else {
                return XCTFail("unexpected failure \(failure)")
            }
            XCTAssertEqual(expected, MonoDistribution.package(for: .x86).sha256)
        }
        XCTAssertTrue(recorder.runs.isEmpty)
        XCTAssertFalse(FileManager.default.fileExists(
            atPath: cache.appendingPathComponent(
                MonoDistribution.package(for: .x86).fileName).path))
    }

    func testCompilerFailureIsReportedAndInstalledMonoIsNotDownloadedAgain() async throws {
        let recorder = Recorder()
        let subject = installer(
            recorder, payload: Data(), onRun: { _ in 1 }, sources: sources)
        // Mono "already installed": only the browser engine stage runs, and
        // its compiler fails.
        try FileManager.default.createDirectory(
            at: MonoDistribution.runtimeLibrary(for: .x86, cDrive: cDrive)
                .deletingLastPathComponent(),
            withIntermediateDirectories: true)
        try Data([0]).write(to: MonoDistribution.runtimeLibrary(for: .x86, cDrive: cDrive))
        do {
            try await subject.install(.x86, cDrive: cDrive, progress: { _ in })
            XCTFail("a failed compile must be reported")
        } catch let failure as MonoInstaller.Failure {
            guard case .browserEngine = failure else {
                return XCTFail("unexpected failure \(failure)")
            }
        }
        XCTAssertEqual(recorder.downloads, 0, "an installed Mono is not downloaded again")
        XCTAssertFalse(FileManager.default.fileExists(
            atPath: MonoInstaller.browserEngineLibrary(.x86, cDrive: cDrive).path))
    }

    func testBrowserEngineIsBuiltInstalledAndStamped() async throws {
        let recorder = Recorder()
        let drive = cDrive
        let subject = installer(recorder, payload: Data(), onRun: { arguments in
            // The compiler writes its output in the working directory.
            guard arguments.contains("-out:mono-webkit.dll") else { return 1 }
            let build = MonoInstaller.hostBuildDirectory(cDrive: drive)
            let copied = ["A.cs", "B.cs"].allSatisfy {
                FileManager.default.fileExists(atPath: build.appendingPathComponent($0).path)
            }
            guard copied else { return 2 }
            try? Data("IL".utf8).write(to: build.appendingPathComponent("mono-webkit.dll"))
            return 0
        }, sources: sources)
        let library = MonoDistribution.runtimeLibrary(for: .x64, cDrive: cDrive)
        try FileManager.default.createDirectory(
            at: library.deletingLastPathComponent(), withIntermediateDirectories: true)
        try Data([0]).write(to: library)

        try await subject.install(.x64, cDrive: cDrive, progress: { _ in })

        XCTAssertEqual(recorder.runs.count, 1)
        let run = try XCTUnwrap(recorder.runs.first)
        XCTAssertEqual(run, MonoInstaller.compileArguments(
            .x64, cDrive: cDrive, sourceNames: ["A.cs", "B.cs"]))
        XCTAssertTrue(run.contains("C:\\Program Files\\Mono\\lib\\mono\\4.5\\mcs.exe"))
        XCTAssertTrue(run.contains(
            "-r:C:\\Program Files\\Mono\\lib\\mono\\4.5\\Mono.WebBrowser.dll"))
        XCTAssertEqual(
            try Data(contentsOf: MonoInstaller.browserEngineLibrary(.x64, cDrive: cDrive)),
            Data("IL".utf8))
        XCTAssertTrue(MonoInstaller.browserEngineIsCurrent(
            .x64, cDrive: cDrive, sources: sources))

        // Unchanged sources: nothing is rebuilt.
        try await subject.install(.x64, cDrive: cDrive, progress: { _ in })
        XCTAssertEqual(recorder.runs.count, 1)

        // Changed sources: the stamp no longer matches and it is rebuilt.
        try Data("class A { int x; }".utf8).write(to: sources.appendingPathComponent("A.cs"))
        XCTAssertFalse(MonoInstaller.browserEngineIsCurrent(
            .x64, cDrive: cDrive, sources: sources))
        try await subject.install(.x64, cDrive: cDrive, progress: { _ in })
        XCTAssertEqual(recorder.runs.count, 2)
    }

    func testMissingSourcesLeaveMonoInstalledWithAWarning() async throws {
        let recorder = Recorder()
        let subject = installer(recorder, payload: Data(), onRun: { _ in 0 }, sources: nil)
        let library = MonoDistribution.runtimeLibrary(for: .x86, cDrive: cDrive)
        try FileManager.default.createDirectory(
            at: library.deletingLastPathComponent(), withIntermediateDirectories: true)
        try Data([0]).write(to: library)
        do {
            try await subject.install(.x86, cDrive: cDrive, progress: { _ in })
            XCTFail("expected the browser engine warning")
        } catch let failure as MonoInstaller.Failure {
            guard case .browserEngine = failure else {
                return XCTFail("unexpected failure \(failure)")
            }
        }
        XCTAssertTrue(recorder.runs.isEmpty)
    }

    /// The real thing, against a real capsule and the real download site.
    /// Opt in: VITREO_MONO_INTEGRATION_CAPSULE=<capsule name>, optionally
    /// VITREO_MONO_INTEGRATION_ARCH=x64, VITREO_ENGINE=<path to vitreo>.
    func testIntegrationInstallsIntoACapsule() async throws {
        let environment = ProcessInfo.processInfo.environment
        guard let capsule = environment["VITREO_MONO_INTEGRATION_CAPSULE"] else {
            throw XCTSkip("set VITREO_MONO_INTEGRATION_CAPSULE to run")
        }
        let architecture = MonoArchitecture(
            rawValue: environment["VITREO_MONO_INTEGRATION_ARCH"] ?? "x86") ?? .x86
        let engine = environment["VITREO_ENGINE"] ?? "/usr/local/bin/vitreo"
        let repository = URL(fileURLWithPath: #filePath)
            .deletingLastPathComponent().deletingLastPathComponent()
            .deletingLastPathComponent()
        let drive = FileManager.default.homeDirectoryForCurrentUser
            .appendingPathComponent(".vitreo/capsules/\(capsule)/drives/c")
        let subject = MonoInstaller(
            cacheDirectory: MonoInstaller.defaultCacheDirectory,
            browserEngineSources: repository.appendingPathComponent("src/dotnet/mono-webkit"),
            download: MonoDownload.urlSession,
            runGuest: { title, arguments in
                // No pipes: the Windows Installer service outlives the run
                // and would hold them open.
                let process = Process()
                process.executableURL = URL(fileURLWithPath: engine)
                process.arguments = ["run", "--capsule", capsule] + arguments
                process.standardOutput = FileHandle.nullDevice
                process.standardError = FileHandle.nullDevice
                let code: Int32 = await withCheckedContinuation { continuation in
                    process.terminationHandler = {
                        continuation.resume(returning: $0.terminationStatus)
                    }
                    do { try process.run() } catch { continuation.resume(returning: -1) }
                }
                print("[\(title)] exit \(code)")
                return code
            })
        try await subject.install(architecture, cDrive: drive, progress: { phase in
            if case .downloading = phase { return }
            print("phase: \(phase)")
        })
        XCTAssertTrue(MonoDistribution.isInstalled(architecture, cDrive: drive))
        XCTAssertTrue(FileManager.default.fileExists(
            atPath: MonoInstaller.browserEngineLibrary(architecture, cDrive: drive).path))
    }
}

final class PipeDrainTests: XCTestCase {
    /// A finished operation must not wait for a pipe another process still
    /// holds open (VitreoService.startManagedProcess).
    func testReadAvailableDoesNotWaitForEndOfFile() throws {
        let pipe = Pipe()
        pipe.fileHandleForWriting.write(Data("tail of the log\n".utf8))
        // The write end stays open, as it does while a guest process lingers.
        let started = Date()
        let data = VitreoService.readAvailable(pipe.fileHandleForReading)
        XCTAssertEqual(String(decoding: data, as: UTF8.self), "tail of the log\n")
        XCTAssertLessThan(Date().timeIntervalSince(started), 1)
        XCTAssertTrue(VitreoService.readAvailable(pipe.fileHandleForReading).isEmpty)
        try pipe.fileHandleForWriting.close()
    }
}

@MainActor
final class RuntimeOfferWindowTests: XCTestCase {
    /// A program opened from Finder has no Manager window to hold the sheet,
    /// so the offer gets a window of its own (VitreoAppDelegate).
    func testOfferIsShownInItsOwnWindowAndDismissed() {
        let service = VitreoService()
        let offer = VitreoService.RuntimeOffer(
            title: "Program", capsule: "games",
            need: RuntimeNeed(
                architecture: .x86, clrVersion: "v2.0.50727", image: "C:\\App\\P.exe"),
            beforeLaunch: true, relaunch: .none)
        let presenter = RuntimeOfferWindowPresenter()
        presenter.present(offer, service: service)
        let shown = NSApplication.shared.windows.filter {
            RuntimeOfferWindowPresenter.isOfferWindow($0) && $0.isVisible
        }
        XCTAssertEqual(shown.count, 1)
        XCTAssertFalse(shown.first?.styleMask.contains(.closable) ?? true)
        XCTAssertEqual(presenter.presentedOfferID, offer.id)

        // Presenting the same offer again does not stack a second window.
        presenter.present(offer, service: service)
        XCTAssertEqual(NSApplication.shared.windows.filter {
            RuntimeOfferWindowPresenter.isOfferWindow($0) && $0.isVisible
        }.count, 1)

        presenter.dismiss()
        XCTAssertNil(presenter.presentedOfferID)
        XCTAssertFalse(NSApplication.shared.windows.contains {
            RuntimeOfferWindowPresenter.isOfferWindow($0) && $0.isVisible
        })
    }
}
