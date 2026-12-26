// SPDX-License-Identifier: LGPL-2.1-only
// s2msg_waitmessage_send_probe: a cross-thread SendMessage that is pending
// while the receiver's queue has been checked (so QS_SENDMESSAGE is no longer
// "new"), then the receiver waits. Measures, per wait kind, whether the
// window procedure runs inside the wait, whether the wait returns on its
// own, and whether the sender is released before a 2 s rescue post.
//
// x86_64-w64-mingw32-gcc -O0 -static -o probe.exe s2msg_waitmessage_send_probe.c -luser32
#include <windows.h>
#include <stdio.h>

static HWND g_hwnd;
static volatile LONG g_wndproc_ran;
static volatile LONG g_send_done;
static volatile ULONGLONG g_send_done_at;

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_USER + 1) {
        InterlockedExchange(&g_wndproc_ran, 1);
        return 0x1234;
    }
    return DefWindowProcW(h, m, w, l);
}

static DWORD WINAPI sender(LPVOID p) {
    if (p != 0) Sleep(300);  // late: send after the receiver is parked
    LRESULT r = SendMessageW(g_hwnd, WM_USER + 1, 0, 0);
    g_send_done_at = GetTickCount64();
    InterlockedExchange(&g_send_done, r == 0x1234 ? 1 : 2);
    return 0;
}

static DWORD WINAPI rescuer(LPVOID p) {
    Sleep(2000);
    PostMessageW(g_hwnd, WM_USER + 9, 0, 0);
    (void)p;
    return 0;
}

enum Mark { MARK_GQS, MARK_PEEK_QS_POST, MARK_NONE_LATE_SEND };
enum Wait { WAIT_MESSAGE, WAIT_MSGWAIT, WAIT_MSGWAIT_SEND_ONLY };

static void run_case(const char* name, enum Mark mark, enum Wait wait) {
    MSG m;
    while (PeekMessageW(&m, 0, 0, 0, PM_REMOVE)) {}
    g_wndproc_ran = 0;
    g_send_done = 0;
    const BOOL late = mark == MARK_NONE_LATE_SEND;
    HANDLE s = CreateThread(0, 0, sender, late ? (LPVOID)1 : 0, 0, 0);
    // Let the send queue up (a late send arrives once the wait has begun).
    if (!late) Sleep(200);
    LONG ran_before = g_wndproc_ran;
    DWORD status = 0;
    BOOL peeked = FALSE;
    if (mark == MARK_GQS) {
        status = GetQueueStatus(QS_ALLINPUT);
    } else if (mark == MARK_PEEK_QS_POST) {
        peeked = PeekMessageW(&m, 0, 0, 0, PM_NOREMOVE | PM_QS_POSTMESSAGE);
    }
    LONG ran_after_mark = g_wndproc_ran;
    HANDLE r = CreateThread(0, 0, rescuer, 0, 0, 0);
    ULONGLONG t0 = GetTickCount64();
    DWORD wret = 0;
    if (wait == WAIT_MESSAGE) {
        wret = WaitMessage();
    } else if (wait == WAIT_MSGWAIT) {
        wret = MsgWaitForMultipleObjects(0, 0, FALSE, 3000, QS_ALLINPUT);
    } else {
        wret = MsgWaitForMultipleObjects(0, 0, FALSE, 3000, QS_SENDMESSAGE);
    }
    ULONGLONG t1 = GetTickCount64();
    LONG ran_in_wait = g_wndproc_ran;
    LONG done_in_wait = g_send_done;
    // Release the sender for the next case, whatever happened.
    while (PeekMessageW(&m, 0, 0, 0, PM_REMOVE)) {}
    WaitForSingleObject(s, 3000);
    WaitForSingleObject(r, 3000);
    CloseHandle(s);
    CloseHandle(r);
    printf("%s mark_status=%08lx mark_peeked=%d ran_before=%ld ran_after_mark=%ld "
           "wait_ret=%lu wait_ms_lt_1500=%d wndproc_in_wait=%ld sender_released_in_wait=%ld\n",
           name, status, peeked, ran_before, ran_after_mark, wret,
           (t1 - t0) < 1500 ? 1 : 0, ran_in_wait, done_in_wait);
}

int main(void) {
    setvbuf(stdout, 0, _IONBF, 0);
    WNDCLASSW wc = {0};
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleW(0);
    wc.lpszClassName = L"WaitSendProbe";
    RegisterClassW(&wc);
    g_hwnd = CreateWindowW(L"WaitSendProbe", L"probe", WS_OVERLAPPED, 0, 0, 10, 10, 0, 0,
                           wc.hInstance, 0);
    printf("ptr=%u\n", (unsigned)sizeof(void*));
    run_case("gqs_then_waitmessage", MARK_GQS, WAIT_MESSAGE);
    run_case("peek_qs_post_then_waitmessage", MARK_PEEK_QS_POST, WAIT_MESSAGE);
    run_case("gqs_then_msgwait_allinput", MARK_GQS, WAIT_MSGWAIT);
    run_case("gqs_then_msgwait_sendonly", MARK_GQS, WAIT_MSGWAIT_SEND_ONLY);
    run_case("peek_qs_post_then_msgwait_allinput", MARK_PEEK_QS_POST, WAIT_MSGWAIT);
    run_case("late_send_into_waitmessage", MARK_NONE_LATE_SEND, WAIT_MESSAGE);
    run_case("late_send_into_msgwait_allinput", MARK_NONE_LATE_SEND, WAIT_MSGWAIT);
    DestroyWindow(g_hwnd);
    return 0;
}
