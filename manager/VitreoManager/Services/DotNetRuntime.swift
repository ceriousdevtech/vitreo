// SPDX-License-Identifier: LGPL-2.1-only

import Foundation

/// Mono as a capsule's .NET runtime for programs no Microsoft runtime in the
/// capsule can run (see src/winapi/system/mscoree/mscoree_shim.hpp, "Mono as
/// the capsule's .NET Framework"). Vitreo does not ship Mono: the user is
/// offered its official Windows installer, downloaded from the Mono project
/// when a program needs it.

/// Which Mono build serves a process: Mono is loaded into the program's own
/// process, so it must match the process's bitness.
enum MonoArchitecture: String, Equatable, Sendable {
    case x86
    case x64
}

/// One official Mono Windows installer.
struct MonoPackage: Equatable, Sendable {
    let architecture: MonoArchitecture
    let url: URL
    /// SHA-256 of the installer, lower-case hex. A download that does not
    /// match is discarded, never run.
    let sha256: String
    let byteCount: Int64
    /// Where the installer puts Mono on drive C, as path components.
    let installDirectory: [String]

    var fileName: String { url.lastPathComponent }
}

enum MonoDistribution {
    static let version = "6.12.0.206"
    static let projectPage = URL(string: "https://www.mono-project.com/")!

    /// The installers published at download.mono-project.com for 6.12.0.206.
    /// Sizes and digests are those of the published files.
    static func package(for architecture: MonoArchitecture) -> MonoPackage {
        let base = "https://download.mono-project.com/archive/6.12.0/windows-installer/"
        switch architecture {
        case .x86:
            return MonoPackage(
                architecture: .x86,
                url: URL(string: base + "mono-6.12.0.206-gtksharp-2.12.45-win32-0.msi")!,
                sha256: "3f0e2216f52b6ecf249c3c2b9da4b6520ab46ea5307d63a7dba40cabf7e034c9",
                byteCount: 210_198_528,
                installDirectory: ["Program Files (x86)", "Mono"])
        case .x64:
            return MonoPackage(
                architecture: .x64,
                url: URL(string: base + "mono-6.12.0.206-x64-0.msi")!,
                sha256: "4125f57d97cfa88257915edc969e913de198cd8e22396a29849037479a0ac368",
                byteCount: 168_853_504,
                installDirectory: ["Program Files", "Mono"])
        }
    }

    /// Mono's install directory on a capsule's drive C.
    static func installRoot(for architecture: MonoArchitecture, cDrive: URL) -> URL {
        package(for: architecture).installDirectory.reduce(cDrive) {
            $0.appendingPathComponent($1)
        }
    }

    /// The runtime library the engine loads; its presence is what "Mono is
    /// installed" means.
    static func runtimeLibrary(for architecture: MonoArchitecture, cDrive: URL) -> URL {
        installRoot(for: architecture, cDrive: cDrive)
            .appendingPathComponent("bin/mono-2.0-sgen.dll")
    }

    static func isInstalled(_ architecture: MonoArchitecture, cDrive: URL) -> Bool {
        FileManager.default.fileExists(
            atPath: runtimeLibrary(for: architecture, cDrive: cDrive).path)
    }
}

/// A managed program that nothing in its capsule can run.
struct RuntimeNeed: Equatable, Sendable {
    let architecture: MonoArchitecture
    /// The CLR version the image was built for, e.g. `v2.0.50727`.
    let clrVersion: String
    /// The image, as the reporter named it (a Windows or host path).
    let image: String

    /// The .NET Framework product the program was built for, for display.
    var frameworkName: String {
        WindowsExitCode.frameworkName(forMetadataVersion: clrVersion)
            ?? ".NET Framework runtime \(clrVersion)"
    }
}

enum RuntimeNeedDetector {
    /// The engine's report, written when a managed EXE starts and neither a
    /// Microsoft runtime nor Mono can run it (mscoree_shim.hpp
    /// `runtime_needed_line`):
    ///   [vitreo] runtime-needed: mono arch=<x86|x64> clr=<version> image=<path>
    /// It is authoritative: the engine decides with the capsule's registry
    /// and the process's real bitness, and it also covers a .NET program
    /// started by another program.
    static let linePrefix = "[vitreo] runtime-needed: mono "

