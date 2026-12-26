// SPDX-License-Identifier: LGPL-2.1-only

import Foundation
import XCTest
@testable import VitreoManager

/// A minimal PE image laid out from the PE/COFF specification and ECMA-335,
/// independent of the reader under test.
enum SyntheticPE {
    /// - Parameters:
    ///   - plus: PE32+ (optional-header magic 0x20B) instead of PE32 (0x10B).
    ///   - metadataVersion: when set, the image carries a CLI header whose
    ///     metadata root names this version; when nil, it is a native image.
    static func image(
        plus: Bool, metadataVersion: String?, corFlags: UInt32 = 0
    ) -> Data {
        let peOffset = 0x80
        let optionalSize = plus ? 240 : 224          // IMAGE_OPTIONAL_HEADER{64,32}
        let directories = plus ? 112 : 96
        let sectionTable = peOffset + 24 + optionalSize
        let rawPointer = 0x400
        let sectionRVA: UInt32 = 0x2000
        var data = Data(count: rawPointer + 0x200)

        func put16(_ value: UInt16, _ at: Int) {
            data[at] = UInt8(value & 0xFF)
            data[at + 1] = UInt8(value >> 8)
        }
        func put32(_ value: UInt32, _ at: Int) {
            for index in 0..<4 {
                data[at + index] = UInt8((value >> (8 * UInt32(index))) & 0xFF)
            }
        }

        data[0] = 0x4D; data[1] = 0x5A                 // "MZ"
        put32(UInt32(peOffset), 0x3C)                  // e_lfanew
        put32(0x0000_4550, peOffset)                   // "PE\0\0"
        put16(plus ? 0x8664 : 0x014C, peOffset + 4)    // Machine
        put16(1, peOffset + 6)                         // NumberOfSections
        put16(UInt16(optionalSize), peOffset + 20)     // SizeOfOptionalHeader
        let optional = peOffset + 24
        put16(plus ? 0x20B : 0x10B, optional)          // Magic
        put32(16, optional + directories - 4)          // NumberOfRvaAndSizes

        // One section: VirtualSize, VirtualAddress, SizeOfRawData, PointerToRawData.
        put32(0x200, sectionTable + 8)
        put32(sectionRVA, sectionTable + 12)
        put32(0x200, sectionTable + 16)
        put32(UInt32(rawPointer), sectionTable + 20)

        guard let metadataVersion else { return data }
        // Data directory 14: the CLI header, at the start of the section.
        put32(sectionRVA, optional + directories + 14 * 8)
        put32(72, optional + directories + 14 * 8 + 4)
        // IMAGE_COR20_HEADER: cb, then MetaData RVA/size at offset 8.
        put32(72, rawPointer)
        put32(corFlags, rawPointer + 16)               // Flags
        let rootRVA = sectionRVA + 0x80
        put32(rootRVA, rawPointer + 8)
        put32(0x100, rawPointer + 12)
        // Metadata root: "BSJB", versions, reserved, Length, Version.
        let root = rawPointer + 0x80
        put32(0x424A_5342, root)
        put16(1, root + 4)
        put16(1, root + 6)
        let bytes = Array(metadataVersion.utf8)
        let padded = (bytes.count + 1 + 3) & ~3       // NUL-terminated, 4-aligned
        put32(UInt32(padded), root + 12)
        for (index, byte) in bytes.enumerated() { data[root + 16 + index] = byte }
        return data
    }
}

final class ClrMetadataVersionTests: XCTestCase {
    private var temporaryRoot: URL!

    override func setUpWithError() throws {
        temporaryRoot = FileManager.default.temporaryDirectory
            .appendingPathComponent("vitreo-clr-tests-\(UUID().uuidString)")
        try FileManager.default.createDirectory(
            at: temporaryRoot, withIntermediateDirectories: true)
    }

    override func tearDownWithError() throws {
        try? FileManager.default.removeItem(at: temporaryRoot)
    }

    private func write(_ data: Data, _ name: String) throws -> URL {
        let url = temporaryRoot.appendingPathComponent(name)
        try data.write(to: url)
        return url
    }

