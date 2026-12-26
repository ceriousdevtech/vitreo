// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
/// @file cocoa_web_view.mm
/// @brief windowing/web_view_host.hpp on WKWebView.

#import <Cocoa/Cocoa.h>
#import <WebKit/WebKit.h>

#include "windowing/web_view_host.hpp"
#include "windowing/cocoa/objc_helpers.h"

#include <deque>
#include <memory>
#include <mutex>
#include <unordered_map>

using namespace vitreo;
using vitreo::windowing::web_view::Event;
using vitreo::windowing::web_view::EventKind;

namespace {

struct Slot {
    WKWebView* view{nil};
    id delegate{nil};
    id observer{nil};
};

std::mutex g_mutex;                           // guards g_events and g_next
std::unordered_map<u32, std::deque<Event>> g_events;
std::unordered_map<u32, Slot> g_slots;        // main thread only
u32 g_next = 1;

void push_event(u32 view_id, EventKind kind, NSString* text) {
    Event e;
    e.kind = kind;
    if (text != nil) e.text = [text UTF8String] ?: "";
    std::lock_guard lock(g_mutex);
    auto it = g_events.find(view_id);
    if (it != g_events.end()) it->second.push_back(std::move(e));
}

NSString* to_ns(const std::string& s) {
    return [[NSString alloc] initWithBytes:s.data() length:s.size() encoding:NSUTF8StringEncoding] ?: @"";
}

}  // namespace

@interface VtrWebViewDelegate : NSObject <WKNavigationDelegate>
@property(nonatomic, assign) u32 viewId;
/// The main-frame URL last asked for: webView.URL can still be nil when the
/// provisional navigation starts.
@property(nonatomic, copy) NSString* requestedUrl;
@end

@implementation VtrWebViewDelegate
- (void)webView:(WKWebView*)webView
    decidePolicyForNavigationAction:(WKNavigationAction*)action
                    decisionHandler:(void (^)(WKNavigationActionPolicy))decisionHandler {
    if (action.targetFrame == nil || action.targetFrame.isMainFrame) {
        self.requestedUrl = action.request.URL.absoluteString;
    }
    decisionHandler(WKNavigationActionPolicyAllow);
}
- (void)webView:(WKWebView*)webView didStartProvisionalNavigation:(WKNavigation*)navigation {
    push_event(self.viewId, EventKind::LoadStarted, webView.URL.absoluteString ?: self.requestedUrl);
}
- (void)webView:(WKWebView*)webView didCommitNavigation:(WKNavigation*)navigation {
    push_event(self.viewId, EventKind::LoadCommitted, webView.URL.absoluteString);
}
- (void)webView:(WKWebView*)webView didFinishNavigation:(WKNavigation*)navigation {
    push_event(self.viewId, EventKind::LoadFinished, webView.URL.absoluteString);
}
- (void)webView:(WKWebView*)webView
    didFailNavigation:(WKNavigation*)navigation
            withError:(NSError*)error {
    push_event(self.viewId, EventKind::LoadFailed, webView.URL.absoluteString);
}
- (void)webView:(WKWebView*)webView
    didFailProvisionalNavigation:(WKNavigation*)navigation
                       withError:(NSError*)error {
    NSString* url = error.userInfo[NSURLErrorFailingURLStringErrorKey];
    push_event(self.viewId, EventKind::LoadFailed, url ?: webView.URL.absoluteString);
}
- (void)observeValueForKeyPath:(NSString*)keyPath
                      ofObject:(id)object
                        change:(NSDictionary*)change
                       context:(void*)context {
    if ([keyPath isEqualToString:@"title"]) {
        push_event(self.viewId, EventKind::TitleChanged, ((WKWebView*)object).title);
    }
}
@end

