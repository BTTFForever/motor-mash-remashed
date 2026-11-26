/* ==== Intro video (Misc\OCEAN2.avi) ==================================================
 * Included by mmcda.c after pad.h.
 *
 * At start-up 0x408b80 plays the intro before the game sets up Direct3D (0x42d320):
 *   0x41c2b0 switches the screen to 320x200x16 through DirectDraw,
 *   0x40f730 finds Ocean2.avi from the install path in the registry (HKLM\Software\Eutechnyx\
 *            Motor Mash\1.0\Media, then the first CD drive), and
 *   0x41c3e0 plays it with MCI in a child window; the game then waits for it to end.
 * The patched game has no registry path, so the intro never played; MCI child windows and the
 * mode switch would also clash with dgVoodoo and the Vulkan window. Instead 0x41c3e0 plays it
 * here: frames decoded by Windows' AVI library (Cinepak, iccvid.dll, 32-bit), drawn with GDI
 * into the game window in 4:3, sound through waveOut; any key or controller button skips it.
 * It then reports "not played", so the game goes straight on to its normal set-up. 0x41c2b0
 * no longer changes the display mode. The game's own -skipintro switch, mmcda.ini
 * [display] intro=0 or MMCDA_NOINTRO turn it off.
 */
#include <vfw.h>
#pragma comment(lib, "vfw32.lib")

static int intro_skip_pressed(void)
{
    int k;
    for (k = 0x08; k <= 0xFE; k++)
        if (k != VK_SHIFT && k != VK_CONTROL && k != VK_MENU && (GetAsyncKeyState(k) & 0x8001)) return 1;
    if (g_pad.active >= 0) {
        for (k = 0; k < PAD_NBUTTONS; k++) if (g_pad.button[k]) return 1;
        if (g_pad.axis[4] > 0.5f || g_pad.axis[5] > 0.5f) return 1;
    }
    return 0;
}

static void intro_play(HWND wnd)
{
    char path[MAX_PATH];
    PAVISTREAM vs = NULL, as = NULL;
    PGETFRAME gf = NULL;
    HWAVEOUT wo = NULL;
    WAVEHDR wh;
    BYTE *audio = NULL;
    LONG nframes, f, last = -1, abytes = 0, afmt_len = 0;
    WAVEFORMATEX *wfx = NULL;
    LARGE_INTEGER fq, t0, now;
    HDC dc;
    int audio_ok = 0;

    snprintf(path, sizeof path, "%sMisc\\OCEAN2.avi", g_dir);
    AVIFileInit();
    if (AVIStreamOpenFromFileA(&vs, path, streamtypeVIDEO, 0, OF_READ, NULL) != 0) {
        log_msg("intro: can't open %s", path); AVIFileExit(); return;
    }
    if (!(gf = AVIStreamGetFrameOpen(vs, NULL))) {
        log_msg("intro: no decoder for the video (Cinepak)"); AVIStreamRelease(vs); AVIFileExit(); return;
    }
    nframes = AVIStreamLength(vs);

    /* sound: the whole PCM track into one buffer */
    if (AVIStreamOpenFromFileA(&as, path, streamtypeAUDIO, 0, OF_READ, NULL) == 0 &&
        AVIStreamReadFormat(as, 0, NULL, &afmt_len) == 0 && afmt_len >= (LONG)sizeof(PCMWAVEFORMAT) &&
        (wfx = (WAVEFORMATEX *)calloc(1, afmt_len < (LONG)sizeof(WAVEFORMATEX) ? sizeof(WAVEFORMATEX) : afmt_len)) &&
        AVIStreamReadFormat(as, 0, wfx, &afmt_len) == 0 && wfx->wFormatTag == WAVE_FORMAT_PCM) {
        LONG start = AVIStreamStart(as), len = AVIStreamLength(as);
        AVIStreamRead(as, start, len, NULL, 0, &abytes, NULL);
        if (abytes > 0 && (audio = (BYTE *)malloc(abytes)) &&
            AVIStreamRead(as, start, len, audio, abytes, &abytes, NULL) == 0 &&
            waveOutOpen(&wo, WAVE_MAPPER, wfx, 0, 0, CALLBACK_NULL) == MMSYSERR_NOERROR) {
            memset(&wh, 0, sizeof wh); wh.lpData = (LPSTR)audio; wh.dwBufferLength = abytes;
            if (waveOutPrepareHeader(wo, &wh, sizeof wh) == MMSYSERR_NOERROR) audio_ok = 1;
        }
    }
    log_msg("intro: playing %s (%ld frames%s)", path, nframes, audio_ok ? ", with sound" : ", no sound");

    dc = GetDC(wnd);
    {   /* black background */
        RECT rc; GetClientRect(wnd, &rc); FillRect(dc, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
    }
    while (intro_skip_pressed()) Sleep(10);          /* a key still held from launching */
    if (audio_ok) waveOutWrite(wo, &wh, sizeof wh);
    QueryPerformanceFrequency(&fq); QueryPerformanceCounter(&t0);
    for (;;) {
        MSG m;
        double t;
        while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) {
            if (m.message == WM_QUIT) { PostQuitMessage((int)m.wParam); goto done; }
            TranslateMessage(&m); DispatchMessageA(&m);
        }
        if (intro_skip_pressed()) { log_msg("intro: skipped"); break; }
        if (audio_ok) {                              /* follow the sound clock */
            MMTIME mt; mt.wType = TIME_SAMPLES;
            waveOutGetPosition(wo, &mt, sizeof mt);
            t = mt.wType == TIME_SAMPLES ? (double)mt.u.sample / wfx->nSamplesPerSec : 0;
        } else { QueryPerformanceCounter(&now); t = (double)(now.QuadPart - t0.QuadPart) / fq.QuadPart; }
        f = AVIStreamTimeToSample(vs, (LONG)(t * 1000));
        if (f >= nframes) break;
        {   /* the sound track ends a little before the last frame, and its clock stops there:
               end on real time too (the video's length plus half a second) */
            QueryPerformanceCounter(&now);
            if ((double)(now.QuadPart - t0.QuadPart) / fq.QuadPart > AVIStreamSampleToTime(vs, nframes) / 1000.0 + 0.5) break;
        }
        if (f != last && f >= 0) {
            BITMAPINFOHEADER *bih;
            LONG g;
            /* Cinepak frames update the one before: decode every frame in order (only the
               newest is drawn), or skipped updates leave black blocks */
            for (g = last + 1; g < f; g++) AVIStreamGetFrame(gf, g);
            bih = (BITMAPINFOHEADER *)AVIStreamGetFrame(gf, f);
            if (bih) {
                RECT rc; int cw, ch, w, h;
                BYTE *bits = (BYTE *)bih + bih->biSize + bih->biClrUsed * 4 +
                             (bih->biBitCount <= 8 && !bih->biClrUsed ? (4 << bih->biBitCount) : 0);
                GetClientRect(wnd, &rc); cw = rc.right; ch = rc.bottom;
                h = ch; w = h * 4 / 3; if (w > cw) { w = cw; h = w * 3 / 4; }
                SetStretchBltMode(dc, COLORONCOLOR);
                StretchDIBits(dc, (cw - w) / 2, (ch - h) / 2, w, h, 0, 0, bih->biWidth, abs(bih->biHeight),
                              bits, (BITMAPINFO *)bih, DIB_RGB_COLORS, SRCCOPY);
            }
            last = f;
        }
        Sleep(5);
    }
done:
    {   RECT rc; GetClientRect(wnd, &rc); FillRect(dc, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH)); }
    ReleaseDC(wnd, dc);
    if (wo) { waveOutReset(wo); if (audio_ok) waveOutUnprepareHeader(wo, &wh, sizeof wh); waveOutClose(wo); }
    free(audio); free(wfx);
    if (as) AVIStreamRelease(as);
    AVIStreamGetFrameClose(gf);
    AVIStreamRelease(vs);
    AVIFileExit();
    while (intro_skip_pressed()) Sleep(10);          /* don't let the skip press reach the menu */
}

