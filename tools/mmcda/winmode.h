/* ==== Window modes (Vulkan renderer) ==================================================
 * Included by mmcda.c after the other feature headers.
 *
 * - Fullscreen = a borderless window over the whole monitor (the swapchain then asks for
 *   exclusive fullscreen, as before); windowed = a normal window that can be resized and
 *   maximised. Alt+Enter or F11 switches. The state, the window's client size and its
 *   position are kept in mmcda.ini [display] fullscreen / window_x / window_y / window_w /
 *   window_h (MMCDA_WINDOWED=1 starts windowed).
 * - The game's own window procedure (0x414170) rebuilds its 3D device on WM_SIZE (0x4143d0):
 *   the window is subclassed so only minimise / restore reach it; resizing is ours (the
 *   presenter rebuilds the swapchain when the client size changes).
 * - In races the picture fills the window whatever its shape: vkpresent.h stretches the
 *   game's picture to the window, the viewport planes widen (or, for a tall window,
 *   heighten) to match (viewport_setplane_hook), and the HUD pieces stay pinned to the
 *   edges (hud_blt_inner, from g_disp_w/h). Menus and the race loading screen keep their
 *   shape, with bars.
 * - Display > Mode lists "Fullscreen" and window sizes (the monitor's modes plus common
 *   ones that fit): choosing one applies it at once. The game's own race mode is left as
 *   it is (it is only the HUD canvas now).
 */

#include <limits.h>
#include <dwmapi.h>
#pragma comment(lib, "dwmapi.lib")
#define WM_MAXRES 40
static struct {
    int ready;             /* state loaded, window subclassed */
    int full;              /* fullscreen (borderless over the monitor) */
    int cw, ch, x, y;      /* windowed: client size, outer position (x = INT_MIN: centre) */
    int minimized;
    WNDPROC old;
    int nres, res_w[WM_MAXRES], res_h[WM_MAXRES];
    int drag;              /* our own move / resize drag: the hit-test code, 0 = none */
    POINT drag_pt; RECT drag_rc;
    char label[32];
} g_wm;

static void wm_save(void)
{
    char path[MAX_PATH], v[16];
    snprintf(path, sizeof path, "%smmcda.ini", g_home);
    WritePrivateProfileStringA("display", "fullscreen", g_wm.full ? "1" : "0", path);
    snprintf(v, sizeof v, "%d", g_wm.cw); WritePrivateProfileStringA("display", "window_w", v, path);
    snprintf(v, sizeof v, "%d", g_wm.ch); WritePrivateProfileStringA("display", "window_h", v, path);
    if (g_wm.x != INT_MIN) {
        snprintf(v, sizeof v, "%d", g_wm.x); WritePrivateProfileStringA("display", "window_x", v, path);
        snprintf(v, sizeof v, "%d", g_wm.y); WritePrivateProfileStringA("display", "window_y", v, path);
    }
}

static void wm_label(void)
{
    if (g_wm.full) lstrcpynA(g_wm.label, "Fullscreen", sizeof g_wm.label);
    else snprintf(g_wm.label, sizeof g_wm.label, "%dx%d", g_wm.cw, g_wm.ch);
}

