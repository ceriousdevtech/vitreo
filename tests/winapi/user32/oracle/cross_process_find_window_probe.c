// SPDX-License-Identifier: LGPL-2.1-only
// cross_process_find_window_probe: a parent starts a child that creates one
// visible top-level window, then looks for that window the ways a launcher
// does: EnumWindows + GetWindowThreadProcessId, FindWindowW, and the
// per-window queries made from another process.
#include <windows.h>
#include <stdio.h>
#include <string.h>

static const WCHAR kClass[] = L"vitreoProbeGameWnd";
static const WCHAR kTitle[] = L"Probe Game Window";

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_APP + 1) return 0x1234;
    if (m == WM_APP + 3) { SetWindowTextW(h, L"Renamed"); SetWindowLongPtrW(h, GWLP_USERDATA, 0x77); return 1; }
    if (m == WM_COPYDATA) return ((COPYDATASTRUCT*)l)->cbData + 1000;
    return DefWindowProcW(h, m, w, l);
}

static int child_main(void) {
    WNDCLASSW wc = {0};
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = kClass;
    RegisterClassW(&wc);
    HWND h = CreateWindowExW(0, kClass, kTitle, WS_OVERLAPPEDWINDOW, 50, 60, 400, 300, NULL, NULL, wc.hInstance, NULL);
    ShowWindow(h, SW_SHOW);
    UpdateWindow(h);
    DWORD end = GetTickCount() + 8000;
    MSG msg;
    while (GetTickCount() < end) {
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) return 0;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        Sleep(10);
    }
    return 0;
}

struct Find { DWORD pid; HWND found; int total; int of_pid; int visible_of_pid; };
static BOOL CALLBACK each(HWND h, LPARAM lp) {
    struct Find* f = (struct Find*)lp;
    DWORD pid = 0;
    f->total++;
    GetWindowThreadProcessId(h, &pid);
    if (pid == f->pid) {
        f->of_pid++;
        if (IsWindowVisible(h)) { f->visible_of_pid++; if (!f->found) f->found = h; }
    }
    return TRUE;
}

