/*
 * rules.h - race rules that must not depend on how the race is drawn.
 *
 * Knockout and Team Play knock a car out when it leaves the picture (within 16 of the edge of a
 * 320x240 screen), and their shared camera pulls back when a car nears it. The game got each car's
 * place on the screen from Direct3D (0x4035B3: viewport->Transform), so the window's shape, the zoom,
 * the camera mode and the renderer all had a say in who went out, and two machines racing each other
 * would come apart. Here it is worked out from the game's own whole-number camera, always as the
 * original's 4:3 picture.
 */
typedef HRESULT (WINAPI *PFN_VPTRANSFORM)(void *, float *, const float *);

/* place of a point (game's scene units, from the race origin) on the original 320x240 picture */
static int rules_screen(const float *p, int *sx, int *sy)
{
    int cx = G_I32(0x00630B04) / 8 - G_I32(0x0044D3B8), cz = G_I32(0x00630B14) / 8 - G_I32(0x0044D3C0);   /* the camera */
    double dx = p[0] - cx, dy = p[1] - (56.0 - G_I32(0x00630B0C) / 8), dz = p[2] - cz;
    double fx = G_I32(0x00630B00) - G_I32(0x00630B04), fy = G_I32(0x00630B0C), fz = G_I32(0x00630B10) - G_I32(0x00630B14);
    double fl = sqrt(fx * fx + fy * fy + fz * fz), rl = sqrt(fx * fx + fz * fz), x, y, z;
    if (fl < 1 || rl < 1) return 0;
    fx /= fl; fy /= fl; fz /= fl; rl /= fl;
    x = (dx * fz - dz * fx) / rl;                                   /* right = up x forward */
    z = dx * fx + dy * fy + dz * fz;
    y = (dy - z * fy) / rl;                                         /* up, square to the view */
    if (z < 1) { *sx = *sy = -999; return 1; }                      /* behind the camera: out */
    *sx = (int)max(-999.0, min(1999.0, 160.0 + x / z / 0.52 * 160.0));
    *sy = (int)max(-999.0, min(1999.0, 120.0 - y / z / 0.52 * 160.0));   /* square pixels */
    return 1;
}

static HRESULT WINAPI rules_transform(void *vp, float *out, const float *in)
{
    static int logit = -1;
    int x, y, w = *(short *)0x0062FA48, h = *(short *)0x0062FB08;
    if (!rules_screen(in, &x, &y)) return ((PFN_VPTRANSFORM)(*(void ***)vp)[20])(vp, out, in);
    if (logit < 0) logit = GetEnvironmentVariableA("MMCDA_SCREENLOG", NULL, 0) != 0;
    if (logit) {
        float o[4];
        ((PFN_VPTRANSFORM)(*(void ***)vp)[20])(vp, o, in);
        log_msg("screen: drawn %.2f %.2f rules %d %d", o[0] / o[3] * 320 / w, o[1] / o[3] * 240 / h, x, y);
    }
    /* the game divides by out[3], scales to 320x240 and cuts off: aim at the middle of the pixel */
    out[0] = (x + (x < 0 ? -0.5f : 0.5f)) * w / 320.0f;
    out[1] = (y + (y < 0 ? -0.5f : 0.5f)) * h / 240.0f;
    out[2] = 0; out[3] = 1;
    return 0;
}

/* Those two modes make sense only with the camera everybody shares: the extra cameras (F7 / Select,
   F8) are off in them, and the zoom can't go closer than the original's, which would hide cars that
   are still in. The player's own choices come back afterwards. */
static int shared_camera(void) { return g_race_active && (G_I32(0x00634C20) == 1 || G_I32(0x00634C20) == 3); }
static volatile int g_view;   /* cams.h */
static void rules_tick(void)
{
    static int view = -1;
    static float height;
    if (shared_camera()) {
        float h = 56.0f * max(g_zoom, 1.0f);
        if (view < 0) { view = g_view; log_msg("rules: shared camera for this race"); }
        g_view = 0;
        if (g_overview) { g_overview = 0; g_cam_mode = 0; }
        if (CAM_HEIGHT != h) CAM_HEIGHT = height = h;
    } else if (view >= 0) {
        g_view = view; view = -1;
        if (CAM_HEIGHT == height) CAM_HEIGHT = 56.0f * g_zoom;
    }
}