/* put the window in the current state (game thread) */
static void wm_apply(void)
{
    HWND wnd = GAME_HWND;
    MONITORINFO mi = { sizeof mi };
    DWORD style, ex;
    if (!wnd) return;
    GetMonitorInfoA(MonitorFromWindow(wnd, MONITOR_DEFAULTTONEAREST), &mi);
    style = GetWindowLongA(wnd, GWL_STYLE) & ~(WS_OVERLAPPEDWINDOW | WS_POPUP | WS_DLGFRAME | WS_BORDER | WS_MAXIMIZE);
    ex = GetWindowLongA(wnd, GWL_EXSTYLE);
    G_I32(0x00617640) = 1;   /* the game's own "ignore WM_SIZE" flag, as fit_window did */
    if (g_wm.full) {
        RECT m = mi.rcMonitor;
        SetWindowLongA(wnd, GWL_STYLE, style | WS_POPUP | WS_VISIBLE);
        SetWindowPos(wnd, HWND_TOP, m.left, m.top, m.right - m.left, m.bottom - m.top, SWP_FRAMECHANGED | SWP_NOACTIVATE);
    } else {
        RECT r = { 0, 0, g_wm.cw, g_wm.ch }, w = mi.rcWork;
        int ow, oh, x = g_wm.x, y = g_wm.y;
        DWORD pol = DWMNCRP_ENABLED;
        /* give exclusive fullscreen back first: changing the window under it left a frame that
           Windows draws the old (Vista/7 basic) way, with the title bar missing while focused */
        if (g_vk.ok && g_vk.fse_active && vkReleaseFullScreenExclusiveModeEXT) {
            vkDeviceWaitIdle(g_vk.dev);
            vkReleaseFullScreenExclusiveModeEXT(g_vk.dev, g_vk.swap);
            log_msg("vulkan: exclusive fullscreen released (windowed)");
        }
        g_vk.fse_active = 0; g_vk.fse_swap = 0;   /* the next swapchain (new size) is an ordinary one */
        style |= WS_OVERLAPPEDWINDOW | WS_VISIBLE;
        SetWindowLongA(wnd, GWL_STYLE, style);
        DwmSetWindowAttribute(wnd, DWMWA_NCRENDERING_POLICY, &pol, sizeof pol);   /* the system draws the frame */
        AdjustWindowRectEx(&r, style, FALSE, ex);
        ow = r.right - r.left; oh = r.bottom - r.top;
        if (x == INT_MIN) { x = w.left + ((w.right - w.left) - ow) / 2; y = w.top + ((w.bottom - w.top) - oh) / 2; }
        /* all of it on the work area when it fits (else its top left corner) */
        if (x + ow > w.right) x = w.right - ow;
        if (y + oh > w.bottom) y = w.bottom - oh;
        if (x < w.left) x = w.left;
        if (y < w.top) y = w.top;
        SetWindowPos(wnd, HWND_NOTOPMOST, x, y, ow, oh, SWP_FRAMECHANGED);
        RedrawWindow(wnd, NULL, NULL, RDW_FRAME | RDW_INVALIDATE | RDW_UPDATENOW);
    }
    G_I32(0x00617640) = 0;
    *(volatile LONG *)0x00617658 = 0; *(volatile LONG *)0x0061765C = 0;   /* no 2D offset (WM_MOVE) */
    g_back_needed = 0;
    if (g_back) ShowWindowAsync(g_back, SW_HIDE);
    wm_label();
    log_msg("window: %s %dx%d", g_wm.full ? "fullscreen" : "windowed", g_wm.full ? (int)(mi.rcMonitor.right - mi.rcMonitor.left) : g_wm.cw,
            g_wm.full ? (int)(mi.rcMonitor.bottom - mi.rcMonitor.top) : g_wm.ch);
}

/* remember the windowed size and place after the user moved or resized it */
static void wm_track(void)
{
    HWND wnd = GAME_HWND;
    RECT c, w;
    if (!wnd || g_wm.full || IsIconic(wnd) || IsZoomed(wnd)) return;
    GetClientRect(wnd, &c); GetWindowRect(wnd, &w);
    if (c.right < 64 || c.bottom < 48) return;
    g_wm.cw = c.right; g_wm.ch = c.bottom; g_wm.x = w.left; g_wm.y = w.top;
    wm_label();
}

static void wm_toggle(const char *why)
{
    static DWORD last;
    /* one key press can arrive twice: as the key and as the game's accelerator command 7 */
    if (GetTickCount() - last < 400) return;
    last = GetTickCount();
    log_msg("window: switch (%s)", why);
    g_wm.full = !g_wm.full;   /* the window's place is kept from the player's own moves (WM_EXITSIZEMOVE) */
    wm_apply();
    wm_save();
}

static void wm_set_cursor(int show)
{
    if (show) { while (ShowCursor(TRUE) < 0) ; }
    else { while (ShowCursor(FALSE) >= 0) ; }
}

/* Moving and resizing without Windows' modal size/move loop (which holds the game's own loop
   until the mouse is let go): our drag runs on the game's message pump, so the picture
   follows the window live. Aero snap is not offered for it. */