    func testReadsVersionFromPE32ManagedImage() throws {
        let url = try write(
            SyntheticPE.image(plus: false, metadataVersion: "v2.0.50727"), "a.exe")
        XCTAssertEqual(PEInspector.clrMetadataVersion(at: url), "v2.0.50727")
    }

    func testReadsVersionFromPE32PlusManagedImage() throws {
        let url = try write(
            SyntheticPE.image(plus: true, metadataVersion: "v4.0.30319"), "b.exe")
        XCTAssertEqual(PEInspector.clrMetadataVersion(at: url), "v4.0.30319")
    }

    func testNativeImagesHaveNoVersion() throws {
        let native32 = try write(
            SyntheticPE.image(plus: false, metadataVersion: nil), "c.exe")
        let native64 = try write(
            SyntheticPE.image(plus: true, metadataVersion: nil), "d.exe")
        XCTAssertNil(PEInspector.clrMetadataVersion(at: native32))
        XCTAssertNil(PEInspector.clrMetadataVersion(at: native64))
    }

    func testDamagedAndMissingFilesHaveNoVersion() throws {
        var truncated = SyntheticPE.image(plus: false, metadataVersion: "v2.0.50727")
        truncated.removeSubrange(0x420...)
        let cut = try write(truncated, "e.exe")
        let stub = try write(Data([0x4D, 0x5A]), "f.exe")
        let text = try write(Data("not a program".utf8), "g.exe")
        XCTAssertNil(PEInspector.clrMetadataVersion(at: cut))
        XCTAssertNil(PEInspector.clrMetadataVersion(at: stub))
        XCTAssertNil(PEInspector.clrMetadataVersion(at: text))
        XCTAssertNil(PEInspector.clrMetadataVersion(
            at: temporaryRoot.appendingPathComponent("missing.exe")))
    }
}

@MainActor
final class WindowsExitCodeTests: XCTestCase {
    // corerror.h: CLR_E_SHIM_RUNTIMELOAD, CLR_E_SHIM_RUNTIMEEXPORT.
    private let runtimeLoad = Int32(bitPattern: 0x8013_1700)
    private let runtimeExport = Int32(bitPattern: 0x8013_1701)

    func testRuntimeLoadNamesTheFrameworkTheProgramWasBuiltFor() {
        XCTAssertEqual(
            WindowsExitCode.explanation(
                code: runtimeLoad, title: "Demo", metadataVersion: "v2.0.50727"),
            "Demo needs .NET Framework 3.5, which is not installed in this "
                + "capsule. (Exit code 0x80131700.)")
        XCTAssertEqual(
            WindowsExitCode.explanation(
                code: runtimeLoad, title: "Demo", metadataVersion: "v4.0.30319"),
            "Demo needs .NET Framework 4, which is not installed in this "
                + "capsule. (Exit code 0x80131700.)")
    }

    func testRuntimeLoadWithUnknownOrMissingVersionStaysHonest() {
        XCTAssertEqual(
            WindowsExitCode.explanation(
                code: runtimeLoad, title: "Demo", metadataVersion: "v9.9.1"),
            "Demo needs .NET Framework runtime v9.9.1, which is not installed "
                + "in this capsule. (Exit code 0x80131700.)")
        XCTAssertEqual(
            WindowsExitCode.explanation(
                code: runtimeLoad, title: "Demo", metadataVersion: nil),
            "Demo needs a version of the .NET Framework that is not installed "
                + "in this capsule. (Exit code 0x80131700.)")
    }

    func testRuntimeExportMeansNoFrameworkAtAll() {
        XCTAssertEqual(
            WindowsExitCode.explanation(
                code: runtimeExport, title: "Demo", metadataVersion: "v2.0.50727"),
            "Demo is a .NET program, and no .NET Framework is installed in "
                + "this capsule. It was built for .NET Framework 3.5. "
                + "(Exit code 0x80131701.)")
        XCTAssertEqual(
            WindowsExitCode.explanation(
                code: runtimeExport, title: "Demo", metadataVersion: nil),
            "Demo is a .NET program, and no .NET Framework is installed in "
                + "this capsule. (Exit code 0x80131701.)")
    }

