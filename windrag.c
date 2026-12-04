/* windrag - hold Win + left-drag anywhere in a window to move it.
 * Release at a screen edge to snap (left/right half, quarters in corners,
 * maximize at the top), using Windows' own snapping.
 * Pure Win32, no C runtime. Quit: Ctrl+Alt+Win+Q
 *
 * The Win key is watched with Raw Input, which never delays input. The
 * low-level mouse hook only exists while Win is held (or a drag is still
 * running), so the rest of the time no mouse event passes through here.
 *
 * Threads: the hook thread only records state and returns immediately.
 * A mover thread applies the newest cursor position with a synchronous
 * SetWindowPos, so moves never queue up behind a slow app.
 */
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#define WINVER 0x0A00
#include <windows.h>

enum { Z_NONE, Z_LEFT, Z_RIGHT, Z_MAX, Z_TL, Z_TR, Z_BL, Z_BR };

/* shared between hook thread and mover thread */
static volatile LONG   g_drag;      /* hook: button held, we own it */
static volatile LONG   g_startReq;
static volatile LONG   g_endReq;
static volatile LONG64 g_pt;        /* packed latest cursor pos */
static HWND            g_target;
static POINT           g_down;
static HANDLE          g_ev;

/* hook thread only */
static HWND  g_msgwnd;
static HHOOK g_hook;
static BOOL  g_lwin, g_rwin;

/* mover thread only */
static HWND  g_wnd, g_ov;
static POINT g_off;
static BOOL  g_active;
static int   g_zone;
static RECT  g_zoneRc;
static INPUT g_in[8];
static BOOL (WINAPI *pIsWindowArranged)(HWND);

static LONG64 pack(POINT p) { return ((LONG64)p.y << 32) | (ULONG)p.x; }
static POINT unpack(LONG64 v) { POINT p; p.x = (LONG)(v & 0xFFFFFFFF); p.y = (LONG)(v >> 32); return p; }

static BOOL win_held(void)
{
    return ((GetAsyncKeyState(VK_LWIN) | GetAsyncKeyState(VK_RWIN)) & 0x8000) != 0;
}

static BOOL is_shell(HWND w)
{
    WCHAR c[24];
    if (!GetClassNameW(w, c, 24)) return TRUE;
    return !lstrcmpW(c, L"Progman") || !lstrcmpW(c, L"WorkerW") ||
           !lstrcmpW(c, L"Shell_TrayWnd") || !lstrcmpW(c, L"Shell_SecondaryTrayWnd");
}

/* ---------------- hook thread: record and return ---------------- */

static LRESULT CALLBACK mouse_proc(int code, WPARAM wp, LPARAM lp)
{
    if (code == HC_ACTION) {
        MSLLHOOKSTRUCT *m = (MSLLHOOKSTRUCT *)lp;
        if (g_drag) {
            if (wp == WM_MOUSEMOVE) {
                InterlockedExchange64(&g_pt, pack(m->pt));
                SetEvent(g_ev);
            } else if (wp == WM_LBUTTONUP) {
                InterlockedExchange64(&g_pt, pack(m->pt));
                g_drag = 0;
                InterlockedExchange(&g_endReq, 1);
                SetEvent(g_ev);
                PostMessageW(g_msgwnd, WM_APP, 0, 0); /* Win may be up already */
                return 1;
            }
        } else if (wp == WM_LBUTTONDOWN && win_held()) {
            HWND w = GetAncestor(WindowFromPoint(m->pt), GA_ROOT);
            if (w && !is_shell(w)) {
                g_target = w;
                g_down = m->pt;
                InterlockedExchange64(&g_pt, pack(m->pt));
                g_drag = 1;
                InterlockedExchange(&g_startReq, 1);
                SetEvent(g_ev);
                return 1; /* swallow the click */
            }
        }
    }
    return CallNextHookEx(0, code, wp, lp);
}

static void sync_hook(void)
{
    BOOL want = g_lwin || g_rwin || g_drag;
    if (want && !g_hook) {
        g_hook = SetWindowsHookExW(WH_MOUSE_LL, mouse_proc, GetModuleHandleW(0), 0);
    } else if (!want && g_hook) {
        UnhookWindowsHookEx(g_hook);
        g_hook = 0;
    }
}