    static func parse(line: String) -> RuntimeNeed? {
        guard let start = line.range(of: linePrefix) else { return nil }
        let fields = line[start.upperBound...]
            .trimmingCharacters(in: .whitespacesAndNewlines)
        // image= is last and may hold spaces; arch= and clr= may not.
        guard let imageRange = fields.range(of: " image=") else { return nil }
        let image = String(fields[imageRange.upperBound...])
        var architecture: MonoArchitecture?
        var version: String?
        for field in fields[..<imageRange.lowerBound].split(separator: " ") {
            if field.hasPrefix("arch=") {
                architecture = MonoArchitecture(rawValue: String(field.dropFirst(5)))
            } else if field.hasPrefix("clr=") {
                version = String(field.dropFirst(4))
            }
        }
        guard let architecture, let version, !version.isEmpty, !image.isEmpty else {
            return nil
        }
        return RuntimeNeed(architecture: architecture, clrVersion: version, image: image)
    }

    /// Every report in complete lines of `text`.
    static func scan(_ text: String) -> [RuntimeNeed] {
        guard text.contains(linePrefix) else { return [] }
        return text.split(whereSeparator: \.isNewline).compactMap {
            parse(line: String($0))
        }
    }

    /// The bitness a managed image runs at on 64-bit Windows: a PE32+ image
    /// is 64-bit; a PE32 IL-only image without COMIMAGE_FLAGS_32BITREQUIRED
    /// (AnyCPU) is run as a 64-bit process; any other PE32 image stays 32-bit
    /// (ECMA-335 II.25.3.3.1; src/core/pe/loader/cor_image.hpp).
    static func processArchitecture(of image: PEInspector.CLRImage) -> MonoArchitecture {
        if image.isPE32Plus { return .x64 }
        let ilOnly = image.flags & 0x0000_0001 != 0
        let requires32 = image.flags & 0x0000_0002 != 0
        return ilOnly && !requires32 ? .x64 : .x86
    }

    /// True when an application configuration file lists a version 4 runtime
    /// (Learn "<supportedRuntime> element"). XML comments are skipped.
    static func configSupportsV4(_ xml: String) -> Bool {
        var text = xml
        while let open = text.range(of: "<!--") {
            guard let close = text.range(of: "-->", range: open.upperBound..<text.endIndex)
            else {
                text.removeSubrange(open.lowerBound..<text.endIndex)
                break
            }
            text.removeSubrange(open.lowerBound..<close.upperBound)
        }
        let pattern = #"<supportedRuntime\b[^>]*\bversion\s*=\s*["']v4"#
        return text.range(of: pattern, options: .regularExpression) != nil
    }

    /// A check before launch, so the offer comes before the program fails.
    ///
    /// It mirrors the engine's decision from files alone: Microsoft's shim
    /// needs .NET Framework 4's `mscoreei.dll` for every binding, and then
    /// either an application that accepts a version 4 runtime or the runtime
    /// the image was built for. It reads no registry, so it assumes the
    /// default install locations; the engine's own report at launch is the
    /// authority and corrects a wrong answer either way.
    static func preflight(executable: URL, cDrive: URL) -> RuntimeNeed? {
        guard let image = PEInspector.clrImage(at: executable) else { return nil }
        let architecture = processArchitecture(of: image)
        if MonoDistribution.isInstalled(architecture, cDrive: cDrive) { return nil }

        let fileManager = FileManager.default
        let framework = cDrive
            .appendingPathComponent("Windows/Microsoft.NET")
            .appendingPathComponent(architecture == .x64 ? "Framework64" : "Framework")
        func holdsRuntime(_ directory: URL) -> Bool {
            ["mscorwks.dll", "clr.dll"].contains {
                fileManager.fileExists(atPath: directory.appendingPathComponent($0).path)
            }
        }
        let versions = (try? fileManager.contentsOfDirectory(atPath: framework.path)) ?? []
        let net4Installed = versions.contains { name in
            name.lowercased().hasPrefix("v4.0.") && fileManager.fileExists(
                atPath: framework.appendingPathComponent(name)
                    .appendingPathComponent("mscoreei.dll").path)
        }
        if net4Installed {
            var wantsV4 = image.metadataVersion.hasPrefix("v4")
            if !wantsV4,
               let data = try? Data(contentsOf: URL(fileURLWithPath: executable.path + ".config")),
               data.count <= 4 * 1024 * 1024 {
                wantsV4 = configSupportsV4(String(decoding: data, as: UTF8.self))
            }
            let builtFor = framework.appendingPathComponent(image.metadataVersion)
            if wantsV4 || holdsRuntime(builtFor) { return nil }
        }
        return RuntimeNeed(
            architecture: architecture, clrVersion: image.metadataVersion,
            image: executable.path)
    }
}