static int wm_drag_begin(HWND h, int hit)
{
    if (!(hit == HTCAPTION || (hit >= HTLEFT && hit <= HTBOTTOMRIGHT))) return 0;
    if (IsZoomed(h)) return 0;   /* maximised: Windows' own handling (drag restores it) */
    g_wm.drag = hit;
    GetCursorPos(&g_wm.drag_pt);
    GetWindowRect(h, &g_wm.drag_rc);
    SetCapture(h);
    wm_set_cursor(1);
    return 1;
}
static void wm_drag_move(HWND h)
{
    POINT p;
    RECT r = g_wm.drag_rc, c = { 0, 0, 320, 240 };
    int dx, dy, minw, minh, hit = g_wm.drag;
    GetCursorPos(&p);
    dx = p.x - g_wm.drag_pt.x; dy = p.y - g_wm.drag_pt.y;
    AdjustWindowRectEx(&c, GetWindowLongA(h, GWL_STYLE), FALSE, GetWindowLongA(h, GWL_EXSTYLE));
    minw = c.right - c.left; minh = c.bottom - c.top;
    if (hit == HTCAPTION) OffsetRect(&r, dx, dy);
    else {
        if (hit == HTLEFT || hit == HTTOPLEFT || hit == HTBOTTOMLEFT) r.left = min(r.left + dx, r.right - minw);
        if (hit == HTRIGHT || hit == HTTOPRIGHT || hit == HTBOTTOMRIGHT) r.right = max(r.right + dx, r.left + minw);
        if (hit == HTTOP || hit == HTTOPLEFT || hit == HTTOPRIGHT) r.top = min(r.top + dy, r.bottom - minh);
        if (hit == HTBOTTOM || hit == HTBOTTOMLEFT || hit == HTBOTTOMRIGHT) r.bottom = max(r.bottom + dy, r.top + minh);
    }
    SetWindowPos(h, NULL, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOZORDER | SWP_NOACTIVATE);
    {   /* the arrow for this edge while the mouse is ours */
        LPCSTR id = IDC_ARROW;
        if (hit == HTLEFT || hit == HTRIGHT) id = IDC_SIZEWE;
        else if (hit == HTTOP || hit == HTBOTTOM) id = IDC_SIZENS;
        else if (hit == HTTOPLEFT || hit == HTBOTTOMRIGHT) id = IDC_SIZENWSE;
        else if (hit == HTTOPRIGHT || hit == HTBOTTOMLEFT) id = IDC_SIZENESW;
        SetCursor(LoadCursorA(NULL, id));
    }
}
static void wm_drag_end(void)
{
    if (!g_wm.drag) return;
    g_wm.drag = 0;
    if (GetCapture() == GAME_HWND) ReleaseCapture();
    wm_track(); wm_save();
}

static LRESULT CALLBACK wm_proc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
    if (!g_wm.full) {   /* our own live drag (see wm_drag_begin) */
        if (m == WM_NCLBUTTONDOWN && wm_drag_begin(h, (int)wp)) return 0;
        if (g_wm.drag) {
            if (m == WM_MOUSEMOVE) { wm_drag_move(h); return 0; }
            if (m == WM_LBUTTONUP) { wm_drag_move(h); wm_drag_end(); return 0; }
            if (m == WM_CAPTURECHANGED) { wm_drag_end(); return 0; }
            if (m == WM_SETCURSOR) return DefWindowProcA(h, m, wp, lp);
        }
    }
    /* Windowed: the frame is Windows'. The game thinks it is in exclusive fullscreen (its
       DirectDraw flag 0x62fa5c) and then eats WM_NCPAINT (no title bar while focused, drawn
       the old way otherwise) and pins the window in WM_MOVING (it cannot be dragged). */
    if (!g_wm.full && ((m >= WM_NCCREATE && m <= WM_NCXBUTTONDBLCLK) || m == WM_MOVING || m == WM_SIZING ||
                       m == WM_ENTERSIZEMOVE || m == WM_WINDOWPOSCHANGING))
        return DefWindowProcA(h, m, wp, lp);
    switch (m) {
    case WM_COMMAND:
        /* the game's accelerators (AppAccel): 7 = its own fullscreen/window switch (Alt+Enter,
           through DirectDraw), 8 / 9 = next / previous display mode. Ours instead / none. */
        if (LOWORD(wp) == 7) { wm_toggle("Alt+Enter"); return 0; }
        if (LOWORD(wp) == 8 || LOWORD(wp) == 9) return 0;
        break;
    case WM_MOVE:
        /* the game keeps the client's screen position (0x617658) as the offset of its 2D
           picture (windowed DirectDraw): our picture is the whole client, so it stays 0 */
        *(volatile LONG *)0x00617658 = 0; *(volatile LONG *)0x0061765C = 0;
        return DefWindowProcA(h, m, wp, lp);
    case WM_SYSKEYDOWN:
        if (wp == VK_RETURN) { if (!(lp & 0x40000000)) wm_toggle("Alt+Enter key"); return 0; }   /* Alt+Enter */
        if (wp == VK_F4) break;                                                   /* Alt+F4 closes */
        return 0;                       /* no beeps / menu mode from other Alt combinations */
    case WM_SYSCHAR:
        return 0;
    case WM_KEYDOWN:
        if (wp == VK_F11) { if (!(lp & 0x40000000)) wm_toggle("F11"); return 0; }
        break;
    case WM_SYSCOMMAND:
        if ((wp & 0xFFF0) == SC_KEYMENU) return 0;   /* Alt alone: no system-menu mode (it stalls the game) */
        break;
    case WM_SIZE:
        if (wp == SIZE_MINIMIZED) { g_wm.minimized = 1; break; }                  /* the game: minimised */
        if (g_wm.minimized) { g_wm.minimized = 0; break; }                        /* the game: restored */
        return DefWindowProcA(h, m, wp, lp);   /* a resize: not the game's business (it would rebuild its device) */
    case WM_EXITSIZEMOVE:
        wm_track(); wm_save();
        break;
    case WM_GETMINMAXINFO: {
        MINMAXINFO *mm = (MINMAXINFO *)lp;
        mm->ptMinTrackSize.x = 320; mm->ptMinTrackSize.y = 240;
        return 0;
    }
    case WM_SETCURSOR:
        if (!g_wm.full) {   /* the game hides the cursor; show it on the frame so the window can be resized */
            int client = LOWORD(lp) == HTCLIENT;
            wm_set_cursor(!client);
            if (!client) return DefWindowProcA(h, m, wp, lp);
        }
        break;
    }
    return CallWindowProcA(g_wm.old, h, m, wp, lp);
}