/* ---- league play-off ----
 * At the end of a season the cars level with the first (title, promotion) or with the last (relegation, bottom) race
 * one lap for it. Only the one at the top worked: for the bottom 0x40BC00 compared with a wrong number, 0x409110
 * let the wrong cars start, and 0x40BF20 did nothing with the result. The winner at the top gets a point; here the
 * loser at the bottom loses one. The kind is 8 (top) or 16 (bottom) and the number of cars, plus 16 for some pages. */
#define PO_KIND    G_I32(0x0043F3BC)
#define PO_PAGE    G_I32(0x005072D4)                           /* the page after the season: 13 champion, 14 bottom, 15 promoted, 16 relegated */
#define PO_ORDER   ((volatile int *)0x00507260)                /* the four by points */
#define PO_POINTS  ((volatile int *)0x0043F2CC)
#define PO_PLAYERS G_I32(0x0043F214)
static void __cdecl playoff_hook(void)
{
    int top = PO_PAGE == 13 || PO_PAGE == 15, one = PO_ORDER[top ? 0 : 3], i, same = 0, player = one < PO_PLAYERS;
    PO_KIND = 0;
    for (i = 0; i < 4; i++) {
        int c = PO_ORDER[i];
        if (c == one || PO_POINTS[c] != PO_POINTS[one]) continue;
        same++; if (c < PO_PLAYERS) player = 1;
    }
    if (!same || !player) return;
    PO_KIND = same + (PO_PAGE == 13 ? 9 : PO_PAGE == 15 ? 25 : PO_PAGE == 14 ? 33 : 17);
    log_msg("rules: play-off at the %s, %d cars", top ? "top" : "bottom", same + 1);
}

typedef void (__cdecl *PFN_RESULTS)(void);
static PFN_RESULTS g_results_orig;
static const volatile int *g_po_finish, *g_po_in;              /* who came in where; who of the four raced */
static void __cdecl results_hook(void)
{
    if (G_I32(0x005050D8) == 0 && PO_KIND && !(PO_KIND & 8)) {
        int i, k = 0, last = g_po_finish[(PO_KIND & 7) - 1];
        for (i = 0; i < 4; i++) if (g_po_in[i] && k++ == last) { PO_POINTS[i]--; log_msg("rules: number %d lost the play-off", i); }
    }
    g_results_orig();
}

/* ---- who is in which division ----
 * 0x40B3C0 moves characters between the divisions after a season. In two places it uses a car's number for a
 * character, in one it leaves a character in two divisions at once, so in a league of three divisions the lists go wrong:
 * with four rivals found the last takes the place of the player's own character, with none the search runs off
 * the end. Afterwards every list is put right: the three rivals, and four in each other division. */
static void divisions_repair(signed char *division, int *cup, int *race, int player, int divisions, int now, int winner)
{
    int i, j, k, d, c, count[4] = { 0 }, todo[12], n = 0;
    for (i = 1; i < 4; i++) {                                  /* three rivals, none twice and not the player */
        for (c = cup[i], k = 0; k < 13; k++) {
            int bad = c < 0 || c > 11 || c == player;
            for (j = 1; j < 4; j++) if (j != i && (j < i || k) && cup[j] == c) bad = 1;
            if (k && k < 13 && !bad && division[c] != now && k <= 12) {      /* one from this division if there is one */
                int other = 0, e;
                for (e = c + 1; e < 12; e++) if (division[e] == now && e != player && e != cup[1] && e != cup[2] && e != cup[3]) other = 1;
                bad = other;
            }
            if (!bad) break;
            c = k;
        }
        cup[i] = race[i] = c;
    }
    for (k = 0; k < 13; k++) {                                 /* the winner who should have gone up is looked at last */
        c = k < 12 ? k : winner;
        if (c < 0 || c > 11 || k < 12 && c == winner) continue;
        if (c == player) { division[c] = 0; continue; }
        if (c == cup[1] || c == cup[2] || c == cup[3]) { division[c] = (signed char)now; continue; }
        d = division[c];
        if (d >= 1 && d <= divisions && d != now && count[d] < 4) count[d]++; else todo[n++] = c;
    }
    for (i = 0; i < n; i++)
        for (d = 1; d <= divisions; d++) if (d != now && count[d] < 4) { count[d]++; division[todo[i]] = (signed char)d; break; }
}

