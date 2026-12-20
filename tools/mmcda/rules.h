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

static void install_rules(void)
{
    static const BYTE expect[5] = { 0x8B, 0x10, 0xFF, 0x52, 0x50 };
    BYTE *site = (BYTE *)0x004035B3;
    DWORD old;
    if (memcmp(site, expect, 5)) { log_msg("rules: 0x4035B3 does not match, left alone"); return; }
    VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old);
    site[0] = 0xE8; *(INT32 *)(site + 1) = (INT32)((BYTE *)rules_transform - (site + 5));
    VirtualProtect(site, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, 5);
}
