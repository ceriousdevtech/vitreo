// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
//
// Generated from the public interfaces of Mono.WebBrowser.dll (Mono 6.12) by
// reflection: every member of IDocument and IWindow, refusing. The engine's
// own classes derive from these and implement what they can honour
// (WebBrowser.cs); whatever is left says so instead of returning something
// made up.

namespace Mono.WebKit
{
    public class UnsupportedDocument : global::Mono.WebBrowser.DOM.IDocument
    {
        global::Mono.WebBrowser.DOM.IAttribute global::Mono.WebBrowser.DOM.IDocument.CreateAttribute(global::System.String a0) { throw new global::System.NotSupportedException("IDocument.CreateAttribute"); }
        global::Mono.WebBrowser.DOM.IElement global::Mono.WebBrowser.DOM.IDocument.CreateElement(global::System.String a0) { throw new global::System.NotSupportedException("IDocument.CreateElement"); }
        global::Mono.WebBrowser.DOM.IElement global::Mono.WebBrowser.DOM.IDocument.GetElementById(global::System.String a0) { throw new global::System.NotSupportedException("IDocument.GetElementById"); }
        global::Mono.WebBrowser.DOM.IElement global::Mono.WebBrowser.DOM.IDocument.GetElement(global::System.Int32 a0, global::System.Int32 a1) { throw new global::System.NotSupportedException("IDocument.GetElement"); }
        global::Mono.WebBrowser.DOM.IElementCollection global::Mono.WebBrowser.DOM.IDocument.GetElementsByTagName(global::System.String a0) { throw new global::System.NotSupportedException("IDocument.GetElementsByTagName"); }
        void global::Mono.WebBrowser.DOM.IDocument.Write(global::System.String a0) { throw new global::System.NotSupportedException("IDocument.Write"); }
        global::System.String global::Mono.WebBrowser.DOM.IDocument.InvokeScript(global::System.String a0) { throw new global::System.NotSupportedException("IDocument.InvokeScript"); }
        global::System.Int32 global::Mono.WebBrowser.DOM.IDocument.GetHashCode() { return base.GetHashCode(); }
        global::Mono.WebBrowser.DOM.IElement global::Mono.WebBrowser.DOM.IDocument.Active { get { throw new global::System.NotSupportedException("IDocument.Active"); } }
        global::System.String global::Mono.WebBrowser.DOM.IDocument.ActiveLinkColor { get { throw new global::System.NotSupportedException("IDocument.ActiveLinkColor"); } set { throw new global::System.NotSupportedException("IDocument.ActiveLinkColor"); } }
        global::Mono.WebBrowser.DOM.IElementCollection global::Mono.WebBrowser.DOM.IDocument.Anchors { get { throw new global::System.NotSupportedException("IDocument.Anchors"); } }
        global::Mono.WebBrowser.DOM.IElementCollection global::Mono.WebBrowser.DOM.IDocument.Applets { get { throw new global::System.NotSupportedException("IDocument.Applets"); } }
        global::System.String global::Mono.WebBrowser.DOM.IDocument.Background { get { throw new global::System.NotSupportedException("IDocument.Background"); } set { throw new global::System.NotSupportedException("IDocument.Background"); } }
        global::System.String global::Mono.WebBrowser.DOM.IDocument.BackColor { get { throw new global::System.NotSupportedException("IDocument.BackColor"); } set { throw new global::System.NotSupportedException("IDocument.BackColor"); } }
        global::Mono.WebBrowser.DOM.IElement global::Mono.WebBrowser.DOM.IDocument.Body { get { throw new global::System.NotSupportedException("IDocument.Body"); } }
        global::System.String global::Mono.WebBrowser.DOM.IDocument.Charset { get { throw new global::System.NotSupportedException("IDocument.Charset"); } set { throw new global::System.NotSupportedException("IDocument.Charset"); } }
        global::System.String global::Mono.WebBrowser.DOM.IDocument.Cookie { get { throw new global::System.NotSupportedException("IDocument.Cookie"); } set { throw new global::System.NotSupportedException("IDocument.Cookie"); } }
        global::Mono.WebBrowser.DOM.IElement global::Mono.WebBrowser.DOM.IDocument.DocumentElement { get { throw new global::System.NotSupportedException("IDocument.DocumentElement"); } }
        global::Mono.WebBrowser.DOM.IDocumentType global::Mono.WebBrowser.DOM.IDocument.DocType { get { throw new global::System.NotSupportedException("IDocument.DocType"); } }
        global::System.String global::Mono.WebBrowser.DOM.IDocument.Domain { get { throw new global::System.NotSupportedException("IDocument.Domain"); } }
        global::System.String global::Mono.WebBrowser.DOM.IDocument.ForeColor { get { throw new global::System.NotSupportedException("IDocument.ForeColor"); } set { throw new global::System.NotSupportedException("IDocument.ForeColor"); } }
        global::Mono.WebBrowser.DOM.IElementCollection global::Mono.WebBrowser.DOM.IDocument.Forms { get { throw new global::System.NotSupportedException("IDocument.Forms"); } }
        global::Mono.WebBrowser.DOM.IElementCollection global::Mono.WebBrowser.DOM.IDocument.Images { get { throw new global::System.NotSupportedException("IDocument.Images"); } }
        global::Mono.WebBrowser.DOM.IDOMImplementation global::Mono.WebBrowser.DOM.IDocument.Implementation { get { throw new global::System.NotSupportedException("IDocument.Implementation"); } }
        global::System.String global::Mono.WebBrowser.DOM.IDocument.LinkColor { get { throw new global::System.NotSupportedException("IDocument.LinkColor"); } set { throw new global::System.NotSupportedException("IDocument.LinkColor"); } }
        global::Mono.WebBrowser.DOM.IElementCollection global::Mono.WebBrowser.DOM.IDocument.Links { get { throw new global::System.NotSupportedException("IDocument.Links"); } }
        global::Mono.WebBrowser.DOM.IStylesheetList global::Mono.WebBrowser.DOM.IDocument.Stylesheets { get { throw new global::System.NotSupportedException("IDocument.Stylesheets"); } }
        global::System.String global::Mono.WebBrowser.DOM.IDocument.Title { get { throw new global::System.NotSupportedException("IDocument.Title"); } set { throw new global::System.NotSupportedException("IDocument.Title"); } }
        global::System.String global::Mono.WebBrowser.DOM.IDocument.Url { get { throw new global::System.NotSupportedException("IDocument.Url"); } }
        global::System.String global::Mono.WebBrowser.DOM.IDocument.VisitedLinkColor { get { throw new global::System.NotSupportedException("IDocument.VisitedLinkColor"); } set { throw new global::System.NotSupportedException("IDocument.VisitedLinkColor"); } }
        global::Mono.WebBrowser.DOM.IWindow global::Mono.WebBrowser.DOM.IDocument.Window { get { throw new global::System.NotSupportedException("IDocument.Window"); } }
        event global::System.EventHandler global::Mono.WebBrowser.DOM.IDocument.LoadStopped { add { throw new global::System.NotSupportedException("IDocument.LoadStopped"); } remove { } }
        global::Mono.WebBrowser.DOM.INode global::Mono.WebBrowser.DOM.INode.InsertBefore(global::Mono.WebBrowser.DOM.INode a0, global::Mono.WebBrowser.DOM.INode a1) { throw new global::System.NotSupportedException("IDocument.InsertBefore"); }
        global::Mono.WebBrowser.DOM.INode global::Mono.WebBrowser.DOM.INode.ReplaceChild(global::Mono.WebBrowser.DOM.INode a0, global::Mono.WebBrowser.DOM.INode a1) { throw new global::System.NotSupportedException("IDocument.ReplaceChild"); }
        global::Mono.WebBrowser.DOM.INode global::Mono.WebBrowser.DOM.INode.RemoveChild(global::Mono.WebBrowser.DOM.INode a0) { throw new global::System.NotSupportedException("IDocument.RemoveChild"); }
        global::Mono.WebBrowser.DOM.INode global::Mono.WebBrowser.DOM.INode.AppendChild(global::Mono.WebBrowser.DOM.INode a0) { throw new global::System.NotSupportedException("IDocument.AppendChild"); }
        void global::Mono.WebBrowser.DOM.INode.FireEvent(global::System.String a0) { throw new global::System.NotSupportedException("IDocument.FireEvent"); }
        global::System.Int32 global::Mono.WebBrowser.DOM.INode.GetHashCode() { return base.GetHashCode(); }
        global::System.Boolean global::Mono.WebBrowser.DOM.INode.Equals(global::System.Object a0) { return object.ReferenceEquals(this, a0); }
        void global::Mono.WebBrowser.DOM.INode.AttachEventHandler(global::System.String a0, global::System.EventHandler a1) { throw new global::System.NotSupportedException("IDocument.AttachEventHandler"); }
        void global::Mono.WebBrowser.DOM.INode.DetachEventHandler(global::System.String a0, global::System.EventHandler a1) { throw new global::System.NotSupportedException("IDocument.DetachEventHandler"); }
        void global::Mono.WebBrowser.DOM.INode.AttachEventHandler(global::System.String a0, global::System.Delegate a1) { throw new global::System.NotSupportedException("IDocument.AttachEventHandler"); }
        void global::Mono.WebBrowser.DOM.INode.DetachEventHandler(global::System.String a0, global::System.Delegate a1) { throw new global::System.NotSupportedException("IDocument.DetachEventHandler"); }
        global::Mono.WebBrowser.DOM.IAttributeCollection global::Mono.WebBrowser.DOM.INode.Attributes { get { throw new global::System.NotSupportedException("IDocument.Attributes"); } }
        global::Mono.WebBrowser.DOM.INodeList global::Mono.WebBrowser.DOM.INode.ChildNodes { get { throw new global::System.NotSupportedException("IDocument.ChildNodes"); } }
        global::Mono.WebBrowser.DOM.INode global::Mono.WebBrowser.DOM.INode.FirstChild { get { throw new global::System.NotSupportedException("IDocument.FirstChild"); } }
        global::Mono.WebBrowser.DOM.INode global::Mono.WebBrowser.DOM.INode.LastChild { get { throw new global::System.NotSupportedException("IDocument.LastChild"); } }
        global::System.String global::Mono.WebBrowser.DOM.INode.LocalName { get { throw new global::System.NotSupportedException("IDocument.LocalName"); } }
        global::Mono.WebBrowser.DOM.INode global::Mono.WebBrowser.DOM.INode.Next { get { throw new global::System.NotSupportedException("IDocument.Next"); } }
        global::Mono.WebBrowser.DOM.IDocument global::Mono.WebBrowser.DOM.INode.Owner { get { throw new global::System.NotSupportedException("IDocument.Owner"); } }
        global::Mono.WebBrowser.DOM.INode global::Mono.WebBrowser.DOM.INode.Parent { get { throw new global::System.NotSupportedException("IDocument.Parent"); } }
        global::Mono.WebBrowser.DOM.INode global::Mono.WebBrowser.DOM.INode.Previous { get { throw new global::System.NotSupportedException("IDocument.Previous"); } }
        global::Mono.WebBrowser.DOM.NodeType global::Mono.WebBrowser.DOM.INode.Type { get { throw new global::System.NotSupportedException("IDocument.Type"); } }
        global::System.String global::Mono.WebBrowser.DOM.INode.Value { get { throw new global::System.NotSupportedException("IDocument.Value"); } set { throw new global::System.NotSupportedException("IDocument.Value"); } }
        global::System.IntPtr global::Mono.WebBrowser.DOM.INode.AccessibleObject { get { throw new global::System.NotSupportedException("IDocument.AccessibleObject"); } }
        event global::Mono.WebBrowser.DOM.NodeEventHandler global::Mono.WebBrowser.DOM.INode.Click { add { throw new global::System.NotSupportedException("IDocument.Click"); } remove { } }
        event global::Mono.WebBrowser.DOM.NodeEventHandler global::Mono.WebBrowser.DOM.INode.DoubleClick { add { throw new global::System.NotSupportedException("IDocument.DoubleClick"); } remove { } }
        event global::Mono.WebBrowser.DOM.NodeEventHandler global::Mono.WebBrowser.DOM.INode.KeyDown { add { throw new global::System.NotSupportedException("IDocument.KeyDown"); } remove { } }
        event global::Mono.WebBrowser.DOM.NodeEventHandler global::Mono.WebBrowser.DOM.INode.KeyPress { add { throw new global::System.NotSupportedException("IDocument.KeyPress"); } remove { } }
        event global::Mono.WebBrowser.DOM.NodeEventHandler global::Mono.WebBrowser.DOM.INode.KeyUp { add { throw new global::System.NotSupportedException("IDocument.KeyUp"); } remove { } }
        event global::Mono.WebBrowser.DOM.NodeEventHandler global::Mono.WebBrowser.DOM.INode.MouseDown { add { throw new global::System.NotSupportedException("IDocument.MouseDown"); } remove { } }
        event global::Mono.WebBrowser.DOM.NodeEventHandler global::Mono.WebBrowser.DOM.INode.MouseEnter { add { throw new global::System.NotSupportedException("IDocument.MouseEnter"); } remove { } }
        event global::Mono.WebBrowser.DOM.NodeEventHandler global::Mono.WebBrowser.DOM.INode.MouseLeave { add { throw new global::System.NotSupportedException("IDocument.MouseLeave"); } remove { } }
        event global::Mono.WebBrowser.DOM.NodeEventHandler global::Mono.WebBrowser.DOM.INode.MouseMove { add { throw new global::System.NotSupportedException("IDocument.MouseMove"); } remove { } }
        event global::Mono.WebBrowser.DOM.NodeEventHandler global::Mono.WebBrowser.DOM.INode.MouseOver { add { throw new global::System.NotSupportedException("IDocument.MouseOver"); } remove { } }
        event global::Mono.WebBrowser.DOM.NodeEventHandler global::Mono.WebBrowser.DOM.INode.MouseUp { add { throw new global::System.NotSupportedException("IDocument.MouseUp"); } remove { } }
        event global::Mono.WebBrowser.DOM.NodeEventHandler global::Mono.WebBrowser.DOM.INode.OnFocus { add { throw new global::System.NotSupportedException("IDocument.OnFocus"); } remove { } }
        event global::Mono.WebBrowser.DOM.NodeEventHandler global::Mono.WebBrowser.DOM.INode.OnBlur { add { throw new global::System.NotSupportedException("IDocument.OnBlur"); } remove { } }
    }

