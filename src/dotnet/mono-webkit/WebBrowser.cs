// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
//
// The browser engine Vitreo gives Mono's System.Windows.Forms.WebBrowser.
//
// Mono's stock engine (Mono.Mozilla over the native "gluezilla") no longer
// exists, so a WebBrowser control is created with no engine and its first
// navigation fails. Mono.WebBrowser.Manager offers one other engine: when
// MONO_BROWSER_ENGINE is "webkit" it loads the assembly "mono-webkit" and
// creates Mono.WebKit.WebBrowser. This is that class. It presents the host's
// web view inside the control through vitreo_webview.dll
// (src/app/cli/commands/dll_registry_webview.cpp).
//
// The document offers what the page's own script can answer: cookie, title,
// URL, domain, character set, Write and InvokeScript. Not provided: the DOM
// tree (elements, nodes, style sheets), the Window object, history by index,
// cancelling a navigation from NavigationRequested, and the keyboard and
// mouse node events. Members that cannot be honoured throw
// NotSupportedException (DomUnsupported.cs) rather than pretend.
//
// Build (inside a capsule that has Mono):
//   mono mcs.exe -target:library -out:mono-webkit.dll
//        -r:Mono.WebBrowser.dll -r:System.Windows.Forms.dll
//        WebBrowser.cs DomUnsupported.cs

using System;
using System.Runtime.InteropServices;
using System.Text;
using Mono.WebBrowser;
using Mono.WebBrowser.DOM;

namespace Mono.WebKit
{
    public class WebBrowser : IWebBrowser, INavigation
    {
        const string Library = "vitreo_webview.dll";

        [DllImport(Library)] static extern uint VitreoWebViewCreate(IntPtr host);
        [DllImport(Library)] static extern void VitreoWebViewDestroy(uint id);
        [DllImport(Library, CharSet = CharSet.Unicode)] static extern int VitreoWebViewNavigate(uint id, string url);
        [DllImport(Library, CharSet = CharSet.Unicode)] static extern int VitreoWebViewLoadHtml(uint id, string html, string baseUrl);
        [DllImport(Library)] static extern void VitreoWebViewGo(uint id, uint action);
        [DllImport(Library)] static extern uint VitreoWebViewState(uint id);
        [DllImport(Library, CharSet = CharSet.Unicode)] static extern void VitreoWebViewEvaluate(uint id, string script);
        [DllImport(Library, CharSet = CharSet.Unicode)] static extern uint VitreoWebViewPollEvent(uint id, StringBuilder buffer, uint capacity);
        [DllImport(Library, CharSet = CharSet.Unicode)] static extern uint VitreoWebViewGetText(uint id, uint what, StringBuilder buffer, uint capacity);
        [DllImport(Library, CharSet = CharSet.Unicode)] static extern uint VitreoWebViewEvaluateString(uint id, string script, StringBuilder buffer, uint capacity);

        const uint ActionBack = 0, ActionForward = 1, ActionReload = 2, ActionStop = 3;
        const uint StateCanGoBack = 1, StateCanGoForward = 2;
        const uint EventLoadStarted = 1, EventLoadCommitted = 2, EventLoadFinished = 3, EventLoadFailed = 4, EventTitleChanged = 5;

        uint id;
        System.Windows.Forms.Timer pump;
        readonly PageDocument document;

        public WebBrowser() { document = new PageDocument(this); }

        /// The value of a script expression in the page, as a string.
        internal string Evaluate(string expression)
        {
            if (id == 0) return "";
            StringBuilder text = new StringBuilder(4096);
            uint length = VitreoWebViewEvaluateString(id, expression, text, (uint)text.Capacity);
            if (length == 0xFFFFFFFF) return "";
            if (length >= text.Capacity)
            {
                text = new StringBuilder((int)length + 1);
                VitreoWebViewEvaluateString(id, expression, text, (uint)text.Capacity);
            }
            return text.ToString();
        }

        internal string CurrentUrl()
        {
            if (id == 0) return "";
            StringBuilder text = new StringBuilder(4096);
            VitreoWebViewGetText(id, 0, text, (uint)text.Capacity);
            return text.ToString();
        }

        /// A script string literal for @p value.
        internal static string Quote(string value)
        {
            StringBuilder q = new StringBuilder("\"");
            foreach (char c in value ?? "")
            {
                if (c == '\\' || c == '"') q.Append('\\').Append(c);
                else if (c < 0x20 || c == 0x2028 || c == 0x2029) q.AppendFormat("\\u{0:x4}", (int)c);
                else q.Append(c);
            }
            return q.Append('"').ToString();
        }
        string requested = "about:blank";   // the last URL asked for

