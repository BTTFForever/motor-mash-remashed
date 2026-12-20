/*
 * testaid.h - for automated tests only (tools/gametest.py); none of it is on in a normal game.
 *
 * MMCDA_SPEED=<n>   the game's clock runs n times as fast. The game moves one fixed step per frame
 *                   of its limiter (33 ms), so a race plays out the same, only sooner; the smoothing
 *                   frames in between are left out, and only every MMCDA_DRAWEVERY-th picture
 *                   (default 100) is drawn, unless the test sets drawall. The machine sets the limit: 100 = as fast as it goes.
 * MMCDA_MULTI=1     several copies may run at once (the original allows one).
 * MMCDA_TESTMEM=1   shared memory "MMTEST-<pid>": steps run so far, and for each step of the current
 *                   race a fingerprint of where every car is, to compare two runs.
 */
#define TA_MAX 40000
struct ta_mem { volatile LONG magic, ticks, race, drawall; DWORD hash[TA_MAX]; };
static struct ta_mem *g_ta;
static double g_speed = 1.0;
static int g_crashtest;   /* MMCDA_CRASHTEST: see crashlog.h */

static DWORD ta_scale(DWORD now, DWORD *base)
{
    if (g_speed == 1.0) return now;
    if (!*base) *base = now;
    return *base + (DWORD)((double)(now - *base) * g_speed);
}
static DWORD ta_tickcount(void) { static DWORD b; return ta_scale(GetTickCount(), &b); }
static DWORD ta_timeget(void)   { static DWORD b; return ta_scale(timeGetTime(), &b); }
#define GetTickCount ta_tickcount
#define timeGetTime  ta_timeget

static void testaid_init(void)
{
    char v[32];
    if (GetEnvironmentVariableA("MMCDA_SPEED", v, sizeof v) && atof(v) > 1.0) g_speed = min(atof(v), 100.0);
    if (GetEnvironmentVariableA("MMCDA_CRASHTEST", v, sizeof v)) g_crashtest = atoi(v);
    if (GetEnvironmentVariableA("MMCDA_MULTI", v, sizeof v) && !memcmp((void *)0x00454C24, "MotorMash_DX", 13))
        snprintf((char *)0x00454C24, 13, "MM_%08lX", GetCurrentProcessId());   /* its mutex */
    if (GetEnvironmentVariableA("MMCDA_TESTMEM", v, sizeof v)) {
        HANDLE m;
        snprintf(v, sizeof v, "MMTEST-%lu", GetCurrentProcessId());
        m = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, sizeof *g_ta, v);
        if (m) g_ta = (struct ta_mem *)MapViewOfFile(m, FILE_MAP_WRITE, 0, 0, 0);
        if (g_ta) g_ta->magic = 0x4D4D5431;
    }
}

static int testaid_skip_draw(void)
{
    static int every = -1, n;
    char v[16];
    if (g_speed == 1.0 || (g_ta && g_ta->drawall)) return 0;
    if (every < 0) every = GetEnvironmentVariableA("MMCDA_DRAWEVERY", v, sizeof v) ? max(1, atoi(v)) : 100;
    return ++n % every != 0;
}

/* where every car is, as one number: two machines in the same race have the same (also used online, net.h) */
static DWORD testaid_hash(void)
{
    int i, k;
    DWORD h = 2166136261u;
    static const int at[] = { 0x338, 0x368, 0x384, 0x388, 0x38C, 0x3C0 };   /* car, heading, place, speed */
    for (i = 0; i < *(int *)0x00634C00 && i < 6; i++)
        for (k = 0; k < (int)(sizeof at / sizeof at[0]); k++)
            h = (h ^ *(DWORD *)(INT_PTR)(0x00632DA0 + i * 0x460 + at[k])) * 16777619u;
    return h;
}

/* once per step, from the limiter */
static void testaid_tick(int racing)
{
    if (g_crashtest && !--g_crashtest) *(volatile int *)8 = 1;
    if (!g_ta) return;
    if (racing) {
        if (g_ta->race < TA_MAX) g_ta->hash[g_ta->race] = testaid_hash();
        g_ta->race++;
    } else g_ta->race = 0;
    g_ta->ticks++;
}