    func testOtherCodesAreNotExplained() {
        for code in [Int32(1), Int32(bitPattern: 0xC000_0005), Int32(bitPattern: 0x8013_1702)] {
            XCTAssertNil(WindowsExitCode.explanation(
                code: code, title: "Demo", metadataVersion: "v2.0.50727"))
        }
        XCTAssertEqual(
            VitreoService.exitMessage(
                title: "Demo", exitCode: Int32(bitPattern: 0xC000_0005),
                executablePath: nil),
            "Demo exited with code 0xC0000005.")
        XCTAssertEqual(
            VitreoService.exitMessage(title: "Demo", exitCode: 3, executablePath: nil),
            "Demo exited with code 3.")
    }

    func testExitMessageReadsTheVersionFromTheExecutable() throws {
        let url = FileManager.default.temporaryDirectory
            .appendingPathComponent("vitreo-exit-\(UUID().uuidString).exe")
        defer { try? FileManager.default.removeItem(at: url) }
        try SyntheticPE.image(plus: false, metadataVersion: "v2.0.50727").write(to: url)

        XCTAssertEqual(
            VitreoService.exitMessage(
                title: "Demo", exitCode: runtimeLoad, executablePath: url.path),
            "Demo needs .NET Framework 3.5, which is not installed in this "
                + "capsule. (Exit code 0x80131700.)")
    }
}

@MainActor
final class ExistingAppTests: XCTestCase {
    private var temporaryRoot: URL!
    private var capsule: URL!
    private var executable: URL!

    override func setUpWithError() throws {
        temporaryRoot = FileManager.default.temporaryDirectory
            .appendingPathComponent("vitreo-existing-tests-\(UUID().uuidString)")
        capsule = temporaryRoot.appendingPathComponent("demo")
        executable = capsule.appendingPathComponent(
            "drives/c/Program Files (x86)/Demo Co/Game/Bin/Game.exe")
        try FileManager.default.createDirectory(
            at: executable.deletingLastPathComponent(),
            withIntermediateDirectories: true)
        try FileManager.default.createDirectory(
            at: capsule.appendingPathComponent("registry"),
            withIntermediateDirectories: true)
        try SyntheticPE.image(plus: false, metadataVersion: nil).write(to: executable)
    }

    override func tearDownWithError() throws {
        try? FileManager.default.removeItem(at: temporaryRoot)
    }

    func testGuestPathOfAFileOnTheCapsuleCDrive() {
        let cDrive = capsule.appendingPathComponent("drives/c")
        XCTAssertEqual(
            VitreoService.guestCDrivePath(for: executable, cDrive: cDrive),
            "C:\\Program Files (x86)\\Demo Co\\Game\\Bin\\Game.exe")
        XCTAssertNil(VitreoService.guestCDrivePath(for: cDrive, cDrive: cDrive))
        XCTAssertNil(VitreoService.guestCDrivePath(
            for: temporaryRoot.appendingPathComponent("other/drives/c/a.exe"),
            cDrive: cDrive))
        // A sibling whose name merely starts with the drive's name is outside.
        XCTAssertNil(VitreoService.guestCDrivePath(
            for: capsule.appendingPathComponent("drives/cc/a.exe"), cDrive: cDrive))
    }

    func testGuestPathResolvesACapsuleRootReachedThroughALink() throws {
        let link = temporaryRoot.appendingPathComponent("linked")
        try FileManager.default.createSymbolicLink(
            at: link, withDestinationURL: capsule)
        XCTAssertEqual(
            VitreoService.guestCDrivePath(
                for: executable,
                cDrive: link.appendingPathComponent("drives/c")),
            "C:\\Program Files (x86)\\Demo Co\\Game\\Bin\\Game.exe")
    }

    func testShortcutNamesFollowWindowsFileNameRules() {
        for name in ["Game", "The Sims™ 3", "A & B (demo)"] {
            XCTAssertTrue(VitreoService.isValidShortcutName(name), name)
        }
        for name in ["", ".", "..", "a/b", "a\\b", "a:b", "a*b", "a?b", "a\"b",
                     "a<b", "a>b", "a|b", "tab\tname", "trailing ", "trailing."] {
            XCTAssertFalse(VitreoService.isValidShortcutName(name), name)
        }
    }