/* Display > Mode: "Fullscreen", then window sizes that fit this monitor */
static void wm_build_res(void)
{
    static const int common[][2] = { { 640, 480 }, { 800, 600 }, { 1024, 576 }, { 1024, 768 }, { 1280, 720 }, { 1280, 960 },
                                     { 1366, 768 }, { 1600, 900 }, { 1600, 1200 }, { 1920, 1080 }, { 2560, 1440 }, { 3840, 2160 } };
    HWND wnd = GAME_HWND;
    MONITORINFOEXA mi;
    DEVMODEA dm;
    int i, j, n = 0, mw, mh;
    int ws[96][2];
    memset(&mi, 0, sizeof mi); mi.cbSize = sizeof mi;
    if (!wnd || !GetMonitorInfoA(MonitorFromWindow(wnd, MONITOR_DEFAULTTONEAREST), (MONITORINFO *)&mi)) return;
    mw = mi.rcMonitor.right - mi.rcMonitor.left; mh = mi.rcMonitor.bottom - mi.rcMonitor.top;
    memset(&dm, 0, sizeof dm); dm.dmSize = sizeof dm;
    for (i = 0; n < 80 && EnumDisplaySettingsA(mi.szDevice, i, &dm); i++) {
        ws[n][0] = dm.dmPelsWidth; ws[n][1] = dm.dmPelsHeight; n++;
    }
    for (i = 0; i < (int)(sizeof common / sizeof common[0]) && n < 96; i++) { ws[n][0] = common[i][0]; ws[n][1] = common[i][1]; n++; }
    g_wm.nres = 1; g_wm.res_w[0] = g_wm.res_h[0] = 0;   /* 0 = Fullscreen */
    for (i = 0; i < n; i++) {
        int w = ws[i][0], h = ws[i][1], k, dup = 0;
        if (w < 640 || h < 480 || w > mw || h > mh || (w == mw && h == mh)) continue;   /* a window smaller than the screen */
        for (k = 1; k < g_wm.nres; k++) if (g_wm.res_w[k] == w && g_wm.res_h[k] == h) dup = 1;
        if (dup || g_wm.nres >= WM_MAXRES) continue;
        /* keep sorted by width, then height */
        for (k = g_wm.nres; k > 1 && (g_wm.res_w[k - 1] > w || (g_wm.res_w[k - 1] == w && g_wm.res_h[k - 1] > h)); k--) {
            g_wm.res_w[k] = g_wm.res_w[k - 1]; g_wm.res_h[k] = g_wm.res_h[k - 1];
        }
        g_wm.res_w[k] = w; g_wm.res_h[k] = h; g_wm.nres++;
    }
    {
        char line[600]; int len = 0;
        for (j = 1; j < g_wm.nres && len < 560; j++) len += snprintf(line + len, sizeof line - len, " %dx%d", g_wm.res_w[j], g_wm.res_h[j]);
        line[len] = 0;
        log_msg("window: %d sizes for %dx%d:%s", g_wm.nres - 1, mw, mh, line);
    }
}