        // ---- IWebBrowser ----------------------------------------------------

        public bool Load(IntPtr handle, int width, int height)
        {
            if (id != 0) return true;
            id = VitreoWebViewCreate(handle);
            if (id == 0) return false;
            // The host queues what the page does; this timer delivers it on the
            // thread that owns the control.
            pump = new System.Windows.Forms.Timer();
            pump.Interval = 50;
            pump.Tick += delegate { Pump(); };
            pump.Start();
            return true;
        }

        public void Shutdown()
        {
            if (pump != null) { pump.Stop(); pump.Dispose(); pump = null; }
            if (id != 0) { VitreoWebViewDestroy(id); id = 0; }
        }

        // The host view follows the control's size and takes focus when clicked.
        public void Resize(int width, int height) { }
        public void FocusIn(FocusOption focus) { }
        public void FocusOut() { }
        public void Activate() { }
        public void Deactivate() { }

        public void Render(byte[] data)
        {
            if (data == null) throw new ArgumentNullException("data");
            Render(Encoding.UTF8.GetString(data));
        }

        public void Render(string html)
        {
            requested = "about:blank";
            if (id != 0) VitreoWebViewLoadHtml(id, html ?? "", null);
        }

        public void Render(string html, string uri, string contentType)
        {
            requested = string.IsNullOrEmpty(uri) ? "about:blank" : uri;
            if (id != 0) VitreoWebViewLoadHtml(id, html ?? "", uri);
        }

        public void ExecuteScript(string script)
        {
            if (id != 0 && script != null) VitreoWebViewEvaluate(id, script);
        }

        public bool Initialized { get { return id != 0; } }
        public IWindow Window { get { return null; } }
        // No document before the control is loaded, as with any engine.
        public IDocument Document { get { return id != 0 ? document : null; } }
        public bool Offline { get { return false; } set { if (value) throw new NotSupportedException("offline mode"); } }
        public INavigation Navigation { get { return this; } }

        public event LoadStartedEventHandler LoadStarted;
        public event LoadCommitedEventHandler LoadCommited;
        public event LoadFinishedEventHandler LoadFinished;
        public event ProgressChangedEventHandler ProgressChanged;
        public event StatusChangedEventHandler StatusChanged;
        public event NavigationRequestedEventHandler NavigationRequested;

        // Accepted so callers can subscribe; never raised (see the file header).
#pragma warning disable 67
        public event NodeEventHandler KeyDown;
        public event NodeEventHandler KeyPress;
        public event NodeEventHandler KeyUp;
        public event NodeEventHandler MouseClick;
        public event NodeEventHandler MouseDoubleClick;
        public event NodeEventHandler MouseDown;
        public event NodeEventHandler MouseEnter;
        public event NodeEventHandler MouseLeave;
        public event NodeEventHandler MouseMove;
        public event NodeEventHandler MouseUp;
        public event EventHandler Focus;
        public event CreateNewWindowEventHandler CreateNewWindow;
        public event AlertEventHandler Alert;
        public event SecurityChangedEventHandler SecurityChanged;
        public event ContextMenuEventHandler ContextMenuShown;
#pragma warning restore 67

        void Pump()
        {
            if (id == 0) return;
            StringBuilder text = new StringBuilder(4096);
            for (int guard = 0; guard < 64 && id != 0; guard++)
            {
                text.Length = 0;
                uint kind = VitreoWebViewPollEvent(id, text, (uint)text.Capacity);
                if (kind == 0) break;
                string value = text.ToString();
                // Callers build a System.Uri from a load event's URL. When the
                // host has none to report, the event is about the page that
                // was asked for.
                if (kind != EventTitleChanged && value.Length == 0) value = requested;
                if (kind == EventLoadStarted)
                {
                    if (LoadStarted != null) LoadStarted(this, new LoadStartedEventArgs(value, null));
                    if (ProgressChanged != null) ProgressChanged(this, new ProgressChangedEventArgs(0, 100));
                }
                else if (kind == EventLoadCommitted)
                {
                    if (LoadCommited != null)
                    {
                        DocumentIsAvailable(LoadCommited);
                        LoadCommited(this, new LoadCommitedEventArgs(value));
                    }
                }
                else if (kind == EventLoadFinished || kind == EventLoadFailed)
                {
                    if (ProgressChanged != null) ProgressChanged(this, new ProgressChangedEventArgs(100, 100));
                    if (LoadFinished != null) LoadFinished(this, new LoadFinishedEventArgs(value));
                }
                else if (kind == EventTitleChanged)
                {
                    if (StatusChanged != null) StatusChanged(this, new StatusChangedEventArgs(value, 0));
                }
            }
        }