static int g_intro_on = 1;
static LRESULT CALLBACK intro_wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_SETCURSOR) { SetCursor(NULL); return TRUE; }
    if (m == WM_ERASEBKGND) return 1;
    return DefWindowProcA(h, m, w, l);
}
static int __cdecl intro_play_hook(const char *path_from_game)
{
    (void)path_from_game;                            /* the registry path: not set, and not needed */
    if (g_intro_on) {
        /* the game window is still small here (it goes full screen with the graphics set-up),
           so play in a black full-screen window of our own on the same monitor */
        HWND game = *(HWND *)0x006172A8, w;
        MONITORINFO mi; WNDCLASSA wc;
        mi.cbSize = sizeof mi;
        GetMonitorInfoA(MonitorFromWindow(game, MONITOR_DEFAULTTOPRIMARY), &mi);
        memset(&wc, 0, sizeof wc);
        wc.lpfnWndProc = intro_wndproc; wc.hInstance = GetModuleHandleA(NULL);
        wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH); wc.lpszClassName = "MMCDAIntro";
        RegisterClassA(&wc);
        w = CreateWindowExA(WS_EX_TOPMOST, "MMCDAIntro", "Motor Mash", WS_POPUP | WS_VISIBLE,
                            mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                            mi.rcMonitor.bottom - mi.rcMonitor.top, NULL, NULL, wc.hInstance, NULL);
        if (w) {
            SetForegroundWindow(w); UpdateWindow(w);
            intro_play(w);
            /* hand the focus to the game window before ours goes, or Windows gives it to
               whatever was behind, and the game waits (paused) until it is clicked or a key is
               pressed */
            if (game) { ShowWindow(game, SW_SHOW); SetForegroundWindow(game); SetActiveWindow(game); SetFocus(game); }
            DestroyWindow(w);
        } else intro_play(game);
        if (game) { BringWindowToTop(game); SetForegroundWindow(game); }
    }
    return 0;                                        /* "not played": the game sets up and goes on */
}
static int __cdecl intro_mode_hook(void) { return 1; }    /* no 320x200 mode switch */

static void install_intro(void)
{
    static const BYTE play_expect[9] = { 0x55, 0x8B, 0xEC, 0x81, 0xEC, 0x44, 0x01, 0x00, 0x00 };
    static const BYTE mode_expect[9] = { 0x55, 0x8B, 0xEC, 0x51, 0xA1, 0x60, 0x76, 0x61, 0x00 };
    char path[MAX_PATH];
    snprintf(path, sizeof path, "%smmcda.ini", g_home);
    g_intro_on = GetPrivateProfileIntA("display", "intro", 1, path) != 0 && !GetEnvironmentVariableA("MMCDA_NOINTRO", NULL, 0);
    if (memcmp((BYTE *)0x0041C3E0, play_expect, 9) == 0 && memcmp((BYTE *)0x0041C2B0, mode_expect, 9) == 0 &&
        patch_jmp((BYTE *)0x0041C3E0, play_expect, 9, intro_play_hook) &&
        patch_jmp((BYTE *)0x0041C2B0, mode_expect, 9, intro_mode_hook))
        log_msg("intro: player installed (%s)", g_intro_on ? "on" : "off");
}