static LRESULT CALLBACK wnd_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_INPUT) {
        static RAWINPUT ri;
        UINT sz = sizeof ri;
        if (GetRawInputData((HRAWINPUT)lp, RID_INPUT, &ri, &sz, sizeof(RAWINPUTHEADER)) != (UINT)-1 &&
            ri.header.dwType == RIM_TYPEKEYBOARD) {
            BOOL down = !(ri.data.keyboard.Flags & RI_KEY_BREAK);
            if (ri.data.keyboard.VKey == VK_LWIN)      { g_lwin = down; sync_hook(); }
            else if (ri.data.keyboard.VKey == VK_RWIN) { g_rwin = down; sync_hook(); }
        }
    } else if (msg == WM_APP) {
        sync_hook();
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* ---------------- mover thread ---------------- */

static void key(int *n, WORD vk, BOOL up)
{
    INPUT *i = &g_in[(*n)++];
    i->type = INPUT_KEYBOARD;
    i->ki.wVk = vk;
    i->ki.dwFlags = (up ? KEYEVENTF_KEYUP : 0) |
                    (vk >= VK_LEFT && vk <= VK_DOWN ? KEYEVENTF_EXTENDEDKEY : 0);
}

static void tap(int *n, WORD vk) { key(n, vk, FALSE); key(n, vk, TRUE); }

static void start_drag(void)
{
    RECT r;
    WINDOWPLACEMENT wp;
    int n = 0;

    g_wnd = g_target;
    tap(&n, 0xE8); /* unassigned key: releasing Win won't open Start */
    SendInput(n, g_in, sizeof(INPUT));
    GetCursorPos(&g_down);

    GetWindowRect(g_wnd, &r);
    g_off.x = g_down.x - r.left;
    g_off.y = g_down.y - r.top;

    wp.length = sizeof wp;
    if ((IsZoomed(g_wnd) || (pIsWindowArranged && pIsWindowArranged(g_wnd))) &&
        GetWindowPlacement(g_wnd, &wp)) {
        /* Back to normal size, cursor keeps its relative x on the window. */
        LONG ow = r.right - r.left;
        LONG nw = wp.rcNormalPosition.right - wp.rcNormalPosition.left;
        LONG nh = wp.rcNormalPosition.bottom - wp.rcNormalPosition.top;
        g_off.x = ow ? (LONG)((LONG64)g_off.x * nw / ow) : nw / 2;
        if (g_off.y > nh / 2) g_off.y = nh / 2;
        if (IsZoomed(g_wnd)) ShowWindow(g_wnd, SW_RESTORE);
        SetWindowPos(g_wnd, 0, g_down.x - g_off.x, g_down.y - g_off.y, nw, nh,
                     SWP_NOZORDER | SWP_NOACTIVATE);
    }
    SetForegroundWindow(g_wnd);
    g_zone = Z_NONE;
    g_active = TRUE;
}

static int zone_at(POINT p, RECT *out)
{
    MONITORINFO mi;
    RECT M, W;
    LONG t, c, mx, my;
    int z = Z_NONE;
    BOOL l, r, top, bot;

    mi.cbSize = sizeof mi;
    if (!GetMonitorInfoW(MonitorFromPoint(p, MONITOR_DEFAULTTONEAREST), &mi)) return Z_NONE;
    M = mi.rcMonitor; W = mi.rcWork;
    t = (M.bottom - M.top) / 216 + 1;   /* edge thickness, ~5px at 1080p */
    c = (M.bottom - M.top) / 8;         /* corner reach along an edge */

    l   = p.x <= M.left + t;
    r   = p.x >= M.right - 1 - t;
    top = p.y < M.top + c;
    bot = p.y > M.bottom - 1 - c;
    if (l)      z = top ? Z_TL : bot ? Z_BL : Z_LEFT;
    else if (r) z = top ? Z_TR : bot ? Z_BR : Z_RIGHT;
    else if (p.y <= M.top + t)
        z = p.x < M.left + c ? Z_TL : p.x > M.right - 1 - c ? Z_TR : Z_MAX;

    mx = W.left + (W.right - W.left) / 2;
    my = W.top + (W.bottom - W.top) / 2;
    *out = W;
    switch (z) {
    case Z_LEFT:  out->right = mx; break;
    case Z_RIGHT: out->left = mx; break;
    case Z_TL:    out->right = mx; out->bottom = my; break;
    case Z_TR:    out->left = mx;  out->bottom = my; break;
    case Z_BL:    out->right = mx; out->top = my; break;
    case Z_BR:    out->left = mx;  out->top = my; break;
    }
    return z;
}

static void update_drag(void)
{
    POINT p;
    RECT zr;
    int z;

    /* The real cursor, not the hook's pt: the hook's value can differ from
     * where the cursor ends up (acceleration, clipping), and this is always
     * the newest position. */
    if (!GetCursorPos(&p)) p = unpack(g_pt);
    InterlockedExchange64(&g_pt, pack(p));

    SetWindowPos(g_wnd, 0, p.x - g_off.x, p.y - g_off.y, 0, 0,
                 SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);

    z = zone_at(p, &zr);
    if (z == g_zone && (z == Z_NONE || EqualRect(&zr, &g_zoneRc))) return;
    g_zone = z;
    g_zoneRc = zr;
    if (z == Z_NONE)
        ShowWindow(g_ov, SW_HIDE);
    else /* preview sits just behind the dragged window */
        SetWindowPos(g_ov, g_wnd, zr.left, zr.top, zr.right - zr.left, zr.bottom - zr.top,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

static void end_drag(void)
{
    int n = 0;
    BOOL fake;
    WORD h;

    ShowWindow(g_ov, SW_HIDE);
    g_active = FALSE;
    if (g_zone == Z_NONE) return;

    if (g_zone == Z_MAX) { ShowWindow(g_wnd, SW_MAXIMIZE); return; }

    /* Center the window on the target monitor so Windows snaps it there. */
    {
        RECT r;
        MONITORINFO mi;
        POINT p = unpack(g_pt);
        mi.cbSize = sizeof mi;
        GetMonitorInfoW(MonitorFromPoint(p, MONITOR_DEFAULTTONEAREST), &mi);
        GetWindowRect(g_wnd, &r);
        SetWindowPos(g_wnd, 0,
                     (mi.rcWork.left + mi.rcWork.right - (r.right - r.left)) / 2,
                     (mi.rcWork.top + mi.rcWork.bottom - (r.bottom - r.top)) / 2, 0, 0,
                     SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
    SetForegroundWindow(g_wnd);

    /* Native snap: Win+Left/Right, then Win+Up/Down for quarters. */
    fake = !win_held();
    if (fake) key(&n, VK_LWIN, FALSE);
    h = (g_zone == Z_RIGHT || g_zone == Z_TR || g_zone == Z_BR) ? VK_RIGHT : VK_LEFT;
    tap(&n, h);
    if (g_zone == Z_TL || g_zone == Z_TR) tap(&n, VK_UP);
    if (g_zone == Z_BL || g_zone == Z_BR) tap(&n, VK_DOWN);
    if (fake) key(&n, VK_LWIN, TRUE);
    SendInput(n, g_in, sizeof(INPUT));
}

static DWORD WINAPI mover(LPVOID unused)
{
    static WNDCLASSW wc;
    MSG msg;
    (void)unused;

    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(0);
    wc.hbrBackground = GetSysColorBrush(COLOR_HIGHLIGHT);
    wc.lpszClassName = L"windrag_preview";
    RegisterClassW(&wc);
    g_ov = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                           wc.lpszClassName, 0, WS_POPUP, 0, 0, 0, 0, 0, 0, wc.hInstance, 0);
    SetLayeredWindowAttributes(g_ov, 0, 70, LWA_ALPHA);

    for (;;) {
        MsgWaitForMultipleObjects(1, &g_ev, FALSE, INFINITE, QS_ALLINPUT);
        while (PeekMessageW(&msg, 0, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);

        if (InterlockedExchange(&g_startReq, 0)) start_drag();
        if (g_active) update_drag();
        if (InterlockedExchange(&g_endReq, 0) && g_active) end_drag();
    }
}

void __stdcall start(void)
{
    static WNDCLASSW wc;
    RAWINPUTDEVICE rid;
    MSG msg;

    CreateMutexW(0, FALSE, L"Local\\windrag_single_instance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) ExitProcess(0);

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    *(FARPROC *)&pIsWindowArranged = GetProcAddress(GetModuleHandleW(L"user32.dll"), "IsWindowArranged");

    g_ev = CreateEventW(0, FALSE, FALSE, 0);
    CloseHandle(CreateThread(0, 64 * 1024, mover, 0, STACK_SIZE_PARAM_IS_A_RESERVATION, 0));

    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = GetModuleHandleW(0);
    wc.lpszClassName = L"windrag_input";
    RegisterClassW(&wc);
    g_msgwnd = CreateWindowExW(0, wc.lpszClassName, 0, 0, 0, 0, 0, 0, HWND_MESSAGE, 0, wc.hInstance, 0);

    rid.usUsagePage = 0x01; /* generic desktop */
    rid.usUsage = 0x06;     /* keyboard */
    rid.dwFlags = RIDEV_INPUTSINK;
    rid.hwndTarget = g_msgwnd;
    if (!g_msgwnd || !RegisterRawInputDevices(&rid, 1, sizeof rid)) ExitProcess(1);

    RegisterHotKey(0, 1, MOD_CONTROL | MOD_ALT | MOD_WIN | MOD_NOREPEAT, 'Q');

    /* Install the hook once up front so the first real Win press is fast. */
    g_lwin = TRUE; sync_hook();
    g_lwin = FALSE; sync_hook();

    while (GetMessageW(&msg, 0, 0, 0) > 0) {
        if (msg.message == WM_HOTKEY) break;
        DispatchMessageW(&msg);
    }

    if (g_hook) UnhookWindowsHookEx(g_hook);
    ExitProcess(0);
}