        /// On Windows a WebBrowser control's Document is there when Navigated is
        /// raised (Learn WebBrowser.Navigated: "the document has started
        /// loading"), and applications read it in that handler. Mono's control
        /// raises Navigated from this engine's LoadCommited but keeps its
        /// Document null until LoadFinished, through the internal flag
        /// WebBrowserBase.documentReady. The page exists once it has committed,
        /// so the flag is set for the controls listening, before they are told.
        /// A Mono without that field is left alone.
        static void DocumentIsAvailable(Delegate listeners)
        {
            foreach (Delegate listener in listeners.GetInvocationList())
            {
                object control = listener.Target;
                if (control == null) continue;
                for (Type type = control.GetType(); type != null; type = type.BaseType)
                {
                    System.Reflection.FieldInfo ready = type.GetField(
                        "documentReady",
                        System.Reflection.BindingFlags.Instance | System.Reflection.BindingFlags.NonPublic |
                        System.Reflection.BindingFlags.DeclaredOnly);
                    if (ready == null || ready.FieldType != typeof(bool)) continue;
                    ready.SetValue(control, true);
                    break;
                }
            }
        }

        // ---- INavigation ----------------------------------------------------

        public bool CanGoBack { get { return id != 0 && (VitreoWebViewState(id) & StateCanGoBack) != 0; } }
        public bool CanGoForward { get { return id != 0 && (VitreoWebViewState(id) & StateCanGoForward) != 0; } }
        public int HistoryCount { get { throw new NotSupportedException("session history length"); } }

        public bool Back()
        {
            if (!CanGoBack) return false;
            VitreoWebViewGo(id, ActionBack);
            return true;
        }

        public bool Forward()
        {
            if (!CanGoForward) return false;
            VitreoWebViewGo(id, ActionForward);
            return true;
        }

        public void Home() { Go("about:blank"); }
        public void Reload() { if (id != 0) VitreoWebViewGo(id, ActionReload); }
        public void Reload(ReloadOption option) { Reload(); }
        public void Stop() { if (id != 0) VitreoWebViewGo(id, ActionStop); }

        public void Go(int index) { throw new NotSupportedException("navigation by history index"); }
        public void Go(int index, bool relative) { throw new NotSupportedException("navigation by history index"); }

        public void Go(string url)
        {
            if (id == 0) return;
            // An empty address is the blank page (Learn WebBrowser.Url: setting
            // it to null shows a blank page).
            if (url == null || url.Trim().Length == 0) url = "about:blank";
            if (NavigationRequested != null) NavigationRequested(this, new NavigationRequestedEventArgs(url));
            requested = url;
            VitreoWebViewNavigate(id, url);
        }

        public void Go(string url, LoadFlags flags) { Go(url); }
    }

    /// The loaded page, through its own script. Everything else in IDocument
    /// refuses (UnsupportedDocument).
    class PageDocument : UnsupportedDocument, IDocument
    {
        readonly WebBrowser browser;
        internal PageDocument(WebBrowser owner) { browser = owner; }

        public string Cookie
        {
            get { return browser.Evaluate("document.cookie"); }
            set { browser.ExecuteScript("document.cookie = " + WebBrowser.Quote(value) + ";"); }
        }

        public string Title
        {
            get { return browser.Evaluate("document.title"); }
            set { browser.ExecuteScript("document.title = " + WebBrowser.Quote(value) + ";"); }
        }

        public string Url { get { return browser.CurrentUrl(); } }
        public string Domain { get { return browser.Evaluate("document.domain"); } }

        public string Charset
        {
            get { return browser.Evaluate("document.characterSet"); }
            set { throw new NotSupportedException("IDocument.Charset"); }
        }

        public void Write(string text)
        {
            browser.ExecuteScript("document.write(" + WebBrowser.Quote(text) + ");");
        }

        public string InvokeScript(string script) { return browser.Evaluate(script); }
    }
}
