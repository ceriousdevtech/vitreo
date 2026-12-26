// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
/// @file web_view_host.hpp
/// @brief A host web view (WKWebView) presented inside a guest window.
///
/// The browser control of a guest framework that has no web engine of its
/// own in a capsule (Mono's System.Windows.Forms.WebBrowser, whose stock
/// engine is the long-gone gluezilla) is presented by the system web view.
/// The guest reaches this through vitreo_webview.dll
/// (app/cli/commands/dll_registry_webview.cpp).
///
/// Every function may be called from any thread; the work is done on the
/// AppKit main thread. Events are queued by the web view's delegates on the
/// main thread and polled by the guest on its own thread: host code never
/// calls into the guest from here.

#pragma once

#include <vitreo/common.hpp>

#include <string>

namespace vitreo::windowing::web_view {

/// What poll() reports, in the order WebKit delivers them.
enum class EventKind : u32 {
    None = 0,
    LoadStarted = 1,    ///< text: the URL being loaded
    LoadCommitted = 2,  ///< text: the URL
    LoadFinished = 3,   ///< text: the URL
    LoadFailed = 4,     ///< text: the URL
    TitleChanged = 5,   ///< text: the new title
};

struct Event {
    EventKind kind{EventKind::None};
    std::string text;  ///< UTF-8
};

/// go() actions.
enum class Action : u32 { Back = 0, Forward = 1, Reload = 2, Stop = 3 };

/// state() bits.
inline constexpr u32 kCanGoBack = 1u << 0;
inline constexpr u32 kCanGoForward = 1u << 1;
inline constexpr u32 kLoading = 1u << 2;

/// text() selectors.
enum class Text : u32 { Url = 0, Title = 1 };

/// A web view filling @p parent_view (an NSView*), following its size.
/// Returns its id, or 0 when @p parent_view is null or creation fails.
[[nodiscard]] u32 create(void* parent_view);
void destroy(u32 id);
/// False for an unknown id or a URL WebKit cannot parse.
bool navigate(u32 id, const std::string& url);
bool load_html(u32 id, const std::string& html, const std::string& base_url);
void go(u32 id, Action action);
[[nodiscard]] u32 state(u32 id);
[[nodiscard]] std::string text(u32 id, Text what);
/// Runs @p script in the page; its result is not reported.
void evaluate(u32 id, const std::string& script);
/// Runs @p script and waits for its value, converted to a string (empty for
/// null, undefined or an error). False when the view is unknown or the page
/// did not answer within the time limit. Must not be called on the AppKit
/// main thread.
bool evaluate_string(u32 id, const std::string& script, std::string& out);
/// The next queued event, or false when there is none (or no such view).
bool poll(u32 id, Event& out);

}  // namespace vitreo::windowing::web_view
