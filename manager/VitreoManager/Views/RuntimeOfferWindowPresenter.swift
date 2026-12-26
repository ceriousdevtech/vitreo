// SPDX-License-Identifier: LGPL-2.1-only

import SwiftUI

/// Shows the missing-runtime offer in its own window.
///
/// The Manager window presents the offer as a sheet, but a program opened
/// from Finder runs with that window closed. The same view is then hosted in
/// a standalone window, as the capsule chooser is.
@MainActor
final class RuntimeOfferWindowPresenter {
    private static let identifier = NSUserInterfaceItemIdentifier(
        "VitreoRuntimeOffer")

    private var window: NSWindow?
    private(set) var presentedOfferID: UUID?

    static func isOfferWindow(_ window: NSWindow) -> Bool {
        window.identifier == identifier
    }

    func present(_ offer: VitreoService.RuntimeOffer, service: VitreoService) {
        guard presentedOfferID != offer.id else { return }
        dismiss()

        let view = RuntimeOfferSheet(offer: offer).environmentObject(service)
        let window = NSWindow(
            contentViewController: NSHostingController(rootView: view))
        window.title = "Vitreo"
        // No close button: every way out is one of the sheet's own buttons,
        // and an install in progress is not interrupted.
        window.styleMask = [.titled]
        window.identifier = Self.identifier
        window.isReleasedWhenClosed = false
        window.center()

        self.window = window
        presentedOfferID = offer.id

        window.makeKeyAndOrderFront(nil)
        NSApplication.shared.activate(ignoringOtherApps: true)
    }

    func dismiss() {
        presentedOfferID = nil
        window?.close()
        window = nil
    }
}