int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc > 1 && !strcmp(argv[1], "child")) return child_main();
    printf("bits=%d\n", (int)(sizeof(void*) * 8));
    WCHAR self[MAX_PATH], cmd[MAX_PATH + 16];
    GetModuleFileNameW(NULL, self, MAX_PATH);
    wsprintfW(cmd, L"\"%s\" child", self);
    STARTUPINFOW si = {sizeof si};
    PROCESS_INFORMATION pi = {0};
    if (!CreateProcessW(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) { printf("CreateProcess gle=%lu\n", GetLastError()); return 1; }
    DWORD idle = WaitForInputIdle(pi.hProcess, 5000);
    printf("WaitForInputIdle=%lu\n", idle);
    struct Find f = {pi.dwProcessId, NULL, 0, 0, 0};
    for (int i = 0; i < 50 && !f.found; ++i) { f.total = f.of_pid = f.visible_of_pid = 0; EnumWindows(each, (LPARAM)&f); if (!f.found) Sleep(100); }
    printf("EnumWindows any=%d of_child=%d visible_of_child=%d found=%d\n", f.total > 0, f.of_pid > 0, f.visible_of_pid, f.found != NULL);
    HWND byname = FindWindowW(kClass, kTitle);
    HWND byclass = FindWindowW(kClass, NULL);
    HWND bytitle = FindWindowW(NULL, kTitle);
    printf("FindWindow class+title=%d class=%d title=%d same_as_enum=%d\n", byname != NULL, byclass != NULL, bytitle != NULL, byname == f.found);
    HWND h = f.found ? f.found : byname;
    if (h) {
        WCHAR t[128] = {0}, c[128] = {0};
        DWORD pid = 0, tid = GetWindowThreadProcessId(h, &pid);
        int tl = GetWindowTextLengthW(h); int tn = GetWindowTextW(h, t, 128); int cn = GetClassNameW(h, c, 128);
        printf("pid_match=%d tid_match=%d IsWindow=%d IsWindowVisible=%d IsIconic=%d IsWindowEnabled=%d IsWindowUnicode=%d IsHungAppWindow=%d\n",
               pid == pi.dwProcessId, tid == pi.dwThreadId, IsWindow(h), IsWindowVisible(h), IsIconic(h), IsWindowEnabled(h), IsWindowUnicode(h), IsHungAppWindow(h));
        printf("TextLength=%d Text=%d '%ls' Class=%d '%ls'\n", tl, tn, t, cn, c);
        char ta[128] = {0}; int tan = GetWindowTextA(h, ta, 128); int itn = InternalGetWindowText(h, t, 128);
        printf("TextA=%d '%s' InternalGetWindowText=%d\n", tan, ta, itn);
        RECT r = {0}, cr = {0}; BOOL gr = GetWindowRect(h, &r), gc = GetClientRect(h, &cr);
        printf("GetWindowRect=%d %ldx%ld at %ld,%ld GetClientRect=%d nonempty=%d\n", gr, r.right - r.left, r.bottom - r.top, r.left, r.top, gc, cr.right > 0 && cr.bottom > 0);
        SetLastError(0);
        LONG_PTR style = GetWindowLongPtrW(h, GWL_STYLE), ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
        printf("Style visible=%d caption=%d ExStyle=0x%llx gle=%lu\n", (style & WS_VISIBLE) != 0, (style & WS_CAPTION) == WS_CAPTION, (unsigned long long)ex, GetLastError());
        SetLastError(0);
        LONG_PTR wp = GetWindowLongPtrW(h, GWLP_WNDPROC); DWORD e1 = GetLastError();
        SetLastError(0);
        LONG_PTR hi = GetWindowLongPtrW(h, GWLP_HINSTANCE); DWORD e2 = GetLastError();
        printf("GWLP_WNDPROC zero=%d gle=%lu GWLP_HINSTANCE zero=%d gle=%lu\n", wp == 0, e1, hi == 0, e2);
        printf("Owner=%d Parent=%d Ancestor_root_self=%d TopWindow_child=%d\n", GetWindow(h, GW_OWNER) != NULL, GetParent(h) != NULL, GetAncestor(h, GA_ROOT) == h, GetTopWindow(h) != NULL);
        WINDOWINFO wi = {sizeof wi}; BOOL gwi = GetWindowInfo(h, &wi);
        printf("GetWindowInfo=%d status_active=%lu atom_nonzero=%d\n", gwi, wi.dwWindowStatus, wi.atomWindowType != 0);
        WINDOWPLACEMENT wpl = {sizeof wpl}; BOOL gp = GetWindowPlacement(h, &wpl);
        printf("GetWindowPlacement=%d showCmd=%u normal=%ldx%ld at %ld,%ld length=%u\n", gp, wpl.showCmd, wpl.rcNormalPosition.right - wpl.rcNormalPosition.left,
               wpl.rcNormalPosition.bottom - wpl.rcNormalPosition.top, wpl.rcNormalPosition.left, wpl.rcNormalPosition.top, wpl.length);
        DWORD_PTR res = 0; LRESULT ok = SendMessageTimeoutW(h, WM_APP + 1, 0, 0, SMTO_ABORTIFHUNG, 2000, &res);
        printf("SendMessageTimeout ok=%d result=0x%llx\n", ok != 0, (unsigned long long)res);
        char payload[16] = "hello"; COPYDATASTRUCT cds = {7, 6, payload};
        printf("WM_COPYDATA result=%lld\n", (long long)SendMessageW(h, WM_COPYDATA, 0, (LPARAM)&cds));
        printf("PostMessage=%d\n", PostMessageW(h, WM_APP + 2, 0, 0));
        GUITHREADINFO gti = {sizeof gti}; SetLastError(0); BOOL g = GetGUIThreadInfo(tid, &gti);
        printf("GetGUIThreadInfo=%d gle=%lu flags=0x%lx active_is_h=%d active_null=%d focus_null=%d capture_null=%d menu_null=%d movesize_null=%d caret_null=%d\n",
               g, GetLastError(), gti.flags, gti.hwndActive == h, gti.hwndActive == NULL, gti.hwndFocus == NULL, gti.hwndCapture == NULL,
               gti.hwndMenuOwner == NULL, gti.hwndMoveSize == NULL, gti.hwndCaret == NULL);
        GUITHREADINFO bad = {8}; SetLastError(0); g = GetGUIThreadInfo(tid, &bad);
        printf("GetGUIThreadInfo(cbSize 8)=%d gle=%lu\n", g, GetLastError());
        GUITHREADINFO nt = {sizeof nt}; SetLastError(0); g = GetGUIThreadInfo(0x7ffffff0, &nt);
        printf("GetGUIThreadInfo(bogus tid)=%d gle=%lu\n", g, GetLastError());
        GUITHREADINFO me = {sizeof me}; SetLastError(0); g = GetGUIThreadInfo(GetCurrentThreadId(), &me);
        printf("GetGUIThreadInfo(self, no windows)=%d gle=%lu flags=0x%lx active_null=%d\n", g, GetLastError(), me.flags, me.hwndActive == NULL);
        GUITHREADINFO fg = {sizeof fg}; SetLastError(0); g = GetGUIThreadInfo(0, &fg);
        printf("GetGUIThreadInfo(0)=%d gle=%lu\n", g, GetLastError());
        SetLastError(0); g = GetGUIThreadInfo(tid, NULL);
        printf("GetGUIThreadInfo(NULL)=%d gle=%lu\n", g, GetLastError());
        SetLastError(0); LONG_PTR id = GetWindowLongPtrW(h, GWLP_ID); DWORD e3 = GetLastError();
        SetLastError(0); LONG_PTR ud = GetWindowLongPtrW(h, GWLP_USERDATA); DWORD e4 = GetLastError();
        SetLastError(0); LONG_PTR hp = GetWindowLongPtrW(h, GWLP_HWNDPARENT); DWORD e5 = GetLastError();
        SetLastError(0); LONG_PTR x0 = GetWindowLongPtrW(h, 0); DWORD e6 = GetLastError();
        SetLastError(0); LONG l32 = GetWindowLongW(h, GWL_STYLE); DWORD e7 = GetLastError();
        SetLastError(0); LONG la = GetWindowLongA(h, GWL_STYLE); DWORD e8 = GetLastError();
        printf("GWLP_ID=%lld gle=%lu USERDATA=0x%llx gle=%lu HWNDPARENT=%lld gle=%lu extra0=%lld gle=%lu LongW_style_visible=%d gle=%lu LongA_same=%d gle=%lu\n",
               (long long)id, e3, (unsigned long long)ud, e4, (long long)hp, e5, (long long)x0, e6, (l32 & WS_VISIBLE) != 0, e7, la == l32, e8);
        SetLastError(0); LONG_PTR sw = SetWindowLongPtrW(h, GWLP_USERDATA, 5); DWORD e9 = GetLastError();
        printf("SetWindowLongPtr(USERDATA) from peer=%lld gle=%lu IsZoomed=%d\n", (long long)sw, e9, IsZoomed(h));
        SetLastError(0); int cna = GetClassNameA(h, ta, 4); DWORD e10 = GetLastError();
        printf("GetClassNameA(max 4)=%d '%s' gle=%lu\n", cna, ta, e10);
        SetLastError(0); int gt2 = GetWindowTextW(h, t, 6); printf("GetWindowTextW(max 6)=%d '%ls'\n", gt2, t);
        SendMessageW(h, WM_APP + 3, 0, 0);
        WCHAR t3[64] = {0}; int n3 = GetWindowTextW(h, t3, 64);
        printf("after owner SetWindowText: %d '%ls' FindWindow(new title)=%d USERDATA=0x%llx\n", n3, t3, FindWindowW(NULL, L"Renamed") == h,
               (unsigned long long)GetWindowLongPtrW(h, GWLP_USERDATA));
        printf("Close PostMessage=%d\n", PostMessageW(h, WM_CLOSE, 0, 0));
        DWORD w = WaitForSingleObject(pi.hProcess, 3000);
        printf("child exit wait=%lu IsWindow_after=%d\n", w, IsWindow(h));
    }
    TerminateProcess(pi.hProcess, 0);
    return 0;
}
