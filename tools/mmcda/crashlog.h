/*
 * crashlog.h - what happened when the game crashed.
 *
 * crash.txt         one entry for every fault (memory access, bad instruction, divide...) as it happens,
 *                   even one the code handles itself (at most 4 per run). For development.
 * crash-<date>-<time>.txt
 *                   for players: written once, when the game is really going down. Everything needed to
 *                   look into it (version, Windows, graphics card, settings, what the game was doing,
 *                   the last log lines), and nothing personal: the user's folder name is taken out.
 *                   Nothing is sent anywhere; a player can attach the file to a bug report.
 * Both are next to mmcda.ini. MMCDA_CRASHTEST=<n> crashes on purpose at the n-th step (tests).
 */
static LPTOP_LEVEL_EXCEPTION_FILTER g_old_filter;

/* "C:\Users\<name>\x" -> "C:\Users\...\x", in place (never longer: a short name loses its last dots) */
static void crash_clean(char *s)
{
    char *p = s;
    while (*p) {
        if (!_strnicmp(p, "\\Users\\", 7) || !_strnicmp(p, "/Users/", 7)) {
            char *a = p + 7, *e = a;
            while (*e && *e != '\\' && *e != '/' && *e != '\n' && *e != '"') e++;
            if (e > a) {
                size_t n = min((size_t)(e - a), 3);
                memset(a, '.', n);
                memmove(a + n, e, strlen(e) + 1);
                p = a + n;
                continue;
            }
        }
        p++;
    }
}
static void crash_put(FILE *f, const char *fmt, ...)
{
    char b[1024];
    va_list ap;
    va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    crash_clean(b);
    fputs(b, f);
}

static void crash_where(FILE *f, DWORD a)
{
    HMODULE m = NULL;
    char name[MAX_PATH] = "?", *b;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)(INT_PTR)a, &m) && m) {
        GetModuleFileNameA(m, name, sizeof name);
        b = strrchr(name, '\\');
        fprintf(f, "%08lX (%s+%lX)", a, b ? b + 1 : name, a - (DWORD)(INT_PTR)m);
    } else fprintf(f, "%08lX", a);
}

static void crash_fault(FILE *f, EXCEPTION_POINTERS *ep, int depth)
{
    EXCEPTION_RECORD *er = ep->ExceptionRecord;
    CONTEXT *c = ep->ContextRecord;
    DWORD *sp = (DWORD *)(INT_PTR)c->Esp;
    int i, k;
    fprintf(f, "exception %08lX at ", er->ExceptionCode);
    crash_where(f, (DWORD)(INT_PTR)er->ExceptionAddress);
    if (er->ExceptionCode == 0xC0000005u && er->NumberParameters >= 2)
        fprintf(f, ", %s of %08lX", er->ExceptionInformation[0] == 0 ? "read" : er->ExceptionInformation[0] == 8 ? "execute" : "write",
                (DWORD)er->ExceptionInformation[1]);
    fprintf(f, "\n  eax %08lX ebx %08lX ecx %08lX edx %08lX esi %08lX edi %08lX ebp %08lX esp %08lX\n  stack:",
            c->Eax, c->Ebx, c->Ecx, c->Edx, c->Esi, c->Edi, c->Ebp, c->Esp);
    for (i = 0, k = 0; i < 1024 && k < depth; i++) {      /* return addresses in code modules */
        DWORD v;
        HMODULE m;
        SIZE_T got;
        if (!ReadProcessMemory(GetCurrentProcess(), sp + i, &v, 4, &got)) break;
        if (v < 0x401000 || !GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                                (LPCSTR)(INT_PTR)v, &m)) continue;
        fprintf(f, "\n    [esp+%03X] ", i * 4); crash_where(f, v); k++;
    }
    fprintf(f, "\n");
}

static LONG WINAPI crash_handler(EXCEPTION_POINTERS *ep)
{
    static volatile LONG n;
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    char path[MAX_PATH];
    FILE *f;
    SYSTEMTIME t;
    /* not C++ exceptions (0xE06D7363): Windows throws and catches its own at every start */
    if (code < 0xC0000000u || code == 0xC0000374u || code == 0xE06D7363u || InterlockedIncrement(&n) > 4) return EXCEPTION_CONTINUE_SEARCH;
    snprintf(path, sizeof path, "%scrash.txt", g_home);
    if (!(f = fopen(path, "a"))) return EXCEPTION_CONTINUE_SEARCH;
    GetLocalTime(&t);
    fprintf(f, "\n%04d-%02d-%02d %02d:%02d:%02d pid %lu thread %lu: ", t.wYear, t.wMonth, t.wDay,
            t.wHour, t.wMinute, t.wSecond, GetCurrentProcessId(), GetCurrentThreadId());
    crash_fault(f, ep, 16);
    fclose(f);
    log_msg("crash: exception %08lX recorded in crash.txt", code);
    return EXCEPTION_CONTINUE_SEARCH;
}

