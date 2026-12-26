// SPDX-License-Identifier: LGPL-2.1-only

import Foundation

/// Plain-language explanations for Windows exit codes whose meaning is fixed
/// by a public header, so a failed launch tells the user what to do next
/// instead of showing a bare hexadecimal number.
///
/// Only codes with one documented meaning belong here. Anything else is
/// reported as the raw code: guessing a cause would be worse than none.
enum WindowsExitCode {
    /// corerror.h `CLR_E_SHIM_RUNTIMELOAD`: the .NET shim found no installed
    /// runtime able to run the image.
    static let clrShimRuntimeLoad: UInt32 = 0x8013_1700
    /// corerror.h `CLR_E_SHIM_RUNTIMEEXPORT`: the OS shim (mscoree.dll) has no
    /// shim implementation to forward to, i.e. no .NET Framework 4 at all.
    static let clrShimRuntimeExport: UInt32 = 0x8013_1701

    /// True for the two codes the .NET shim returns when no runtime runs
    /// the image.
    static func isMissingRuntime(_ code: Int32) -> Bool {
        let raw = UInt32(bitPattern: code)
        return raw == clrShimRuntimeLoad || raw == clrShimRuntimeExport
    }

    /// The .NET Framework product a CLR metadata version string belongs to.
    ///
    /// CLR 2.0 (`v2.0.50727`) is the runtime of .NET Framework 2.0, 3.0 and
    /// 3.5; Windows 8 and later offer it as the single optional feature
    /// ".NET Framework 3.5 (includes .NET 2.0 and 3.0)". CLR 4 (`v4.0.30319`)
    /// is the runtime of every .NET Framework 4.x.
    static func frameworkName(forMetadataVersion version: String) -> String? {
        if version.hasPrefix("v2.0.") { return ".NET Framework 3.5" }
        if version.hasPrefix("v4.0.") { return ".NET Framework 4" }
        return nil
    }

    /// A sentence explaining why `title` exited with `code`, or nil when the
    /// code has no single documented meaning. `metadataVersion` is the CLR
    /// version the program was built for, when it is a .NET program.
    static func explanation(
        code: Int32, title: String, metadataVersion: String?
    ) -> String? {
        let raw = UInt32(bitPattern: code)
        let hex = String(format: "0x%08X", raw)
        switch raw {
        case clrShimRuntimeLoad:
            if let version = metadataVersion {
                let needed = frameworkName(forMetadataVersion: version)
                    ?? ".NET Framework runtime \(version)"
                return "\(title) needs \(needed), which is not installed "
                    + "in this capsule. (Exit code \(hex).)"
            }
            return "\(title) needs a version of the .NET Framework that is "
                + "not installed in this capsule. (Exit code \(hex).)"
        case clrShimRuntimeExport:
            var text = "\(title) is a .NET program, and no .NET Framework is "
                + "installed in this capsule."
            if let version = metadataVersion {
                let needed = frameworkName(forMetadataVersion: version)
                    ?? ".NET Framework runtime \(version)"
                text += " It was built for \(needed)."
            }
            return text + " (Exit code \(hex).)"
        default:
            return nil
        }
    }
}
