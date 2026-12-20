/*
 * netui.h - the Online screen (the players page's "Connect", in place of the DirectPlay window), and what is
 * written over the menus and the race while online. Included after net.h; uses pad.h's drawing.
 */
enum { NR_NAME, NR_HOST, NR_ROUTER, NR_ADDR, NR_GAMES, NR_COUNT = NR_GAMES + 5 };   /* the last row is Back */
static struct {
    int sel, editing, started, result;               /* result: 0 open, 1 connected, 2 back */
    struct uiin prev;
    DWORD closing;
    char text[64];
    HHOOK hook;
    BYTE *bg; int bg_pitch, bg_h;
} g_nu;

static void net_save(void)
{
    char path[MAX_PATH], v[16];
    snprintf(path, sizeof path, "%smmcda.ini", g_home);
    snprintf(v, sizeof v, "%d", g_net.port);
    WritePrivateProfileStringA("online", "name", g_net_name, path);
    WritePrivateProfileStringA("online", "port", v, path);
    WritePrivateProfileStringA("online", "address", g_net_addr, path);
    WritePrivateProfileStringA("online", "router", g_net_router ? "1" : "0", path);
}

/* typed letters, while a line is being edited */
static void nu_char(int c)
{
    int max_ = g_nu.sel == NR_NAME ? 15 : 60, n = (int)strlen(g_nu.text);
    if (!g_nu.editing) return;
    if (c == 8) { if (n) g_nu.text[n - 1] = 0; return; }
    if (c == 22 && OpenClipboard(NULL)) {            /* Ctrl+V */
        HANDLE h = GetClipboardData(CF_TEXT);
        const char *s = h ? (const char *)GlobalLock(h) : NULL;
        for (; s && *s > 32 && n < max_; s++) g_nu.text[n++] = *s;
        g_nu.text[n] = 0;
        if (s) GlobalUnlock(h);
        CloseClipboard();
        return;
    }
    if (c < 32 || c > 126 || n >= max_ || (c == ' ' && g_nu.sel != NR_NAME)) return;
    g_nu.text[n] = (char)c; g_nu.text[n + 1] = 0;
}
static LRESULT CALLBACK nu_getmsg(int code, WPARAM wp, LPARAM lp)
{
    MSG *m = (MSG *)lp;
    if (code == HC_ACTION && wp == PM_REMOVE && m->message == WM_CHAR) nu_char((int)m->wParam);
    return CallNextHookEx(NULL, code, wp, lp);
}

static int nu_game(int row)                          /* found game on this row, or -1 */
{
    int i, k = row - NR_GAMES;
    for (i = 0; i < 8; i++) if (g_net_found[i].t && k-- == 0) return i;
    return -1;
}
static int nu_games(void) { int i, n = 0; for (i = 0; i < 8; i++) n += g_net_found[i].t != 0; return min(n, NR_COUNT - 1 - NR_GAMES); }
static int nu_shown(int r) { return r < NR_GAMES || r == NR_COUNT - 1 || r - NR_GAMES < nu_games(); }

static void nu_join(const char *addr)
{
    if (!addr[0]) { strcpy(g_net.error, "Type the host's address first"); return; }
    net_join(addr);
}

