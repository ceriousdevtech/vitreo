// SPDX-License-Identifier: LGPL-2.1-only

import SwiftUI

/// Shown when a program needs a .NET runtime its capsule does not have:
/// offers to download Mono from the Mono project and install it there.
struct RuntimeOfferSheet: View {
    @EnvironmentObject var service: VitreoService
    let offer: VitreoService.RuntimeOffer

    private var package: MonoPackage {
        MonoDistribution.package(for: offer.need.architecture)
    }

    static func downloadSize(_ package: MonoPackage) -> String {
        ByteCountFormatter.string(fromByteCount: package.byteCount, countStyle: .file)
    }

    static func phaseText(_ phase: MonoInstaller.Phase) -> String {
        switch phase {
        case .downloading(let fraction):
            return "Downloading Mono… \(Int((fraction * 100).rounded()))%"
        case .verifying: return "Checking the download…"
        case .installing: return "Installing Mono in the capsule…"
        case .buildingBrowserEngine: return "Setting up web page support…"
        }
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            HStack(alignment: .top, spacing: 14) {
                Image(systemName: "shippingbox")
                    .font(.system(size: 34))
                    .foregroundStyle(.tint)
                    .accessibilityHidden(true)
                VStack(alignment: .leading, spacing: 8) {
                    Text("\(offer.title) needs \(offer.need.frameworkName)")
                        .font(.headline)
                        .fixedSize(horizontal: false, vertical: true)
                    Text(explanation)
                        .fixedSize(horizontal: false, vertical: true)
                    Link("About Mono (mono-project.com)",
                         destination: MonoDistribution.projectPage)
                }
            }

            stateView

            HStack {
                Spacer()
                buttons
            }
        }
        .padding(20)
        .frame(width: 480)
        .interactiveDismissDisabled()
    }

    private var explanation: String {
        var text = "The capsule “\(offer.capsule)” has no .NET runtime that can "
            + "run it. Vitreo can install Mono \(MonoDistribution.version), a free, "
            + "open-source implementation of the .NET Framework, in this capsule. "
            + "It is downloaded from the Mono project "
            + "(\(Self.downloadSize(package)))."
        if offer.need.clrVersion.hasPrefix("v4") {
            text += " Microsoft’s own .NET Framework 4 installer, run in this "
                + "capsule, also works."
        }
        return text
    }

    @ViewBuilder
    private var stateView: some View {
        switch service.runtimeInstall {
        case .idle:
            EmptyView()
        case .running(let phase):
            VStack(alignment: .leading, spacing: 6) {
                if case .downloading(let fraction) = phase {
                    ProgressView(value: fraction)
                } else {
                    ProgressView().progressViewStyle(.linear)
                }
                Text(Self.phaseText(phase))
                    .font(.callout)
                    .foregroundStyle(.secondary)
            }
        case .failed(let message), .installedWithWarning(let message):
            Label(message, systemImage: "exclamationmark.triangle")
                .foregroundStyle(.primary)
                .fixedSize(horizontal: false, vertical: true)
                .textSelection(.enabled)
        }
    }

    @ViewBuilder
    private var buttons: some View {
        switch service.runtimeInstall {
        case .idle:
            Button("Not Now", role: .cancel) { service.declineRuntimeOffer() }
                .keyboardShortcut(.cancelAction)
            if offer.beforeLaunch {
                Button("Run Anyway") { service.declineRuntimeOffer(runAnyway: true) }
            }
            Button("Download and Install") { service.installOfferedRuntime() }
                .keyboardShortcut(.defaultAction)
        case .running:
            // The installer runs in the capsule; it is not interrupted midway.
            Button("Installing…") {}.disabled(true)
        case .failed:
            Button("Close", role: .cancel) { service.declineRuntimeOffer() }
                .keyboardShortcut(.cancelAction)
            Button("Try Again") { service.installOfferedRuntime() }
                .keyboardShortcut(.defaultAction)
        case .installedWithWarning:
            Button(offer.relaunch == .none ? "Done" : "Continue") {
                service.finishRuntimeOffer()
            }
            .keyboardShortcut(.defaultAction)
        }
    }
}