namespace vitreo::windowing::web_view {

u32 create(void* parent_view) {
    if (parent_view == nullptr) return 0;
    __block u32 view_id = 0;
    vtr_run_on_main_sync(^{
        NSView* parent = (__bridge NSView*)parent_view;
        WKWebViewConfiguration* configuration = [[WKWebViewConfiguration alloc] init];
        WKWebView* view = [[WKWebView alloc] initWithFrame:parent.bounds configuration:configuration];
        if (view == nil) return;
        view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        VtrWebViewDelegate* delegate = [[VtrWebViewDelegate alloc] init];
        {
            std::lock_guard lock(g_mutex);
            view_id = g_next++;
            g_events.emplace(view_id, std::deque<Event>{});
        }
        delegate.viewId = view_id;
        view.navigationDelegate = delegate;
        [view addObserver:delegate forKeyPath:@"title" options:NSKeyValueObservingOptionNew context:nullptr];
        [parent addSubview:view];
        g_slots[view_id] = Slot{view, delegate, delegate};
    });
    return view_id;
}

void destroy(u32 id) {
    vtr_run_on_main_sync(^{
        auto it = g_slots.find(id);
        if (it == g_slots.end()) return;
        WKWebView* view = it->second.view;
        [view removeObserver:it->second.observer forKeyPath:@"title"];
        view.navigationDelegate = nil;
        [view stopLoading];
        [view removeFromSuperview];
        g_slots.erase(it);
        std::lock_guard lock(g_mutex);
        g_events.erase(id);
    });
}

bool navigate(u32 id, const std::string& url) {
    __block bool ok = false;
    const std::string copy = url;
    vtr_run_on_main_sync(^{
        auto it = g_slots.find(id);
        if (it == g_slots.end()) return;
        NSURL* target = [NSURL URLWithString:to_ns(copy)];
        if (target == nil) return;
        if (target.isFileURL) {
            [it->second.view loadFileURL:target allowingReadAccessToURL:[target URLByDeletingLastPathComponent]];
        } else {
            [it->second.view loadRequest:[NSURLRequest requestWithURL:target]];
        }
        ok = true;
    });
    return ok;
}

bool load_html(u32 id, const std::string& html, const std::string& base_url) {
    __block bool ok = false;
    const std::string html_copy = html;
    const std::string base_copy = base_url;
    vtr_run_on_main_sync(^{
        auto it = g_slots.find(id);
        if (it == g_slots.end()) return;
        NSURL* base = base_copy.empty() ? nil : [NSURL URLWithString:to_ns(base_copy)];
        [it->second.view loadHTMLString:to_ns(html_copy) baseURL:base];
        ok = true;
    });
    return ok;
}

void go(u32 id, Action action) {
    vtr_run_on_main_sync(^{
        auto it = g_slots.find(id);
        if (it == g_slots.end()) return;
        WKWebView* view = it->second.view;
        switch (action) {
            case Action::Back: [view goBack]; break;
            case Action::Forward: [view goForward]; break;
            case Action::Reload: [view reload]; break;
            case Action::Stop: [view stopLoading]; break;
        }
    });
}

u32 state(u32 id) {
    __block u32 bits = 0;
    vtr_run_on_main_sync(^{
        auto it = g_slots.find(id);
        if (it == g_slots.end()) return;
        WKWebView* view = it->second.view;
        if (view.canGoBack) bits |= kCanGoBack;
        if (view.canGoForward) bits |= kCanGoForward;
        if (view.isLoading) bits |= kLoading;
    });
    return bits;
}

std::string text(u32 id, Text what) {
    __block std::string out;
    vtr_run_on_main_sync(^{
        auto it = g_slots.find(id);
        if (it == g_slots.end()) return;
        NSString* value = what == Text::Title ? it->second.view.title : it->second.view.URL.absoluteString;
        if (value != nil) out = [value UTF8String] ?: "";
    });
    return out;
}

void evaluate(u32 id, const std::string& script) {
    const std::string copy = script;
    vtr_run_on_main_sync(^{
        auto it = g_slots.find(id);
        if (it == g_slots.end()) return;
        [it->second.view evaluateJavaScript:to_ns(copy) completionHandler:nil];
    });
}

bool evaluate_string(u32 view_id, const std::string& script, std::string& out) {
    out.clear();
    if ([NSThread isMainThread]) return false;  // the answer arrives on this thread
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    // Shared with the completion handler, which may run after a timeout.
    auto result = std::make_shared<std::string>();
    auto found = std::make_shared<bool>(false);
    const std::string copy = script;
    dispatch_async(dispatch_get_main_queue(), ^{
        auto it = g_slots.find(view_id);
        if (it == g_slots.end()) {
            dispatch_semaphore_signal(done);
            return;
        }
        *found = true;
        [it->second.view evaluateJavaScript:to_ns(copy)
                          completionHandler:^(id value, NSError* error) {
                              if (error == nil && value != nil && value != [NSNull null]) {
                                  NSString* text = [value isKindOfClass:[NSString class]] ? (NSString*)value
                                                                                         : [value description];
                                  *result = [text UTF8String] ?: "";
                              }
                              dispatch_semaphore_signal(done);
                          }];
    });
    const long timed_out = dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
    if (timed_out != 0 || !*found) return false;
    out = *result;
    return true;
}

bool poll(u32 id, Event& out) {
    std::lock_guard lock(g_mutex);
    auto it = g_events.find(id);
    if (it == g_events.end() || it->second.empty()) return false;
    out = std::move(it->second.front());
    it->second.pop_front();
    return true;
}

}  // namespace vitreo::windowing::web_view