static void nu_input(void)
{
    static const char set_addr[] = "0123456789.:abcdefghijklmnopqrstuvwxyz-", set_name[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz 0123456789-";
    struct uiin in, was = g_nu.prev;
    int up, down, left, right, ok, back, d;
    ui_read(&in);
    g_nu.prev = in;
    up = in.up && !was.up; down = in.down && !was.down; left = in.left && !was.left; right = in.right && !was.right;
    ok = in.ok && !was.ok; back = in.back && !was.back;
    if (g_net.mode == NET_CLIENT) { g_nu.result = 1; return; }
    if (g_net.mode == NET_JOINING) {
        if (back) { EnterCriticalSection(&g_net.cs); g_net.mode = NET_BROWSE; g_net.p[0].used = 0; LeaveCriticalSection(&g_net.cs); }
        return;
    }
    if (g_nu.editing) {                              /* keyboard, or letter by letter with a controller */
        const char *set = g_nu.sel == NR_NAME ? set_name : set_addr, *at;
        int n = (int)strlen(g_nu.text), m = (int)strlen(set);
        if (up || down) {
            if (!n) { g_nu.text[0] = set[0]; g_nu.text[1] = 0; }
            else { at = strchr(set, g_nu.text[n - 1]); d = at ? (int)(at - set) : 0; g_nu.text[n - 1] = set[(d + (up ? 1 : m - 1)) % m]; }
        }
        if (right && n < (g_nu.sel == NR_NAME ? 15 : 60)) { g_nu.text[n] = set[0]; g_nu.text[n + 1] = 0; }
        if (left && n) g_nu.text[n - 1] = 0;
        if (back) g_nu.editing = 0;
        if (ok) {
            g_nu.editing = 0;
            if (g_nu.sel == NR_NAME) net_clean_name(g_net_name, g_nu.text, sizeof g_net_name);
            else { strcpy(g_net_addr, g_nu.text); if (g_net_addr[0]) nu_join(g_net_addr); }
            net_save();
        }
        return;
    }
    if (up) do g_nu.sel = (g_nu.sel + NR_COUNT - 1) % NR_COUNT; while (!nu_shown(g_nu.sel));
    if (down) do g_nu.sel = (g_nu.sel + 1) % NR_COUNT; while (!nu_shown(g_nu.sel));
    if (!nu_shown(g_nu.sel)) g_nu.sel = NR_COUNT - 1;
    if (g_nu.sel == NR_ROUTER && (left || right || ok)) { g_net_router = !g_net_router; net_save(); }
    else if (ok) {
        g_net.error[0] = 0;
        if (g_nu.sel == NR_NAME || g_nu.sel == NR_ADDR) { strcpy(g_nu.text, g_nu.sel == NR_NAME ? g_net_name : g_net_addr); g_nu.editing = 1; }
        else if (g_nu.sel == NR_HOST) {
            if (net_open(NET_HOST)) g_nu.result = 1;
            else { net_open(NET_BROWSE); snprintf(g_net.error, sizeof g_net.error, "Port %d is in use", g_net.port); }
        } else if (g_nu.sel == NR_COUNT - 1) g_nu.result = 2;
        else {
            char a[64];
            int g;
            EnterCriticalSection(&g_net.cs);
            if ((g = nu_game(g_nu.sel)) >= 0) snprintf(a, sizeof a, "%s:%d", inet_ntoa(g_net_found[g].a.sin_addr), ntohs(g_net_found[g].a.sin_port));
            LeaveCriticalSection(&g_net.cs);
            if (g >= 0) nu_join(a);
        }
    }
    if (back) g_nu.result = 2;
}

static int ui_lock(void *bb, struct lockinfo *lk)
{
    BYTE desc[0x6C];
    memset(desc, 0, sizeof desc); *(DWORD *)desc = sizeof desc;
    if (!bb || !g_font_ready || ((HRESULT (WINAPI *)(void *, RECT *, void *, DWORD, HANDLE))(*(void ***)bb)[25])(bb, NULL, desc, 1, NULL) != 0) return 0;
    lk->bits = *(BYTE **)(desc + 0x24); lk->pitch = *(int *)(desc + 0x10);
    lk->h = *(int *)(desc + 0x08); lk->w = *(int *)(desc + 0x0C); lk->bpp = *(int *)(desc + 0x54);
    g_ui_k = lk->h / 240.0f;
    return 1;
}
static void ui_unlock(void *bb) { ((HRESULT (WINAPI *)(void *, void *))(*(void ***)bb)[32])(bb, NULL); }
static void ui_centre(struct lockinfo *lk, float cx, float y, const char *s) { ui_text(lk, cx - ui_text_w(s, 1) / 2.0f, y, s, 1); }

/* centred in the menu's photograph, over as many lines as it takes; y is the last line's */
static void ui_wrapped(struct lockinfo *lk, float cx, float y, float width, char *s)
{
    char *line[6];
    int n = 0;
    while (*s && n < 6) {
        char *e = s, *cut = NULL;
        for (;; e++) {
            char c = *e;
            if (c && c != ' ') continue;
            *e = 0;
            if (cut && ui_text_w(s, 1) > width) { *e = c; break; }
            cut = e; *e = c;
            if (!c) break;
        }
        line[n++] = s;
        s = *cut ? cut + 1 : cut;
        *cut = 0;
    }
    while (n--) { ui_centre(lk, cx, y, line[n]); y -= 14; }
}

static const char *net_type_name(int t)
{
    static const char *const n[6] = { "Practice", "Single Race", "Beat Clock", "League", "Knockout", "Team Play" };
    return t >= 0 && t < 6 ? n[t] : "?";
}

static void nu_draw(struct lockinfo *lk)
{
    int r, i, bpp8 = lk->bpp / 8, games = nu_games();
    float y = 62;
    char v[96];
    if (g_page_bg.px && g_page_bg.w == 320 && lk->w == 320) {
        for (i = 0; i < lk->h && i < g_page_bg.h; i++)
            for (r = 0; r < 320; r++) put_px(lk, r, i, conv_px(g_page_bg.px[i * 320 + r] & 0xFFFFFF, 32, lk->bpp));
        if (g_page_logo.px) sprite_draw(lk, &g_page_logo, 95, -2);
    } else if (g_nu.bg) {
        for (i = 0; i < lk->h; i++) memcpy(lk->bits + i * lk->pitch, g_nu.bg + (size_t)i * lk->pitch, (size_t)lk->w * bpp8);
        darken(lk, 0, (int)(58 * g_ui_k), lk->w, lk->h);
    }
    for (r = 0; r < NR_COUNT; r++) {
        const char *label = "", *val = "";
        if (!nu_shown(r)) continue;
        if (r == NR_COUNT - 1) { y = 62 + 8 * 16; label = "Back"; }
        if (r == g_nu.sel) ui_ball(lk, 14, y + 7, 4);
        if (r == NR_NAME) { label = "Your name"; val = g_net_name; }
        else if (r == NR_HOST) label = "Host a game";
        else if (r == NR_ROUTER) { label = "Open router port"; val = g_net_router ? "Yes" : "No"; }
        else if (r == NR_ADDR) { label = "Join address"; val = g_net_addr[0] ? g_net_addr : "-"; }
        else if (r < NR_COUNT - 1) {
            int g = nu_game(r);
            if (g < 0) continue;
            label = g_net_found[g].i.name;
            snprintf(v, sizeof v, "%s %d/4", strcmp(g_net_found[g].i.ver, MM_VERSION) ? "Other version" : !g_net_found[g].i.open ? "Racing" : net_type_name(g_net_found[g].i.type), g_net_found[g].i.humans);
            val = v;
        }
        if (g_nu.editing && r == g_nu.sel) {
            size_t n = strlen(g_nu.text);
            snprintf(v, sizeof v, "%s%s", n > 22 ? g_nu.text + n - 22 : g_nu.text, GetTickCount() / 400 & 1 ? "-" : " ");
            val = v;
        }
        ui_text(lk, 24, y, label, 1);
        if (*val) ui_text(lk, 300.0f - ui_text_w(val, 1), y, val, 1);
        y += 16;
        if (r == NR_ADDR && !games) { ui_text(lk, 24, y, g_net.mode == NET_JOINING ? "" : "Looking for games nearby...", 1); }
    }
    if (g_net.mode == NET_JOINING) ui_centre(lk, 160, 62 + 7 * 16 - 4, "Connecting...");
    else if (g_net.error[0]) ui_centre(lk, 160, 62 + 7 * 16 - 4, g_net.error);
    ui_centre(lk, 160, 208, "Online Play");
}

/* page 0x13 (0x40CC30): opened the DirectPlay window */
static void __cdecl net_page(void)
{
    int step = G_I32(0x005050D8);
    if (step == 0) {
        G_I32(0x00452718) = 0x37;
        ((void (__cdecl *)(int, int *, int, int, int))0x00411A50)(0, (int *)0x00452718, 1, 0, 0);
    } else if (step == 2) {
        sprite_copy(&g_page_bg, 1);
        if (g_page_bg.w != 320 || g_page_bg.h < 240) { free(g_page_bg.px); g_page_bg.px = NULL; }
        sprite_copy(&g_page_logo, LOADED_SPRITE[225]);
        free(g_nu.bg);
        memset(&g_nu, 0, sizeof g_nu);
        memset(&g_nu.prev, 1, sizeof g_nu.prev);     /* wait for the opening press to end */
        g_nu.sel = NR_HOST;
        if (net_open(NET_BROWSE)) {
            g_nu.hook = SetWindowsHookExA(WH_GETMESSAGE, nu_getmsg, NULL, GetCurrentThreadId());
            g_net_ui_open = 1;
        } else { net_notice("No network"); g_nu.result = 2; }
    }
    if (step < 3) G_I32(0x005050D8) = step + 1;
    if (step >= 3 && g_nu.result && !g_nu.closing) g_nu.closing = GetTickCount() | 1;
    if (g_nu.closing) ui_read(&g_nu.prev);
    /* the menu must not get the same press: wait until it is let go */
    if (g_nu.closing && ((!g_nu.prev.ok && !g_nu.prev.back) || GetTickCount() - g_nu.closing > 2000) && GetTickCount() - g_nu.closing > 100) {
        int host = g_net.mode == NET_HOST;
        g_net_ui_open = 0;
        if (g_nu.hook) UnhookWindowsHookEx(g_nu.hook);
        g_nu.hook = NULL;
        if (g_nu.result == 1) net_enter(host); else net_close();
        N_TYPE = ((int (__cdecl *)(int))0x00411870)(N_TYPE);
        N_PAGE = 2;
    }
    ((void (__cdecl *)(int, int))0x00411B30)(0, 0x3F800000);
    ((PFN_NV)0x00410C80)();
    ((void (__cdecl *)(int))0x00410CB0)(1);
    G_I32(0x00505038) = 0x004523C8;
    ((void (__cdecl *)(int, int))0x00411620)(0x00450F90, 0);
}

/* one line of where we are, for the menus */
static void net_status(char *s, int n)
{
    int i, k = 0;
    s[0] = 0;
    if (g_net_note_t && net_ms() - g_net_note_t < 5000) { snprintf(s, n, "%s", g_net_note); return; }
    if (!N_ONLINE) return;
    if (g_net.mode == NET_CLIENT) { snprintf(s, n, "Connected  %.0f ms", g_net.p[0].rtt); return; }
    if (g_net.mode != NET_HOST) return;
    for (i = 0; i < NET_PEERS; i++) k += g_net.p[i].used && !g_net.p[i].gone;
    if (!k && g_net_wan[0] && ((DWORD)net_ms() / 4000 & 1)) { snprintf(s, n, "%s", g_net_wan); return; }
    if (!k) {
        char host[128] = "";
        static char own[32];
        static double t;
        if (!t || net_ms() - t > 5000) {             /* this machine's address towards the network */
            SOCKET q = socket(AF_INET, SOCK_DGRAM, 0);
            struct sockaddr_in a; int al = sizeof a;
            memset(&a, 0, sizeof a); a.sin_family = AF_INET; a.sin_port = htons(53); a.sin_addr.s_addr = inet_addr("192.0.2.1");
            if (q != INVALID_SOCKET) { if (!connect(q, (struct sockaddr *)&a, sizeof a)) { getsockname(q, (struct sockaddr *)&a, &al); snprintf(own, sizeof own, "%s", inet_ntoa(a.sin_addr)); } closesocket(q); }
            t = net_ms();
        }
        if (g_net.bound != NET_PORT) snprintf(host, sizeof host, ":%d", g_net.bound);
        snprintf(s, n, "Waiting for players at %s%s", own[0] ? own : "?", host);
        return;
    }
    snprintf(s, n, "Hosting  %d connected", k);
}

/* from the present hook, over every front-end picture */
static void net_ui_frame(void)
{
    void *bb = *(void **)0x004891E4;
    struct lockinfo lk;
    char s[96];
    int h;
    if (g_net_ui_open) {
        if (!g_nu.result) nu_input();
        if (!ui_lock(bb, &lk)) return;
        if (!g_nu.bg || g_nu.bg_pitch != lk.pitch || g_nu.bg_h != lk.h) {
            free(g_nu.bg);
            g_nu.bg = (BYTE *)malloc((size_t)lk.pitch * lk.h); g_nu.bg_pitch = lk.pitch; g_nu.bg_h = lk.h;
            if (g_nu.bg) for (h = 0; h < lk.h; h++) memcpy(g_nu.bg + (size_t)h * lk.pitch, lk.bits + h * lk.pitch, (size_t)lk.w * lk.bpp / 8);
        }
        nu_draw(&lk);
        ui_unlock(bb);
        return;
    }
    if (!N_MENU || N_PAGE != 2 || g_pad_setup_open) return;
    net_status(s, sizeof s);
    if (!s[0] || !ui_lock(bb, &lk)) return;
    ui_wrapped(&lk, 160, 166, 150, s);
    ui_unlock(bb);
}

/* from the HUD hook, over the race */
static void net_race_overlay(void *bb)
{
    struct lockinfo lk;
    const char *s = NULL;
    double now = net_ms();
    if (!g_net.racing && !g_net_note_t) return;
    if (g_net.wait_t0 && now - g_net.wait_t0 > 400) s = "Waiting for the other players...";
    else if (g_net_note_t && now - g_net_note_t < 5000) s = g_net_note;
    else if (g_net.racing && N_PAUSE && g_net.mode == NET_CLIENT && !g_net.alone) s = "Hold Esc to leave the others";
    if (!s || !ui_lock(bb, &lk)) return;
    ui_centre(&lk, lk.w / g_ui_k / 2, 40, s);
    ui_unlock(bb);
}

/* tests: straight into a game from the main menu */
static void net_test_start(void)
{
    static int state;
    char v[80];
    if (state == 3 || N_PAGE != 2 || !N_MENU) return;
    if (state == 0) {
        if (!GetEnvironmentVariableA("MMCDA_NETTEST", v, sizeof v)) { state = 3; return; }
        if (!strncmp(v, "host", 4)) { if (net_open(NET_HOST)) net_enter(1); state = 3; }
        else if (!strncmp(v, "join:", 5)) { net_open(NET_BROWSE); net_join(v + 5); state = 1; }
        else state = 3;
        return;
    }
    if (g_net.mode == NET_CLIENT) { net_enter(0); state = 3; }
    else if (g_net.mode == NET_BROWSE) { log_msg("net: test join: %s", g_net.error); net_join(g_net.target); }
}

static void install_net(void)
{
    static const BYTE e55[3] = { 0x55, 0x8B, 0xEC }, close_[5] = { 0xA1, 0xC4, 0xAE, 0x54, 0x00 }, page[5] = { 0xA1, 0xD8, 0x50, 0x50, 0x00 };
    static const BYTE step[6] = { 0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x20 };
    char path[MAX_PATH], v[64];
    snprintf(path, sizeof path, "%smmcda.ini", g_home);
    GetPrivateProfileStringA("online", "name", "Player", v, sizeof v, path); net_clean_name(g_net_name, v, sizeof g_net_name);
    GetPrivateProfileStringA("online", "address", "", g_net_addr, sizeof g_net_addr, path);
    g_net.port = GetPrivateProfileIntA("online", "port", NET_PORT, path);
    if (g_net.port < 1024 || g_net.port > 65000) g_net.port = NET_PORT;
    g_net_router = GetPrivateProfileIntA("online", "router", 0, path) != 0;
    if (GetEnvironmentVariableA("MMCDA_NETLAG", v, sizeof v)) sscanf(v, "%d,%d,%d", &g_lag_ms, &g_lag_jit, &g_lag_loss);
    if (memcmp((void *)0x00429230, e55, 3) || memcmp((void *)0x00429280, e55, 3) || memcmp((void *)0x004294A0, e55, 3) ||
        memcmp((void *)0x00428E10, e55, 3) || memcmp((void *)0x00428F70, close_, 5) || memcmp((void *)0x0040CC30, page, 5) ||
        memcmp((void *)0x004126A0, step, 6)) { log_msg("net: the code does not match, online play left as it was"); return; }
    g_netstep_orig = (PFN_NV)make_trampoline(step, 6, (BYTE *)0x004126A6);
    if (!g_netstep_orig) return;
    patch_jmp((BYTE *)0x00429230, e55, 3, net_send);
    patch_jmp((BYTE *)0x00429280, e55, 3, net_recv);
    patch_jmp((BYTE *)0x004294A0, e55, 3, net_yes);
    patch_jmp((BYTE *)0x00428E10, e55, 3, net_no);
    patch_jmp((BYTE *)0x00428F70, close_, 5, net_game_close);
    patch_jmp((BYTE *)0x0040CC30, page, 5, net_page);
    patch_jmp((BYTE *)0x004126A0, step, 6, net_step);
    log_msg("net: our own network code in place of DirectPlay");
}