typedef void (__cdecl *PFN_VOIDV)(void);
static PFN_VOIDV g_dispmenu_orig;
static void __cdecl dispmenu_hook(void)
{
    volatile int *in = (volatile int *)0x00505930, *row = (volatile int *)0x005072DC;
    if (g_wm.ready && *row == 1 && (*in == 0x40 || *in == 0x80)) {   /* Mode row, left / right */
        int i, cur = -1, step = *in == 0x80 ? 1 : -1;
        if (!g_wm.nres) wm_build_res();
        if (g_wm.full) cur = 0;
        else for (i = 1; i < g_wm.nres; i++) if (g_wm.res_w[i] == g_wm.cw && g_wm.res_h[i] == g_wm.ch) cur = i;
        if (cur < 0) {   /* a size of the user's own: the next listed size up or down */
            for (cur = 1; cur < g_wm.nres && g_wm.res_w[cur] * g_wm.res_h[cur] < g_wm.cw * g_wm.ch; cur++) ;
            if (step > 0) cur--;
        }
        cur = (cur + step + g_wm.nres) % g_wm.nres;
        if (cur == 0) g_wm.full = 1;
        else { g_wm.full = 0; g_wm.cw = g_wm.res_w[cur]; g_wm.ch = g_wm.res_h[cur]; g_wm.x = INT_MIN; }
        wm_apply();
        wm_save();
        *in = 0;   /* handled: the game's own resolution choice stays as it is */
        ((void (__cdecl *)(int, int, int, int))0x004130D0)(0, *(volatile int *)0x005076E4, 3000, 0x7F);   /* the menu click */
    }
    if (g_wm.ready) wm_label();
    g_dispmenu_orig();
}

/* from fit_window (every game mode change): set up once, then keep the window as it is */
static void wm_on_mode(int w, int h)
{
    HWND wnd = GAME_HWND;
    (void)w; (void)h;
    if (!wnd) return;
    if (!g_wm.ready) {
        char path[MAX_PATH], v[8];
        snprintf(path, sizeof path, "%smmcda.ini", g_home);
        g_wm.full = GetPrivateProfileIntA("display", "fullscreen", 1, path) != 0;
        if (GetEnvironmentVariableA("MMCDA_WINDOWED", v, sizeof v)) g_wm.full = 0;
        g_wm.cw = GetPrivateProfileIntA("display", "window_w", 1280, path);
        g_wm.ch = GetPrivateProfileIntA("display", "window_h", 720, path);
        if (g_wm.cw < 320 || g_wm.ch < 240) { g_wm.cw = 1280; g_wm.ch = 720; }
        g_wm.x = GetPrivateProfileIntA("display", "window_x", INT_MIN, path);
        g_wm.y = GetPrivateProfileIntA("display", "window_y", INT_MIN, path);
        g_wm.old = (WNDPROC)SetWindowLongA(wnd, GWL_WNDPROC, (LONG)wm_proc);
        g_wm.ready = 1;
        log_msg("window: Alt+Enter / F11 switch fullscreen and windowed");
    }
    if (!g_wm.full && IsZoomed(wnd)) return;   /* maximised window: leave it */
    wm_apply();
}

/* keyboard poll (game thread, after the game read the keys): Enter pressed with Alt belongs
   to Alt+Enter, F11 to the window toggle; neither reaches the game */
static void wm_filter_keys(BYTE *k)
{
    if (!g_wm.ready) return;
    if ((k[0x38] | k[0xB8]) & 0x80) { k[0x1C] = 0; k[0x9C] = 0; }
    k[0x57] = 0;
}

static int wm_windowed(void) { return g_render_vulkan && g_wm.ready && !g_wm.full; }

/* the race picture fills the window (vkpresent.h) */
static int wm_fill(void)
{
    return g_wm.ready && g_race_active && !RACE_INTRO && !g_xr.wanted;
}

static void install_winmode(void)
{
    static const BYTE pro[9] = { 0x55, 0x8B, 0xEC, 0x51, 0xA1, 0xD8, 0x50, 0x50, 0x00 };
    int i;
    if (!g_render_vulkan) return;
    if (memcmp((BYTE *)0x0040E940, pro, 9) == 0 &&
        (g_dispmenu_orig = (PFN_VOIDV)make_trampoline(pro, 9, (BYTE *)0x0040E949)) &&
        patch_jmp((BYTE *)0x0040E940, pro, 9, dispmenu_hook)) {
        /* the Mode row shows one of four strings (0x452a80): all four point at our label */
        for (i = 0; i < 4; i++) ((char **)0x00452A80)[i] = g_wm.label;
        lstrcpynA(g_wm.label, "Fullscreen", sizeof g_wm.label);
        log_msg("window: Display > Mode lists window sizes");
    } else log_msg("window: Display menu site mismatch, Mode row left as it is");
}