    public class UnsupportedWindow : global::Mono.WebBrowser.DOM.IWindow
    {
        void global::Mono.WebBrowser.DOM.IWindow.AttachEventHandler(global::System.String a0, global::System.EventHandler a1) { throw new global::System.NotSupportedException("IWindow.AttachEventHandler"); }
        void global::Mono.WebBrowser.DOM.IWindow.DetachEventHandler(global::System.String a0, global::System.EventHandler a1) { throw new global::System.NotSupportedException("IWindow.DetachEventHandler"); }
        void global::Mono.WebBrowser.DOM.IWindow.Focus() { throw new global::System.NotSupportedException("IWindow.Focus"); }
        global::System.Boolean global::Mono.WebBrowser.DOM.IWindow.Equals(global::System.Object a0) { return object.ReferenceEquals(this, a0); }
        global::System.Int32 global::Mono.WebBrowser.DOM.IWindow.GetHashCode() { return base.GetHashCode(); }
        void global::Mono.WebBrowser.DOM.IWindow.Open(global::System.String a0) { throw new global::System.NotSupportedException("IWindow.Open"); }
        void global::Mono.WebBrowser.DOM.IWindow.ScrollTo(global::System.Int32 a0, global::System.Int32 a1) { throw new global::System.NotSupportedException("IWindow.ScrollTo"); }
        global::Mono.WebBrowser.DOM.IDocument global::Mono.WebBrowser.DOM.IWindow.Document { get { throw new global::System.NotSupportedException("IWindow.Document"); } }
        global::Mono.WebBrowser.DOM.IWindowCollection global::Mono.WebBrowser.DOM.IWindow.Frames { get { throw new global::System.NotSupportedException("IWindow.Frames"); } }
        global::System.String global::Mono.WebBrowser.DOM.IWindow.Name { get { throw new global::System.NotSupportedException("IWindow.Name"); } set { throw new global::System.NotSupportedException("IWindow.Name"); } }
        global::Mono.WebBrowser.DOM.IWindow global::Mono.WebBrowser.DOM.IWindow.Parent { get { throw new global::System.NotSupportedException("IWindow.Parent"); } }
        global::System.String global::Mono.WebBrowser.DOM.IWindow.StatusText { get { throw new global::System.NotSupportedException("IWindow.StatusText"); } }
        global::Mono.WebBrowser.DOM.IWindow global::Mono.WebBrowser.DOM.IWindow.Top { get { throw new global::System.NotSupportedException("IWindow.Top"); } }
        global::Mono.WebBrowser.DOM.IHistory global::Mono.WebBrowser.DOM.IWindow.History { get { throw new global::System.NotSupportedException("IWindow.History"); } }
        event global::System.EventHandler global::Mono.WebBrowser.DOM.IWindow.Load { add { throw new global::System.NotSupportedException("IWindow.Load"); } remove { } }
        event global::System.EventHandler global::Mono.WebBrowser.DOM.IWindow.Unload { add { throw new global::System.NotSupportedException("IWindow.Unload"); } remove { } }
        event global::System.EventHandler global::Mono.WebBrowser.DOM.IWindow.OnFocus { add { throw new global::System.NotSupportedException("IWindow.OnFocus"); } remove { } }
        event global::System.EventHandler global::Mono.WebBrowser.DOM.IWindow.OnBlur { add { throw new global::System.NotSupportedException("IWindow.OnBlur"); } remove { } }
        event global::System.EventHandler global::Mono.WebBrowser.DOM.IWindow.Error { add { throw new global::System.NotSupportedException("IWindow.Error"); } remove { } }
        event global::System.EventHandler global::Mono.WebBrowser.DOM.IWindow.Scroll { add { throw new global::System.NotSupportedException("IWindow.Scroll"); } remove { } }
    }

}