    func testShortcutTargetsTheProgramAndStartsInItsFolder() throws {
        let shortcut = try VitreoService.existingAppShortcut(
            executableURL: executable, appName: "Game", capsuleDirectory: capsule)

        XCTAssertEqual(
            shortcut.url.path,
            capsule.appendingPathComponent(
                "drives/c/Users/Default/Desktop/Game.lnk").path)
        XCTAssertEqual(
            shortcut.target, "C:\\Program Files (x86)\\Demo Co\\Game\\Bin\\Game.exe")
        XCTAssertEqual(shortcut.payload, """
        Vitreo ShellLink
        Target=C:\\Program Files (x86)\\Demo Co\\Game\\Bin\\Game.exe
        Args=
        WorkingDir=C:\\Program Files (x86)\\Demo Co\\Game\\Bin

        """)
    }

    func testWrittenShortcutIsDiscoveredByTheScanner() throws {
        let shortcut = try VitreoService.existingAppShortcut(
            executableURL: executable, appName: "Game", capsuleDirectory: capsule)
        try FileManager.default.createDirectory(
            at: shortcut.url.deletingLastPathComponent(),
            withIntermediateDirectories: true)
        try shortcut.payload.write(to: shortcut.url, atomically: true, encoding: .utf8)

        let snapshot = CapsuleScanner().scan(root: temporaryRoot)

        XCTAssertEqual(snapshot.apps.map(\.name), ["Game"])
        XCTAssertEqual(snapshot.apps.first?.windowsExecutablePath, shortcut.target)
        XCTAssertEqual(
            snapshot.apps.first?.launchProfile.workingDirectory,
            "C:\\Program Files (x86)\\Demo Co\\Game\\Bin")
        XCTAssertEqual(snapshot.apps.first?.architecture, .x86)
    }

    func testRejectsProgramsOutsideTheCapsule() throws {
        let outside = temporaryRoot.appendingPathComponent("Loose.exe")
        try SyntheticPE.image(plus: false, metadataVersion: nil).write(to: outside)
        XCTAssertThrowsError(try VitreoService.existingAppShortcut(
            executableURL: outside, appName: "Loose", capsuleDirectory: capsule)
        ) { error in
            XCTAssertEqual(
                error as? VitreoService.ExistingAppError, .outsideCapsule("demo"))
        }
    }

    func testRejectsFilesThatAreNotWindowsPrograms() throws {
        let library = executable.deletingLastPathComponent()
            .appendingPathComponent("Game.dll")
        try SyntheticPE.image(plus: false, metadataVersion: nil).write(to: library)
        let fake = executable.deletingLastPathComponent()
            .appendingPathComponent("Fake.exe")
        try Data("plain text".utf8).write(to: fake)

        XCTAssertThrowsError(try VitreoService.existingAppShortcut(
            executableURL: library, appName: "Library", capsuleDirectory: capsule)
        ) { error in
            XCTAssertEqual(
                error as? VitreoService.ExistingAppError,
                .notLaunchable("Choose a Windows program (.exe) to list as an app."))
        }
        XCTAssertThrowsError(try VitreoService.existingAppShortcut(
            executableURL: fake, appName: "Fake", capsuleDirectory: capsule)
        ) { error in
            XCTAssertEqual(
                error as? VitreoService.ExistingAppError,
                .notLaunchable(PEInspectionError.notAWindowsExecutable.message))
        }
    }

    func testRejectsInvalidAndTakenNames() throws {
        XCTAssertThrowsError(try VitreoService.existingAppShortcut(
            executableURL: executable, appName: "a:b", capsuleDirectory: capsule)
        ) { error in
            XCTAssertEqual(error as? VitreoService.ExistingAppError, .invalidName)
        }

        let desktop = capsule.appendingPathComponent("drives/c/Users/Default/Desktop")
        try FileManager.default.createDirectory(
            at: desktop, withIntermediateDirectories: true)
        try Data("x".utf8).write(to: desktop.appendingPathComponent("Game.lnk"))
        XCTAssertThrowsError(try VitreoService.existingAppShortcut(
            executableURL: executable, appName: "Game", capsuleDirectory: capsule)
        ) { error in
            XCTAssertEqual(
                error as? VitreoService.ExistingAppError, .nameTaken("Game"))
        }
    }
}