static LONG WINAPI crash_final(EXCEPTION_POINTERS *ep)
{
    static volatile LONG once;
    char path[MAX_PATH], line[512];
    FILE *f, *g;
    SYSTEMTIME t;
    int i;
    if (InterlockedIncrement(&once) == 1) {
        GetLocalTime(&t);
        snprintf(path, sizeof path, "%scrash-%04d%02d%02d-%02d%02d%02d.txt", g_home, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
        if ((f = fopen(path, "w"))) {
            OSVERSIONINFOW v = { sizeof v };
            LONG (WINAPI *ver)(OSVERSIONINFOW *) = (LONG (WINAPI *)(OSVERSIONINFOW *))GetProcAddress(GetModuleHandleA("ntdll.dll"), "RtlGetVersion");
            if (ver) ver(&v);
            fprintf(f, "Motor Mash: ReMashed %s crashed on %04d-%02d-%02d at %02d:%02d:%02d.\n"
                       "This file stays on your computer unless you share it. It has no personal information.\n\n",
                    MM_VERSION, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
            crash_fault(f, ep, 40);
            fprintf(f, "\nWindows %lu.%lu.%lu, graphics: %s (%s renderer), %dx%d\n", v.dwMajorVersion, v.dwMinorVersion, v.dwBuildNumber,
                    g_gpu_name, g_render_vulkan ? "Vulkan" : "original", g_mode_w, g_mode_h);
            fprintf(f, "running %.0f s, thread %s\n", (now_ms_qpc() - g_start_ms) / 1000, GetCurrentThreadId() == g_main_thread ? "game" : "other");
            /* the game's own state: plain memory of the exe, readable whatever happened */
            fprintf(f, "game type %d, race mode %d, menu page %d step %d, race %s, track %d, cars %d, players %d\n",
                    *(int *)0x0043F36C, *(int *)0x00634C20, *(int *)0x005072F4, *(int *)0x005050D8,
                    g_race_active ? "running" : "not running", TRACK_INDEX, *(int *)0x00634C00, *(int *)0x0043F214);
            fprintf(f, "\nsettings (mmcda.ini):\n");
            snprintf(line, sizeof line, "%smmcda.ini", g_home);
            if ((g = fopen(line, "r"))) { while (fgets(line, sizeof line, g)) crash_put(f, "  %s", line); fclose(g); }
            fprintf(f, "\nlast log lines:\n");
            for (i = 0; i < LOG_RING; i++) {
                const char *l = g_log_ring[(g_log_n + i) % LOG_RING];
                if (*l) crash_put(f, "  %s\n", l);
            }
            fclose(f);
        }
    }
    return g_old_filter ? g_old_filter(ep) : EXCEPTION_CONTINUE_SEARCH;
}

/* the process is ending: who asked for it (log only) */
static void crash_goodbye(void)
{
    DWORD *sp = (DWORD *)_AddressOfReturnAddress();
    MEMORY_BASIC_INFORMATION mi;
    FILE *f;
    char path[MAX_PATH];
    int i, n, k = 0;
    if (!GetEnvironmentVariableA("MMCDA_LOG", NULL, 0)) return;
    snprintf(path, sizeof path, "%sexit.txt", g_home);
    if (!VirtualQuery(sp, &mi, sizeof mi) || !(f = fopen(path, "w"))) return;
    n = (int)(((BYTE *)mi.BaseAddress + mi.RegionSize - (BYTE *)sp) / 4);
    fprintf(f, "thread %lu (the game's: %lu), the game's error code %d\n", GetCurrentThreadId(), g_main_thread, G_I32(0x00504FC8));
    for (i = 0; i < n && k < 60; i++) {
        MEMORY_BASIC_INFORMATION m2;
        if (sp[i] > 0x10000 && VirtualQuery((void *)(INT_PTR)sp[i], &m2, sizeof m2) && m2.Type == MEM_IMAGE &&
            (m2.Protect & (PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY))) { crash_where(f, sp[i]); fputc('\n', f); k++; }
    }
    fclose(f);
}

static void crashlog_init(void)
{
    AddVectoredExceptionHandler(1, crash_handler);
    g_old_filter = SetUnhandledExceptionFilter(crash_final);
}