static PFN_RESULTS g_divisions_orig;
static void __cdecl divisions_hook(void)
{
    int *cup = (int *)0x0043F26C, *race = (int *)0x0043F22C;   /* the league's four characters, and this race's */
    int divisions = G_I32(0x0043F370), round = G_I32(0x0043F37C), player = cup[0], winner = -1, now;
    ((int (__cdecl *)(int))0x00410480)(3);                     /* sort by points */
    if (divisions == 3 && round == 0 && G_I32(0x00507320) == 2) winner = cup[PO_ORDER[0] & 3];
    g_divisions_orig();
    if (PO_PLAYERS != 1 || player < 0 || player > 11 || (divisions != 2 && divisions != 3)) return;
    now = divisions - round / (divisions == 2 ? 4 : 6);
    if (now < 1) return;
    cup[0] = race[0] = player;
    divisions_repair((signed char *)0x0043F3F0, cup, race, player, divisions, now, winner);
}

static void install_divisions(void)
{
    static const BYTE e[5] = { 0x53, 0x56, 0x57, 0x6A, 0x03 };
    if (memcmp((void *)0x0040B3C0, e, sizeof e)) { log_msg("rules: divisions do not match, left alone"); return; }
    if ((g_divisions_orig = (PFN_RESULTS)make_trampoline(e, sizeof e, (BYTE *)0x0040B3C0 + sizeof e)) != NULL)
        patch_jmp((BYTE *)0x0040B3C0, e, sizeof e, divisions_hook);
}

/* After a time trial (0x40C650) the old record's time and picture stood beside the name of who holds the lap record */
static PFN_RESULTS g_clockpage_orig;
static void __cdecl clockpage_hook(void)
{
    if (G_I32(0x005050D8) == 0)
        memcpy((void *)0x00505061, (BYTE *)0x00463A30 + (G_I32(0x00634C44) * 4 + G_I32(0x0043F3A8)) * 13 + 1, 9);
    g_clockpage_orig();
}

static void install_playoff(void)
{
    static const BYTE look[6] = { 0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x08 }, page[5] = { 0xA1, 0xD8, 0x50, 0x50, 0x00 };
    BYTE *skip = (BYTE *)0x00409568, *count = (BYTE *)0x00409577;
    DWORD old;
    if (memcmp((void *)0x0040BC00, look, 6) || memcmp((void *)0x0040BF20, page, 5) || skip[0] != 0x7D || skip[1] != 0x2F ||
        count[0] != 0x2B || count[1] != 0xF7) { log_msg("rules: play-off does not match, left alone"); return; }
    g_po_finish = *(const volatile int **)0x0040BF56;          /* as the game reads them now: sixcars.h moves one */
    g_po_in = *(const volatile int **)0x0040BF60;
    if (!(g_results_orig = (PFN_RESULTS)make_trampoline(page, 5, (BYTE *)0x0040BF25))) return;
    if (memcmp((void *)0x0040C650, page, 5) == 0 && (g_clockpage_orig = (PFN_RESULTS)make_trampoline(page, 5, (BYTE *)0x0040C655)) != NULL)
        patch_jmp((BYTE *)0x0040C650, page, 5, clockpage_hook);
    patch_jmp((BYTE *)0x0040BC00, look, 6, playoff_hook);
    patch_jmp((BYTE *)0x0040BF20, page, 5, results_hook);
    /* cars first .. first + n - 1 of the order, not first .. n - 1 */
    VirtualProtect(skip, 17, PAGE_EXECUTE_READWRITE, &old);
    skip[0] = skip[1] = count[0] = count[1] = 0x90;
    VirtualProtect(skip, 17, old, &old);
    FlushInstructionCache(GetCurrentProcess(), skip, 17);
}

static void install_rules(void)
{
    static const BYTE expect[5] = { 0x8B, 0x10, 0xFF, 0x52, 0x50 };
    BYTE *site = (BYTE *)0x004035B3;
    DWORD old;
    install_playoff();
    install_divisions();
    if (memcmp(site, expect, 5)) { log_msg("rules: 0x4035B3 does not match, left alone"); return; }
    VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old);
    site[0] = 0xE8; *(INT32 *)(site + 1) = (INT32)((BYTE *)rules_transform - (site + 5));
    VirtualProtect(site, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, 5);
}
