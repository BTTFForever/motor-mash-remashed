/*
 * MMCDA.dll - CD-audio emulator for Motor Mash (MotorMsh.exe, 1998).
 *
 * The game's import of WINMM.dll is renamed to MMCDA.dll (patch_motormsh.py).
 * We export the 7 functions the game imports. MCI commands sent to the
 * "cdaudio" device are emulated by playing Music\TrackNN.wav through waveOut;
 * everything else (the intro AVI device, timeGetTime, ...) goes to the real winmm.
 *
 * Behaviour the game relies on (from REA decomp of 0x42bc90 / 0x42c5e0):
 *   MCI_OPEN  type "cdaudio"            -> returns a device id
 *   MCI_SET   MCI_SET_TIME_FORMAT TMSF  -> accepted
 *   MCI_PLAY  FROM|TO|NOTIFY, TMSF      -> plays track FROM; posts MM_MCINOTIFY
 *                                          (MCI_NOTIFY_SUCCESSFUL) when it ends,
 *                                          the game then restarts it (loop)
 *   MCI_STOP / MCI_CLOSE                -> stop
 *   aux*: a fake AUXCAPS_CDAUDIO device controls the music volume.
 */
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <mmsystem.h>
#include <stdio.h>
#include <stdlib.h>
#include <intrin.h>
/* public-domain Ogg Vorbis decoder (github.com/nothings/stb, v1.25) */
#define STB_VORBIS_NO_PUSHDATA_API
#pragma warning(push, 0)
#include "stb_vorbis.c"
#pragma warning(pop)

#include "testaid.h"   /* test clock; wraps GetTickCount and timeGetTime */

#define FAKE_CD_ID 0xCDA0

static CRITICAL_SECTION g_lock;
static HWAVEOUT g_wo;
static WAVEHDR g_hdr;
static BYTE *g_pcm;
static HANDLE g_thread, g_done;
static volatile LONG g_generation;
static DWORD g_volume = 0xFFFFFFFF;
static char g_dir[MAX_PATH];    /* folder of the running exe (music lives here) */
static double now_ms_qpc(void)
{
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return c.QuadPart * 1000.0 / f.QuadPart;
}
static volatile int g_fog_on;          /* extra: distance fog in races ([render] fog), both renderers */
static volatile float g_fog_topdown;   /* top-down camera height while that view is on, else 0 (cams.h) */
static volatile int g_vr_filter;      /* 3D textures: 0 sharp (as the original), 1 smooth */
static volatile int g_vr_backfaces;   /* test mode: draw back faces too (D3DRM culls them) */
static volatile int g_vr_2d_only;   /* a full-screen 2D page (controller setup): no see-through black */
static volatile int g_shot_force;   /* debug: ask the Vulkan presenter to capture this frame */
static char g_home[MAX_PATH];   /* settings + log: MMCDA_HOME, else g_dir */
static int g_open;
/* size of the current game mode, and of its image on the monitor (for HUD scaling) */
static volatile int g_mode_w = 640, g_mode_h = 480, g_disp_w = 640, g_disp_h = 480;
/* UI-thread windows and transition state (defined with the UI code further down) */
static HWND g_back, g_cover;
static volatile LONG g_transition, g_trans_mode_set, g_trans_presents;
static volatile DWORD g_trans_start;
static void ui_hide_cover(void);
static void ui_restack_backdrop(void);
/* present timing (ms, QPC) for display-time prediction in interp.h */
static volatile double g_last_present_ms, g_present_dt = 1000.0 / 60.0;
/* F8 overview camera (tiles.h); camera mode 0 chase, 1 overview, 2 free fly (debugmenu.h) */
static volatile int g_overview, g_cam_mode;
static void debugmenu_poll(void);
/* frame interpolation (interp.h) */
static void interp_note_race(void);
static int g_render_vulkan;
/* race loading screen: shown from the race mode switch until the first race frame */
static volatile int g_loading;
static DWORD g_loading_t;
static int g_loading_from_menu, g_loading_presents;
/* the race intro (loading screen: track, lap record, the starter firing his gun) is shown in
   the first race-loop frames while the game's flag 0x43F1EC is set (0x4123AC) */
static volatile int g_in_race_loop;
#define RACE_INTRO (g_mode_w != 320 && *(volatile int *)0x0043F1EC != 0)
static volatile int g_loadscreen_built, g_intro_shown;   /* the intro switched from the menu layout to "Loading..." */
static void render_menu_poll(void);   /* render.h */
static void interp_on_viewport(void *vp);
static void interp_on_teardown(void);

static void log_msg(const char *fmt, ...)
{
    char path[MAX_PATH], buf[512];
    va_list ap; FILE *f;
    if (!GetEnvironmentVariableA("MMCDA_LOG", buf, 2)) return;
    snprintf(path, sizeof path, "%smmcda.log", g_home);
    if (!(f = fopen(path, "a"))) return;
    va_start(ap, fmt); vfprintf(f, fmt, ap); va_end(ap);
    fputc('\n', f); fclose(f);
}

static int snd_on(void);
static void snd_music_stop(void);
static void stop_playback(void)
{
    InterlockedIncrement(&g_generation);
    if (snd_on()) { snd_music_stop(); return; }
    EnterCriticalSection(&g_lock);
    if (g_wo) {
        waveOutReset(g_wo);
        waveOutUnprepareHeader(g_wo, &g_hdr, sizeof g_hdr);
        waveOutClose(g_wo);
        g_wo = NULL;
    }
    free(g_pcm); g_pcm = NULL;
    LeaveCriticalSection(&g_lock);
}

struct play_args { int track; HWND notify; LONG gen; };

/* sound.h: effects and music through SDL3; the waveOut code here is the fallback */
static CRITICAL_SECTION g_sdl_cs;         /* pad.h's thread and the sound both start SDL */
static int snd_start(void), snd_on(void), snd_music_playing(void);
static void snd_music_stop(void);
static int snd_music_play(BYTE *mem, int bytes, const WAVEFORMATEX *wav, BYTE *data, DWORD datalen, int track, HWND notify, LONG gen);

static DWORD WINAPI play_thread(LPVOID p)
{
    struct play_args a = *(struct play_args *)p;
    char path[MAX_PATH];
    HANDLE f; DWORD size, got;
    BYTE *file; WAVEFORMATEX wf = {0};
    BYTE *data = NULL; DWORD datalen = 0, off = 12;
    int ok = 0;
    free(p);

    /* Music\TrackNN.ogg (decoded fully to 16-bit PCM), else Music\TrackNN.wav */
    snprintf(path, sizeof path, "%sMusic\\Track%02d.ogg", g_dir, a.track);
    if (snd_on() && (f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL)) != INVALID_HANDLE_VALUE) {
        size = GetFileSize(f, NULL);              /* decoded as it plays */
        file = (BYTE *)malloc(size + 1);
        got = 0;
        if (file) ReadFile(f, file, size, &got, NULL);
        CloseHandle(f);
        if (file && snd_music_play(file, got, NULL, NULL, 0, a.track, a.notify, a.gen)) log_msg("playing track %d", a.track);
        return 0;
    }
    if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) {
        int ch = 0, rate = 0;
        short *pcm = NULL;
        int frames = stb_vorbis_decode_filename(path, &ch, &rate, &pcm);
        if (frames <= 0 || !pcm) { log_msg("bad ogg %s", path); return 0; }
        file = (BYTE *)pcm;
        data = file;
        datalen = (DWORD)frames * ch * 2;
        wf.wFormatTag = WAVE_FORMAT_PCM;
        wf.nChannels = (WORD)ch;
        wf.nSamplesPerSec = rate;
        wf.wBitsPerSample = 16;
        wf.nBlockAlign = (WORD)(ch * 2);
        wf.nAvgBytesPerSec = rate * ch * 2;
    } else {
        snprintf(path, sizeof path, "%sMusic\\Track%02d.wav", g_dir, a.track);
        f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
        if (f == INVALID_HANDLE_VALUE) { log_msg("missing %s", path); return 0; }
        size = GetFileSize(f, NULL);
        file = (BYTE *)malloc(size);
        ReadFile(f, file, size, &got, NULL);
        CloseHandle(f);

        /* minimal RIFF walk */
        while (off + 8 <= got) {
            DWORD id = *(DWORD *)(file + off), len = *(DWORD *)(file + off + 4);
            if (id == mmioFOURCC('f','m','t',' ')) memcpy(&wf, file + off + 8, 16);
            if (id == mmioFOURCC('d','a','t','a')) { data = file + off + 8; datalen = min(len, got - off - 8); }
            off += 8 + len + (len & 1);
        }
        if (!data || wf.wFormatTag != WAVE_FORMAT_PCM) { free(file); log_msg("bad wav %s", path); return 0; }
        if (snd_on() && wf.wBitsPerSample == 16 && wf.nChannels) {
            if (snd_music_play(file, got, &wf, data, datalen, a.track, a.notify, a.gen)) log_msg("playing track %d", a.track);
            return 0;
        }
    }

    EnterCriticalSection(&g_lock);
    if (a.gen == g_generation &&
        waveOutOpen(&g_wo, WAVE_MAPPER, &wf, (DWORD_PTR)g_done, 0, CALLBACK_EVENT) == MMSYSERR_NOERROR) {
        g_pcm = file;
        ZeroMemory(&g_hdr, sizeof g_hdr);
        g_hdr.lpData = (LPSTR)data;
        g_hdr.dwBufferLength = datalen;
        waveOutSetVolume(g_wo, g_volume);
        ResetEvent(g_done);
        waveOutPrepareHeader(g_wo, &g_hdr, sizeof g_hdr);
        waveOutWrite(g_wo, &g_hdr, sizeof g_hdr);
        ok = 1;
    } else free(file);
    LeaveCriticalSection(&g_lock);
    if (!ok) return 0;
    log_msg("playing track %d", a.track);

    for (;;) {
        WaitForSingleObject(g_done, 250);
        if (a.gen != g_generation) return 0;            /* stopped / replaced */
        if (g_hdr.dwFlags & WHDR_DONE) break;
    }
    if (a.gen == g_generation && a.notify) {
        log_msg("track %d finished, notify", a.track);
        PostMessageA(a.notify, MM_MCINOTIFY, MCI_NOTIFY_SUCCESSFUL, FAKE_CD_ID);
    }
    return 0;
}

/* ---- exports ---------------------------------------------------------- */

MCIERROR WINAPI mmcda_mciSendCommandA(MCIDEVICEID id, UINT msg, DWORD_PTR flags, DWORD_PTR param)
{
    if (msg == MCI_OPEN && (flags & MCI_OPEN_TYPE) && !(flags & MCI_OPEN_TYPE_ID) && param) {
        MCI_OPEN_PARMSA *op = (MCI_OPEN_PARMSA *)param;
        if (op->lpstrDeviceType && lstrcmpiA(op->lpstrDeviceType, "cdaudio") == 0) {
            op->wDeviceID = FAKE_CD_ID;
            g_open = 1;
            log_msg("open cdaudio");
            return 0;
        }
    }
    if (id != FAKE_CD_ID)
        return mciSendCommandA(id, msg, flags, param);

    switch (msg) {
    case MCI_PLAY: {
        MCI_PLAY_PARMS *pp = (MCI_PLAY_PARMS *)param;
        struct play_args *a;
        int track = (flags & MCI_FROM) && pp ? (int)MCI_TMSF_TRACK(pp->dwFrom) : 2;
        snd_start();
        stop_playback();
        a = (struct play_args *)malloc(sizeof *a);
        a->track = track;
        a->notify = (flags & MCI_NOTIFY) && pp ? (HWND)pp->dwCallback : NULL;
        a->gen = g_generation;
        if (g_thread) CloseHandle(g_thread);
        g_thread = CreateThread(NULL, 0, play_thread, a, 0, NULL);
        return 0;
    }
    case MCI_STOP: case MCI_PAUSE:
        stop_playback();
        return 0;
    case MCI_CLOSE:
        stop_playback();
        g_open = 0;
        return 0;
    case MCI_STATUS:
        if (param) {
            MCI_STATUS_PARMS *sp = (MCI_STATUS_PARMS *)param;
            switch (sp->dwItem) {
            case MCI_STATUS_NUMBER_OF_TRACKS: sp->dwReturn = 14; break;
            case MCI_STATUS_MEDIA_PRESENT: case MCI_STATUS_READY: sp->dwReturn = TRUE; break;
            case MCI_STATUS_MODE: sp->dwReturn = g_wo || (snd_on() && snd_music_playing()) ? MCI_MODE_PLAY : MCI_MODE_STOP; break;
            default: sp->dwReturn = 0;
            }
        }
        return 0;
    default:
        return 0;   /* MCI_SET (time format) and anything else: accept */
    }
}

BOOL WINAPI mmcda_mciGetErrorStringA(MCIERROR err, LPSTR text, UINT len)
{
    return mciGetErrorStringA(err, text, len);
}

DWORD WINAPI mmcda_timeGetTime(void) { return timeGetTime(); }

/* The fake CD aux device lives at index == real device count. */
UINT WINAPI mmcda_auxGetNumDevs(void) { return auxGetNumDevs() + 1; }

MMRESULT WINAPI mmcda_auxGetDevCapsA(UINT_PTR dev, LPAUXCAPSA caps, UINT size)
{
    if (dev == auxGetNumDevs() && caps && size >= sizeof(AUXCAPSA)) {
        ZeroMemory(caps, sizeof *caps);
        lstrcpyA(caps->szPname, "MMCDA CD Audio");
        caps->wTechnology = AUXCAPS_CDAUDIO;
        caps->dwSupport = AUXCAPS_VOLUME | AUXCAPS_LRVOLUME;
        return MMSYSERR_NOERROR;
    }
    return auxGetDevCapsA(dev, caps, size);
}

MMRESULT WINAPI mmcda_auxGetVolume(UINT dev, LPDWORD vol)
{
    if (dev == auxGetNumDevs()) { if (vol) *vol = g_volume; return MMSYSERR_NOERROR; }
    return auxGetVolume(dev, vol);
}

MMRESULT WINAPI mmcda_auxSetVolume(UINT dev, DWORD vol)
{
    if (dev == auxGetNumDevs()) {
        g_volume = vol;
        EnterCriticalSection(&g_lock);
        if (g_wo) waveOutSetVolume(g_wo, vol);
        LeaveCriticalSection(&g_lock);
        return MMSYSERR_NOERROR;
    }
    return auxSetVolume(dev, vol);
}

/* ---- widescreen (Hor+) field of view ---------------------------------------
 * 0x42a5a0 creates the D3DRM viewport at the device size and calls
 * viewport->SetBack(5000.0) via `mov edx,[eax]; call [edx+0x3c]` at 0x42a632.
 * The field of view is never set (D3DRM default 0.5), and D3DRM's uniform scaling
 * applies it to the larger window dimension, so wider modes lose vertical view.
 * We redirect that call here, then widen the field so the vertical view stays
 * what it is at 4:3. Disable with MMCDA_NOWIDE=1.
 */
typedef HRESULT (WINAPI *PFN_SETVAL)(void *self, float v);
typedef DWORD (WINAPI *PFN_GETDIM)(void *self);
#define VP_SETBACK   15
#define VP_SETFIELD  16
#define DEV_GETHEIGHT 26
#define DEV_GETWIDTH  27
#define G_DEVICE (*(void **volatile *)0x0054AF18)

/* The race loop (0x403230) calls viewport->SetPlane(+-0.52, +-0.684|0.57) every
 * frame, which overrides any field of view. We hook SetPlane (vtable slot 24) on
 * the viewport class and widen left/right by aspect/(4/3) for 16:9 modes (Hor+). */
#define VP_SETPLANE 24
typedef HRESULT (WINAPI *PFN_SETPLANE)(void *vp, float l, float r, float b, float t);
static PFN_SETPLANE g_setplane_orig;
static volatile float g_hscale = 1.0f;
/* Vulkan, race picture stretched to the window (winmode.h): window aspect / picture aspect, and
   the window's aspect (0 = not stretched) */
static volatile float g_fill_q = 1.0f, g_fill_aspect = 0.0f;

/* Optional fog (the original never turns it on): linear scene fog in a haze colour per world,
   thickening towards the far clip, so distant scenery fades in instead of popping in. Set
   through D3DRM's own scene fog; only the Vulkan renderer draws it (the software D3DRM
   device the original path uses ignores scene fog). The scene background is black (the sky
   is a model), so each world gets its own colour. */
static const DWORD k_fog_colour[6] = {
    0xFFC8AA82,   /* WEST: dust */
    0xFFC8D7E6,   /* ICE: pale blue-white */
    0xFF2A5A6E,   /* ATLAN: deep blue-green */
    0xFF141428,   /* NIGHT: dark navy */
    0xFF7A9670,   /* AMAZON: green haze */
    0xFF8C8C96,   /* CITY: grey */
};
static float g_zoom;   /* camera zoom (defined below) */
static void fog_update(void)
{
    typedef HRESULT (WINAPI *PFN_B)(void *, BOOL);
    typedef HRESULT (WINAPI *PFN_C)(void *, DWORD);
    typedef HRESULT (WINAPI *PFN_M)(void *, int);
    typedef HRESULT (WINAPI *PFN_P)(void *, float, float, float);
    static void *last_scene; static int last_on = -1, last_world = -1; static float last_far;
    int world = (*(volatile int *)0x00634C44) / 16;
    void *scene = *(void **)0x0054AF08;
    void **vt;
    float far_ = g_zoom > 1.0f ? 1024.0f * g_zoom : 1024.0f, lift = 0;
    static float last_lift;
    if (!scene) return;
    if (world < 0 || world > 5) world = 4;
    /* top-down: the original renderer fogs by depth, and looking straight down from high up
       everything is equally deep, so push the fog out by the camera height. (Vulkan fogs
       by distance from the middle of the screen instead, vkrender.h vr_fogp.) */
    if (g_fog_topdown > 0 && !g_render_vulkan) lift = g_fog_topdown;
    if (scene == last_scene && g_fog_on == last_on && far_ == last_far && world == last_world && lift == last_lift) return;
    last_scene = scene; last_on = g_fog_on; last_far = far_; last_world = world; last_lift = lift;
    vt = *(void ***)scene;
    if (g_fog_on) {
        ((PFN_C)vt[53])(scene, k_fog_colour[world]);             /* SetSceneFogColor */
        ((PFN_M)vt[54])(scene, 0);                               /* SetSceneFogMode(D3DRMFOG_LINEAR) */
        ((PFN_P)vt[55])(scene, lift + far_ * 0.45f, lift + far_ * 0.95f, 1.0f); /* SetSceneFogParams(start, end, density) */
    }
    ((PFN_B)vt[52])(scene, g_fog_on ? TRUE : FALSE);              /* SetSceneFogEnable */
}

/* Original renderer, widescreen: the race intro (loading screen) backdrop is a 3D scene laid
   out for the 320x200 race display, which a CRT showed stretched to 4:3. As the Vulkan
   renderer does (vkrender.h, vr_on_render_body), draw it in the middle 4:3 of the screen,
   framed as 320x200: the viewport moves there (Configure) with non-uniform scaling for the
   intro, and goes back to the whole screen on the first race frame. */
#define VP_SETUNIFORM 17
#define VP_CONFIGURE  22
#define VP_GETUNIFORM 29
static int g_vp_intro;
static BOOL g_vp_uniform;
static int viewport_intro(void *vp, float *l, float *r, float *b, float *t)
{
    typedef HRESULT (WINAPI *PFN_CONF)(void *, LONG, LONG, DWORD, DWORD);
    typedef HRESULT (WINAPI *PFN_SETU)(void *, BOOL);
    typedef BOOL (WINAPI *PFN_GETU)(void *);
    void **vt = *(void ***)vp, *dev = G_DEVICE, **dvt;
    DWORD w, h;
    if (g_render_vulkan || !dev) return 0;
    dvt = *(void ***)dev;
    w = ((PFN_GETDIM)dvt[DEV_GETWIDTH])(dev);
    h = ((PFN_GETDIM)dvt[DEV_GETHEIGHT])(dev);
    if (RACE_INTRO && w * 3 > h * 4 + 4) {
        DWORD w43 = h * 4 / 3;
        float half = (*r - *l) * 0.5f * 200.0f / 320.0f;
        if (!g_vp_intro) {
            g_vp_uniform = ((PFN_GETU)vt[VP_GETUNIFORM])(vp);
            ((PFN_CONF)vt[VP_CONFIGURE])(vp, (LONG)(w - w43) / 2, 0, w43, h);
            ((PFN_SETU)vt[VP_SETUNIFORM])(vp, FALSE);
            g_vp_intro = 1;
            log_msg("viewport: race intro drawn in the middle 4:3 (%lu of %lu)", w43, w);
        }
        *b = -half; *t = half;
        return 1;
    }
    if (g_vp_intro) {                                  /* the race: the whole screen again */
        ((PFN_CONF)vt[VP_CONFIGURE])(vp, 0, 0, w, h);
        ((PFN_SETU)vt[VP_SETUNIFORM])(vp, g_vp_uniform);
        g_vp_intro = 0;
    }
    return 0;
}

static HRESULT WINAPI viewport_setplane_hook(void *vp, float l, float r, float b, float t)
{
    float s;
    viewport_intro(vp, &l, &r, &b, &t);
    g_in_race_loop = 1;
    if (!RACE_INTRO) fog_update();
    g_loadscreen_built = 0;   /* the hold is for the next race intro only (not the way out) */
    s = RACE_INTRO ? 1.0f : g_hscale;   /* the intro's backdrop is laid out for 4:3 */
    interp_note_race();

    /* first race camera frame after a mode switch: drop the frozen picture now, so
       the loading screen (2D laid out for 4:3) is never seen in widescreen */
    if (g_transition && g_trans_mode_set) {
        ui_hide_cover();
        log_msg("transition: released at first race frame after %lu ms", GetTickCount() - g_trans_start);
    }
    return g_setplane_orig(vp, l * s, r * s, b, t);
}

/* The loading screen is drawn by the race loader before the race loop sets any planes: lay
   it out just before each Render (vtable slot 13) instead, from the viewport's own planes. */
#define VP_RENDER   13
#define VP_GETPLANE 27
typedef HRESULT (WINAPI *PFN_VPRENDER)(void *vp, void *frame);
static PFN_VPRENDER g_vprender_orig;
static HRESULT WINAPI viewport_render_hook(void *vp, void *frame)
{
    typedef HRESULT (WINAPI *PFN_GETPL)(void *, float *, float *, float *, float *);
    if (!g_render_vulkan && (RACE_INTRO || g_vp_intro)) {
        float l, r, b, t;
        if (((PFN_GETPL)(*(void ***)vp)[VP_GETPLANE])(vp, &l, &r, &b, &t) == 0 && viewport_intro(vp, &l, &r, &b, &t))
            g_setplane_orig(vp, l, r, b, t);
    }
    return g_vprender_orig(vp, frame);
}

static void hook_viewport_vtable(void *vp)
{
    void **vt = *(void ***)vp;
    DWORD old;
    if (g_setplane_orig || vt[VP_SETPLANE] == (void *)viewport_setplane_hook) return;
    if (!VirtualProtect(&vt[VP_RENDER], sizeof(void *) * (VP_SETPLANE - VP_RENDER + 1), PAGE_READWRITE, &old)) return;
    g_vprender_orig = (PFN_VPRENDER)vt[VP_RENDER];
    vt[VP_RENDER] = (void *)viewport_render_hook;
    g_setplane_orig = (PFN_SETPLANE)vt[VP_SETPLANE];
    vt[VP_SETPLANE] = (void *)viewport_setplane_hook;
    VirtualProtect(&vt[VP_RENDER], sizeof(void *) * (VP_SETPLANE - VP_RENDER + 1), old, &old);
    log_msg("viewport SetPlane and Render hooks installed");
}

static HRESULT WINAPI viewport_setback_hook(void *vp, float back)
{
    void **vt = *(void ***)vp;
    HRESULT hr = ((PFN_SETVAL)vt[VP_SETBACK])(vp, back);
    void *dev = G_DEVICE;
    if (hr == 0 && dev) {
        void **dvt = *(void ***)dev;
        DWORD w = ((PFN_GETDIM)dvt[DEV_GETWIDTH])(dev);
        DWORD h = ((PFN_GETDIM)dvt[DEV_GETHEIGHT])(dev);
        hook_viewport_vtable(vp);
        interp_on_viewport(vp);
        /* only true widescreen modes (16:9 = 1.78); 320x200/640x400 (1.6) were
           shown stretched to 4:3 on CRTs, so they keep the original planes */
        g_hscale = (w && h && w * 10 > h * 17) ? ((float)w / (float)h) / (4.0f / 3.0f) : 1.0f;
        log_msg("viewport %lux%lu -> horizontal plane scale %.4f", w, h, g_hscale);
    }
    return hr;
}

/* ---- race HUD overlay ----------------------------------------------------------
 * 0x4075b0 draws the HUD into a 320-wide overlay surface and Blt()s it over the
 * whole back buffer (0x407f25: push edx(dst rect); push eax(dst surf); call
 * [ecx+0x14]). On 16:9 that stretches the HUD wide; we constrain it to a centred
 * 4:3 rectangle. Thunk replaces those 5 bytes with a call. */
typedef HRESULT (WINAPI *PFN_BLT)(void *dst, RECT *dr, void *src, RECT *sr, DWORD fl, void *fx);

/* HUD scale: 0 = fit (full height, 4:3), N = each HUD pixel is N x N screen pixels */
static volatile int g_hud = 0;
/* HUD anchoring: 1 = pieces pinned to their screen sides, 0 = one centred block */
static volatile int g_hud_edges = 1;

/* Edge-anchored layout. Column splits sit in the gaps between HUD elements seen in
 * the 320-wide overlay: portraits x<88, start lights 88..230, lap counter and timer
 * x>=230 (lap top half, timer bottom half). */
#define HUD_SPLIT_L 88
/* Knockout and Team Play (race modes 1, 3) draw the portraits further right: their weapon icons
   reach x 95 / 107 and were cut at 88, the other half landing mid-screen. Past the start lights
   (0x634f28 set while they show, from x 96) nothing else is drawn left of 114 (pause menu). */
static int hud_split_l(void)
{
    int mode = *(volatile int *)0x00634C20;
    return (mode == 1 || mode == 3) && *(volatile int *)0x00634F28 == 0 ? 112 : HUD_SPLIT_L;
}
#define HUD_SPLIT_R 230

static HRESULT hud_piece(PFN_BLT blt, void *dst, const RECT *dr, void *src, const RECT *sr,
                         DWORD fl, void *fx, double sx, double sy,
                         int x0, int y0, int x1, int y1, int ax, int ay)
{
    /* ax/ay: 0 = start edge, 1 = centre, 2 = end edge */
    RECT s, d;
    LONG w = dr->right - dr->left, h = dr->bottom - dr->top;
    LONG pw = (LONG)((x1 - x0) * sx + 0.5), ph = (LONG)((y1 - y0) * sy + 0.5);
    LONG dx, dy;
    if (x1 <= x0 || y1 <= y0) return 0;
    SetRect(&s, sr->left + x0, sr->top + y0, sr->left + x1, sr->top + y1);
    if (ax == 0) dx = 0;
    else if (ax == 2) dx = w - pw;
    else dx = (LONG)(w / 2.0 + (x0 - (sr->right - sr->left) / 2.0) * sx + 0.5);  /* keep x=160 at centre */
    if (ay == 0) dy = 0;
    else if (ay == 2) dy = h - ph;
    else dy = (h - ph) / 2;
    SetRect(&d, dr->left + dx, dr->top + dy, dr->left + dx + pw, dr->top + dy + ph);
    return blt(dst, &d, src, &s, fl, fx);
}

static void debugmenu_overlay(void *backbuf);   /* debugmenu.h */
static HRESULT WINAPI hud_blt_inner(void *dst, RECT *dr, void *src, RECT *sr, DWORD fl, void *fx);

/* HUD overlay -> back buffer, then the debug menu on top (races only) */
static void vr_hud_capture(void *src, RECT *sr);   /* vrexport.h */
static HRESULT WINAPI hud_blt_hook(void *dst, RECT *dr, void *src, RECT *sr, DWORD fl, void *fx)
{
    HRESULT hr;
    vr_hud_capture(src, sr);
    hr = hud_blt_inner(dst, dr, src, sr, fl, fx);
    debugmenu_overlay(dst);
    return hr;
}

/* The same overlay blit also shows the race loading screen (track picture, lap record, the
   starter). That one is an opaque full picture laid out for 4:3, the HUD is mostly colour key:
   sample the overlay and treat it as a picture when most of it is opaque. */
static int hud_is_fullscreen(void *src, const RECT *sr)
{
    typedef HRESULT (WINAPI *PFN_LOCK)(void *, RECT *, void *, DWORD, HANDLE);
    typedef HRESULT (WINAPI *PFN_UNLOCK)(void *, void *);
    typedef HRESULT (WINAPI *PFN_GETCK)(void *, DWORD, DWORD *);
    void **vt = *(void ***)src;
    BYTE desc[0x6C];
    DWORD ck[2] = { 0, 0 };
    int x, y, opaque = 0, total = 0;
    memset(desc, 0, sizeof desc);
    *(DWORD *)desc = sizeof desc;
    if (((PFN_GETCK)vt[16])(src, 8 /* DDCKEY_SRCBLT */, ck) != 0) ck[0] = 0;
    if (((PFN_LOCK)vt[25])(src, NULL, desc, 1 /* DDLOCK_WAIT */, NULL) != 0) return 0;
    {
        BYTE *bits = *(BYTE **)(desc + 0x24);
        LONG pitch = *(LONG *)(desc + 0x10);
        DWORD bpp = *(DWORD *)(desc + 0x54);
        if (bits && (bpp == 8 || bpp == 16))
            for (y = sr->top + 4; y < sr->bottom; y += 12)
                for (x = sr->left + 4; x < sr->right; x += 12) {
                    DWORD v = bpp == 8 ? bits[y * pitch + x] : ((WORD *)(bits + y * pitch))[x];
                    total++;
                    if (v != ck[0]) opaque++;
                }
    }
    ((PFN_UNLOCK)vt[32])(src, NULL);
    return total > 0 && opaque * 10 > total * 7;
}

/* The race loading screen is laid out for 320x200, which a CRT stretched to 4:3: the layout
   (positions) is right stretched that way, but the pieces themselves (text lines, portrait,
   the starter) then look taller than on the 320x240 menus. Find each piece (a group of
   non colour-key pixels) and draw it with square pixels, centred where the stretched layout
   puts it. Returns -1 when the overlay is not the expected 320x200 layout. */
static int hud_intro_blit(PFN_BLT blt, void *dst, const RECT *r, void *src, const RECT *sr, DWORD fl, void *fx)
{
    typedef HRESULT (WINAPI *PFN_LOCK)(void *, RECT *, void *, DWORD, HANDLE);
    typedef HRESULT (WINAPI *PFN_UNLOCK)(void *, void *);
    typedef HRESULT (WINAPI *PFN_GETCK)(void *, DWORD, DWORD *);
    enum { CW = 4, CH = 4, GW = 80, GH = 60, MAXB = 48 };
    static short lab[GH][GW];
    static int stk[GW * GH];
    RECT box[MAXB];
    void **vt = *(void ***)src;
    BYTE desc[0x6C];
    DWORD ck[2] = { 0, 0 };
    int nb = 0, x, y, i, sh = sr->bottom - sr->top, gh = (sh + CH - 1) / CH;
    double sx, sy;
    /* the layout is for 200 rows, but a piece (the starter's feet) can reach below row 200 */
    if (sr->right - sr->left != 320 || sh < 200 || sh > 240) return -1;
    memset(desc, 0, sizeof desc);
    *(DWORD *)desc = sizeof desc;
    if (((PFN_GETCK)vt[16])(src, 8 /* DDCKEY_SRCBLT */, ck) != 0) ck[0] = 0;
    if (((PFN_LOCK)vt[25])(src, NULL, desc, 1 /* DDLOCK_WAIT */, NULL) != 0) return -1;
    {
        BYTE *bits = *(BYTE **)(desc + 0x24);
        LONG pitch = *(LONG *)(desc + 0x10);
        DWORD bpp = *(DWORD *)(desc + 0x54);
#define PX(px, py) (bpp == 8 ? (DWORD)bits[(sr->top + (py)) * pitch + sr->left + (px)] \
                             : (DWORD)((WORD *)(bits + (sr->top + (py)) * pitch))[sr->left + (px)])
        DWORD surf_h = *(DWORD *)(desc + 0x08);
        if (!bits || (bpp != 8 && bpp != 16)) { ((PFN_UNLOCK)vt[32])(src, NULL); return -1; }
        /* the blit may stop at row 200 while a piece (the starter's feet) is drawn below
           that: look at the whole surface (up to 240 rows) */
        if ((LONG)surf_h - sr->top > sh) {
            sh = min((int)surf_h - (int)sr->top, 240);
            gh = (sh + CH - 1) / CH;
        }
        /* occupancy per 4x4 cell (0 = empty, -1 = occupied, unlabelled) */
        for (y = 0; y < gh; y++)
            for (x = 0; x < GW; x++) {
                int px, py, occ = 0;
                for (py = y * CH; py < y * CH + CH && py < sh && !occ; py++)
                    for (px = x * CW; px < x * CW + CW; px++)
                        if (PX(px, py) != ck[0]) { occ = 1; break; }
                lab[y][x] = occ ? -1 : 0;
            }
        /* group cells; a one-cell gap across still joins (spaces between words) */
        for (y = 0; y < gh; y++)
            for (x = 0; x < GW; x++) {
                int sp = 0, id;
                if (lab[y][x] != -1) continue;
                if (nb == MAXB) break;
                id = ++nb;
                SetRect(&box[id - 1], 320, sh, 0, 0);
                lab[y][x] = (short)id; stk[sp++] = y * GW + x;
                while (sp) {
                    int c = stk[--sp], cx = c % GW, cy = c / GW, dx, dy;
                    for (dy = -1; dy <= 1; dy++)
                        for (dx = -2; dx <= 2; dx++) {
                            int nx = cx + dx, ny = cy + dy;
                            if (nx < 0 || ny < 0 || nx >= GW || ny >= gh || lab[ny][nx] != -1) continue;
                            lab[ny][nx] = (short)id; stk[sp++] = ny * GW + nx;
                        }
                }
            }
        /* exact pixel bounds of each group */
        for (y = 0; y < sh; y++)
            for (x = 0; x < 320; x++) {
                int id = lab[y / CH][x / CW];
                RECT *b;
                if (id <= 0 || PX(x, y) == ck[0]) continue;
                b = &box[id - 1];
                if (x < b->left) b->left = x;
                if (x + 1 > b->right) b->right = x + 1;
                if (y < b->top) b->top = y;
                if (y + 1 > b->bottom) b->bottom = y + 1;
            }
#undef PX
    }
    ((PFN_UNLOCK)vt[32])(src, NULL);
    if (GetEnvironmentVariableA("MMCDA_INTROSHOT", NULL, 0)) {
        static DWORD last;
        if (GetTickCount() - last > 5000) {
            last = GetTickCount();
            log_msg("intro overlay: sr %ld,%ld-%ld,%ld, scan %d rows, hires %d, %d pieces", sr->left, sr->top, sr->right,
                    sr->bottom, sh, *(volatile short *)0x006302BC, nb);
            for (i = 0; i < nb; i++) log_msg("  piece %d: %ld,%ld-%ld,%ld", i, box[i].left, box[i].top, box[i].right, box[i].bottom);
        }
    }
    sx = (r->right - r->left) / 320.0;
    sy = (r->bottom - r->top) / 200.0;
    for (i = 0; i < nb; i++) {
        RECT s = box[i], d;
        double cy, dh;
        if (s.right <= s.left || s.bottom <= s.top || s.top >= 200) continue;   /* nothing starts below the layout */
        cy = r->top + (s.top + s.bottom) / 2.0 * sy;
        dh = (s.bottom - s.top) * sx;                    /* square pixels */
        d.left = r->left + (LONG)(s.left * sx + 0.5);
        d.right = r->left + (LONG)(s.right * sx + 0.5);
        d.top = (LONG)(cy - dh / 2 + 0.5);
        d.bottom = d.top + (LONG)(dh + 0.5);
        /* a piece cut by the screen edge (the starter's feet at the bottom) stays on that edge */
        if (s.bottom >= sh) OffsetRect(&d, 0, r->bottom - d.bottom);
        else if (s.top <= 0) OffsetRect(&d, 0, r->top - d.top);
        if (d.top < r->top) OffsetRect(&d, 0, r->top - d.top);
        if (d.bottom > r->bottom) OffsetRect(&d, 0, r->bottom - d.bottom);
        OffsetRect(&s, sr->left, sr->top);
        blt(dst, &d, src, &s, fl, fx);
    }
    return 0;
}

/* widescreen: the centred 4:3 rectangle (as for the overlay below) */
static int hud_intro_fit(RECT *r)
{
    LONG w = r->right - r->left, h = r->bottom - r->top;
    if (h <= 0) return 0;
    if (w * 10 > h * 17) { r->left += (w - h * 4 / 3) / 2; r->right = r->left + h * 4 / 3; }
    return 1;
}

static HRESULT WINAPI hud_blt_inner(void *dst, RECT *dr, void *src, RECT *sr, DWORD fl, void *fx)
{
    PFN_BLT blt = (PFN_BLT)(*(void ***)dst)[5];
    RECT r = *dr;

    /* the race loading screen comes through the same overlay blit: draw it whole (centred
       4:3, below), not split into the edge-anchored HUD columns */
    if (g_hud_edges && sr && g_disp_w > 0 && g_disp_h > 0 && !RACE_INTRO && !hud_is_fullscreen(src, sr)) {
        LONG w = r.right - r.left, h = r.bottom - r.top;
        int sw = sr->right - sr->left, sh = sr->bottom - sr->top;
        double bx = (double)g_mode_w / g_disp_w, by = (double)g_mode_h / g_disp_h;
        double k = g_hud > 0 ? g_hud : (double)g_disp_h / sh;   /* screen px per HUD px */
        /* never larger than the picture: a fixed scale ([hud] scale) in a small window, or full
           height in a window narrower than the HUD (portrait), shrinks to what fits */
        if (k * sh > g_disp_h) k = (double)g_disp_h / sh;
        if (k * sw > g_disp_w) k = (double)g_disp_w / sw;
        double sx = k * bx, sy = k * by;
        if (sw == 320 && sh > 0 && sh * sy <= h + 0.5 && sw * sx <= w + 0.5) {
            HRESULT hr;
            /* the game lays the HUD out for 200 rows unless its hi-res flag (0x6302BC) is set;
               the overlay can still be 240 (six cars draw portraits below 200), so the
               timer column ends at row 200 there */
            int rb = (*(volatile short *)0x006302BC == 0 && sh > 200) ? 200 : sh;
            hr = hud_piece(blt, dst, &r, src, sr, fl, fx, sx, sy, 0, 0, hud_split_l(), sh, 0, 1);
            if (hr == 0) hr = hud_piece(blt, dst, &r, src, sr, fl, fx, sx, sy, hud_split_l(), 0, HUD_SPLIT_R, rb, 1, 0);
            if (hr == 0) hr = hud_piece(blt, dst, &r, src, sr, fl, fx, sx, sy, HUD_SPLIT_R, 0, sw, rb / 2, 2, 0);
            if (hr == 0) hr = hud_piece(blt, dst, &r, src, sr, fl, fx, sx, sy, HUD_SPLIT_R, rb / 2, sw, rb, 2, 2);
            return hr;
        }
    }
    LONG w = r.right - r.left, h = r.bottom - r.top;
    int n = RACE_INTRO ? 0 : g_hud;   /* the loading screen always fills the 4:3 height, as on a CRT */
    if (n > 0 && sr && g_disp_w > 0 && g_disp_h > 0) {
        /* back-buffer pixels per screen pixel, so the HUD lands on exact screen pixels */
        double bx = (double)g_mode_w / g_disp_w, by = (double)g_mode_h / g_disp_h;
        LONG hw = (LONG)((sr->right - sr->left) * n * bx + 0.5);
        LONG hh = (LONG)((sr->bottom - sr->top) * n * by + 0.5);
        if (hw > w || hh > h) n = 0;              /* too big for this mode: fall back to fit */
        else {
            r.left += (w - hw) / 2; r.right = r.left + hw;
            r.top += (h - hh) / 2;  r.bottom = r.top + hh;
        }
    }
    if (RACE_INTRO && sr && hud_intro_fit(&r) && hud_intro_blit(blt, dst, &r, src, sr, fl, fx) == 0) return 0;
    if (RACE_INTRO && sr && *(volatile short *)0x006302BC == 0 && sr->bottom - sr->top > 200) {
        /* the race loading screen is laid out for a 200-line screen (320x200, which the CRT
           stretched to 4:3): show the overlay's top 200 rows over the whole height */
        static RECT s200;
        s200 = *sr;
        s200.bottom = s200.top + 200;
        sr = &s200;
    }
    if (n == 0 && h > 0 && w * 10 > h * 17) {    /* fit, widescreen: centred 4:3 */
        LONG hw = h * 4 / 3;
        r.left += (w - hw) / 2;
        r.right = r.left + hw;
    }
    return blt(dst, &r, src, sr, fl, fx);
}

/* 0x4075b0 clips the overlay sprites to 200 rows unless the hi-res flag 0x6302BC is set
   (0x40765f: mov si, [0x6302BC]). The race loading screen's starter stands at the bottom
   and his feet are below row 200: give the loading screen 240 rows, as later races get. */
static int __cdecl overlay_rows_flag(void)
{
    return *(volatile short *)0x006302BC != 0 || RACE_INTRO;
}

static __declspec(naked) void overlay_rows_thunk(void)
{
    __asm {
        push eax
        push ecx
        push edx
        call overlay_rows_flag
        mov esi, eax            ; esi = flag (the game does neg si / sbb esi,esi next)
        pop edx
        pop ecx
        pop eax
        ret
    }
}

static __declspec(naked) void hud_blt_thunk(void)
{
    __asm {
        pop ecx                 ; return address (0x407f2a)
        push edx                ; dest rect
        push eax                ; dest surface (this)
        push ecx                ; return address back on top
        jmp hud_blt_hook        ; stdcall, pops 6 args, returns to 0x407f2a
    }
}

/* ---- camera zoom ------------------------------------------------------------------
 * The race camera height is the float at 0x44d3bc (56.0); its pull-back distance
 * is height * 0x4889b4 and its look vector scales with it, so raising the height
 * dollies the camera out along its view line. PageDown = zoom out, PageUp = zoom in,
 * Home = original. Saved in mmcda.ini. The per-frame far clip (0x4032f5, 1024) is
 * raised so a higher camera does not clip the track. */
#define CAM_HEIGHT (*(volatile float *)0x0044D3BC)
static float g_zoom = 1.3f;
static void apply_far_clip(void);

static void save_zoom(void)
{
    char path[MAX_PATH], v[32];
    snprintf(path, sizeof path, "%smmcda.ini", g_home);
    snprintf(v, sizeof v, "%.3f", g_zoom);
    WritePrivateProfileStringA("camera", "zoom", v, path);
    if (g_hud) snprintf(v, sizeof v, "%d", g_hud); else strcpy(v, "fit");
    WritePrivateProfileStringA("hud", "scale", v, path);
    WritePrivateProfileStringA("hud", "anchor", g_hud_edges ? "edges" : "center", path);
}

/* F10 "Save settings" only (not the zoom's auto-save, which would also store test overrides) */
static void save_render_options(void)
{
    char path[MAX_PATH];
    snprintf(path, sizeof path, "%smmcda.ini", g_home);
    WritePrivateProfileStringA("render", "filter", g_vr_filter ? "smooth" : "sharp", path);
    WritePrivateProfileStringA("render", "fog", g_fog_on ? "on" : "off", path);
}

static void vr_subclass(HWND wnd);   /* vrexport.h */
static DWORD WINAPI zoom_thread(LPVOID p)
{
    int dirty = 0, end_was_down = 0, ins_was_down = 0;
    HWND last_fg = NULL;
    int was_iconic = 0;
    for (;;) {
        HWND wnd = *(HWND *)0x006172A8, fg;
        int changed = 0, end_down, ins_down, iconic;
        Sleep(30);
        /* seamless-transition safety net */
        if (g_transition && GetTickCount() - g_trans_start > 10000) {
            ui_hide_cover();
            log_msg("transition: timeout");
        }
        if (!wnd) continue;
        vr_subclass(wnd);
        /* keep the black side panels directly behind the game */
        fg = GetForegroundWindow();
        iconic = IsIconic(wnd);
        if (fg == g_back && g_back) { SetForegroundWindow(wnd); fg = wnd; }
        if ((fg == wnd) != (last_fg == wnd) || iconic != was_iconic) ui_restack_backdrop();
        last_fg = fg; was_iconic = iconic;
        if (fg != wnd) continue;
        /* Insert: toggle HUD pieces pinned to screen sides vs one centred block */
        ins_down = (GetAsyncKeyState(VK_INSERT) & 0x8000) != 0;
        if (ins_down && !ins_was_down) {
            g_hud_edges = !g_hud_edges;
            log_msg("hud anchor %s", g_hud_edges ? "edges" : "center");
            save_zoom();
        }
        ins_was_down = ins_down;
        {   /* F8: toggle the overview camera (whole level from above) */
            static int f8_was_down;
            int f8_down = (GetAsyncKeyState(VK_F8) & 0x8000) != 0;
            debugmenu_poll();
            if (f8_down && !f8_was_down) {
                g_overview = !g_overview;
                g_cam_mode = g_overview ? 1 : 0;
                log_msg("overview camera %s", g_overview ? "on" : "off");
            }
            f8_was_down = f8_down;
        }
        /* End: cycle HUD scale fit -> 1 -> 2 -> ... -> largest that fits -> fit */
        end_down = (GetAsyncKeyState(VK_END) & 0x8000) != 0;
        if (end_down && !end_was_down) {
            int maxn = 0;
            if (g_disp_h > 0) maxn = min(g_disp_w / 320, g_disp_h / 240);
            if (maxn < 1) maxn = 1;
            g_hud = (g_hud >= maxn) ? 0 : g_hud + 1;
            log_msg("hud scale %s%d", g_hud ? "x" : "fit ", g_hud);
            save_zoom();
        }
        end_was_down = end_down;
        if (GetAsyncKeyState(VK_NEXT) & 0x8000) { g_zoom *= 1.015f; changed = 1; }
        if (GetAsyncKeyState(VK_PRIOR) & 0x8000) { g_zoom /= 1.015f; changed = 1; }
        if (GetAsyncKeyState(VK_HOME) & 0x8000) { g_zoom = 1.0f; changed = 1; }
        if (changed) {
            if (g_zoom < 0.6f) g_zoom = 0.6f;
            if (g_zoom > 3.0f) g_zoom = 3.0f;
            CAM_HEIGHT = 56.0f * g_zoom;
            apply_far_clip();
            dirty = 1;
        } else if (dirty) {
            save_zoom();
            log_msg("camera zoom %.3f", g_zoom);
            dirty = 0;
        }
    }
}

/* Far clip follows the zoom: 1024 (the original) up to zoom 1, then 1024*zoom.
   A big fixed far plane wastes 16-bit depth precision and makes coplanar track
   decals z-fight (flicker). The immediate at 0x4032F5 is left writable. */
static void apply_far_clip(void)
{
    BYTE *site = (BYTE *)0x004032F5;
    float f = g_zoom > 1.0f ? 1024.0f * g_zoom : 1024.0f;
    if (site[0] == 0x68) *(float *)(site + 1) = f;
}

static void install_camera(void)
{
    static const BYTE back_expect[5] = { 0x68, 0x00, 0x00, 0x80, 0x44 };   /* push 1024.0f */
    static const BYTE blt_expect[5]  = { 0x52, 0x50, 0xFF, 0x51, 0x14 };
    char path[MAX_PATH], v[32];
    BYTE *site;
    DWORD old;

    snprintf(path, sizeof path, "%smmcda.ini", g_home);
    GetPrivateProfileStringA("camera", "zoom", "1.3", v, sizeof v, path);
    g_zoom = (float)atof(v);
    if (g_zoom < 0.6f || g_zoom > 3.0f) g_zoom = 1.3f;
    if (*(volatile float *)0x0044D3BC == 56.0f) CAM_HEIGHT = 56.0f * g_zoom;
    GetPrivateProfileStringA("hud", "scale", "fit", v, sizeof v, path);
    g_hud = atoi(v);                                 /* "fit" -> 0 */
    if (g_hud < 0 || g_hud > 16) g_hud = 0;
    GetPrivateProfileStringA("hud", "anchor", "edges", v, sizeof v, path);
    g_hud_edges = lstrcmpiA(v, "center") != 0;

    site = (BYTE *)0x004032F5;
    if (memcmp(site, back_expect, 5) == 0) {
        VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old);
        apply_far_clip();                         /* page stays RWX for later updates */
    }
    site = (BYTE *)0x0040765F;
    if (memcmp(site, "\x66\x8B\x35\xBC\x02\x63\x00", 7) == 0) {
        VirtualProtect(site, 7, PAGE_EXECUTE_READWRITE, &old);
        site[0] = 0xE8;
        *(INT32 *)(site + 1) = (INT32)((BYTE *)overlay_rows_thunk - (site + 5));
        site[5] = 0x90; site[6] = 0x90;
        VirtualProtect(site, 7, old, &old);
        FlushInstructionCache(GetCurrentProcess(), site, 7);
    }
    site = (BYTE *)0x00407F25;
    if (memcmp(site, blt_expect, 5) == 0) {
        VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old);
        site[0] = 0xE8;
        *(INT32 *)(site + 1) = (INT32)((BYTE *)hud_blt_thunk - (site + 5));
        VirtualProtect(site, 5, old, &old);
        FlushInstructionCache(GetCurrentProcess(), site, 5);
        log_msg("hud blit hook installed");
    }
    CloseHandle(CreateThread(NULL, 0, zoom_thread, NULL, 0, NULL));
    log_msg("camera zoom %.3f (PageDown out, PageUp in, Home reset)", g_zoom);
}

/* ---- window follows display mode -------------------------------------------
 * 0x4052c0 (cdecl, w, h, bpp) is the game's SetDisplayMode wrapper. Under dgVoodoo
 * the "fullscreen" mode is shown in a window, but the game never resizes that window
 * (a real mode switch would have), so a new mode got squeezed into the old window.
 * We replace the function: same globals + IDirectDraw::SetDisplayMode, then size
 * the client area to the mode's aspect, about 90% of the work area, centred.
 */
static void install_fov_hook(void);
static int patch_jmp(BYTE *site, const BYTE *expect, size_t n, void *target);
#define G_I32(a)  (*(volatile int *)(a))
#define GAME_HWND (*(HWND *)0x006172A8)

/* ---- UI thread: black side panels + freeze-frame cover -----------------------------
 * dgVoodoo stretches the game to the whole client area, so for 4:3 modes (the 2D menu)
 * the game window is sized to the mode's aspect, centred, and a black "backdrop"
 * window fills the rest of the monitor behind it.
 * Every display-mode change tears down and rebuilds DirectDraw/D3DRM, which shows as
 * a black flash. When teardown starts we screenshot the monitor into a click-through
 * topmost "cover" window and remove it after the new mode has presented a few frames.
 * These windows live on their own thread so they paint while the game thread loads. */
static HBITMAP g_cover_bmp;
static RECT g_cover_rect;
static volatile int g_back_needed;
static RECT g_back_rect;

static LRESULT CALLBACK back_proc(HWND w, UINT m, WPARAM wp, LPARAM lp)
{
    switch (m) {
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_LBUTTONDOWN: case WM_RBUTTONDOWN:
        if (GAME_HWND) SetForegroundWindow(GAME_HWND);
        return 0;
    }
    return DefWindowProcA(w, m, wp, lp);
}

static LRESULT CALLBACK cover_proc(HWND w, UINT m, WPARAM wp, LPARAM lp)
{
    if (m == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(w, &ps), mem = CreateCompatibleDC(dc);
        HGDIOBJ old = SelectObject(mem, g_cover_bmp);
        BitBlt(dc, 0, 0, g_cover_rect.right - g_cover_rect.left,
               g_cover_rect.bottom - g_cover_rect.top, mem, 0, 0, SRCCOPY);
        SelectObject(mem, old); DeleteDC(mem);
        EndPaint(w, &ps);
        return 0;
    }
    if (m == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (m == WM_ERASEBKGND) return 1;
    return DefWindowProcA(w, m, wp, lp);
}

static DWORD WINAPI ui_thread(LPVOID ready)
{
    WNDCLASSA wc = {0};
    MSG msg;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.hCursor = LoadCursorA(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpfnWndProc = back_proc; wc.lpszClassName = "MMCDA_Backdrop";
    RegisterClassA(&wc);
    wc.lpfnWndProc = cover_proc; wc.lpszClassName = "MMCDA_Cover";
    RegisterClassA(&wc);
    g_back = CreateWindowExA(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, "MMCDA_Backdrop", "", WS_POPUP,
                             0, 0, 1, 1, NULL, NULL, wc.hInstance, NULL);
    g_cover = CreateWindowExA(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE |
                              WS_EX_TRANSPARENT | WS_EX_LAYERED, "MMCDA_Cover", "", WS_POPUP,
                              0, 0, 1, 1, NULL, NULL, wc.hInstance, NULL);
    SetLayeredWindowAttributes(g_cover, 0, 255, LWA_ALPHA);
    SetEvent((HANDLE)ready);
    while (GetMessageA(&msg, NULL, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageA(&msg); }
    return 0;
}

/* While the game has focus, it and its backdrop are topmost, so they cover the taskbar
 * even when the game window itself is narrower than the monitor (4:3 menu). When
 * focus moves elsewhere they drop back to normal so other apps come in front. */
static void ui_restack_backdrop(void)
{
    HWND game = GAME_HWND;
    int active, iconic;
    if (!game) return;
    if (GetEnvironmentVariableA("MMCDA_WINDOWED", NULL, 0)) return;
    if (wm_windowed()) return;   /* Vulkan window: an ordinary window, never topmost */
    iconic = IsIconic(game);
    active = !iconic && GetForegroundWindow() == game;
    /* synchronous when called on the game's own thread (mode switches), so the
       freeze-frame below is guaranteed to end up above it */
    SetWindowPos(game, active ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE |
                 (GetWindowThreadProcessId(game, NULL) == GetCurrentThreadId() ? 0 : SWP_ASYNCWINDOWPOS));
    if (g_transition && g_cover && IsWindowVisible(g_cover))
        SetWindowPos(g_cover, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    if (!g_back) return;
    if (g_back_needed && !iconic)
        SetWindowPos(g_back, game, g_back_rect.left, g_back_rect.top,
                     g_back_rect.right - g_back_rect.left, g_back_rect.bottom - g_back_rect.top,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_ASYNCWINDOWPOS);
    else
        ShowWindowAsync(g_back, SW_HIDE);
}

static void ui_show_cover(void)
{
    HWND game = GAME_HWND;
    MONITORINFO mi = { sizeof mi };
    HDC scr, mem;
    if (!g_cover || !game || !IsWindowVisible(game) || IsIconic(game) || GetForegroundWindow() != game)
        return;
    GetMonitorInfoA(MonitorFromWindow(game, MONITOR_DEFAULTTONEAREST), &mi);
    g_cover_rect = mi.rcMonitor;
    if (wm_windowed()) GetWindowRect(game, &g_cover_rect);   /* windowed: freeze just the window */
    scr = GetDC(NULL); mem = CreateCompatibleDC(scr);
    if (g_cover_bmp) DeleteObject(g_cover_bmp);
    g_cover_bmp = CreateCompatibleBitmap(scr, g_cover_rect.right - g_cover_rect.left,
                                         g_cover_rect.bottom - g_cover_rect.top);
    SelectObject(mem, g_cover_bmp);
    BitBlt(mem, 0, 0, g_cover_rect.right - g_cover_rect.left, g_cover_rect.bottom - g_cover_rect.top,
           scr, g_cover_rect.left, g_cover_rect.top, SRCCOPY);
    DeleteDC(mem); ReleaseDC(NULL, scr);
    InvalidateRect(g_cover, NULL, FALSE);
    SetWindowPos(g_cover, HWND_TOPMOST, g_cover_rect.left, g_cover_rect.top,
                 g_cover_rect.right - g_cover_rect.left, g_cover_rect.bottom - g_cover_rect.top,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
    UpdateWindow(g_cover);
}

static void ui_hide_cover(void)
{
    if (g_cover) ShowWindowAsync(g_cover, SW_HIDE);
    InterlockedExchange(&g_transition, 0);
}
#define G_I16(a)  (*(volatile short *)(a))
typedef HRESULT (WINAPI *PFN_SETMODE)(void *dd, DWORD w, DWORD h, DWORD bpp);

static void wm_on_mode(int w, int h);   /* winmode.h */
static int wm_windowed(void);
static void fit_window(int w, int h)
{
    HWND wnd = *(HWND *)0x006172A8;
    MONITORINFO mi = { sizeof mi };
    RECT rc;
    DWORD style, exstyle;
    double s, aw, ah;
    if (!wnd || w <= 0 || h <= 0) return;
    g_mode_w = w; g_mode_h = h;
    if (g_render_vulkan) { wm_on_mode(w, h); return; }   /* winmode.h: fullscreen / window as the player set it */
    if (w * 5 == h * 8) h = w * 3 / 4;   /* 320x200 / 640x400: CRT showed these at 4:3 */
    GetMonitorInfoA(MonitorFromWindow(wnd, MONITOR_DEFAULTTONEAREST), &mi);
    {   /* image size on screen when the client is the whole monitor (borderless) */
        double mw = mi.rcMonitor.right - mi.rcMonitor.left, mh = mi.rcMonitor.bottom - mi.rcMonitor.top;
        double k = min(mw / w, mh / h);
        g_disp_w = (int)(w * k); g_disp_h = (int)(h * k);
    }

    /* Default: borderless fullscreen at the monitor's current Windows resolution.
       dgVoodoo (windowed, ScalingMode=stretched_ar) scales the game into it,
       keeping aspect. MMCDA_WINDOWED=1 keeps the captioned window instead. */
    {
        char v[2];
        if (!GetEnvironmentVariableA("MMCDA_WINDOWED", v, sizeof v)) {
            /* game window at the mode's aspect, centred; black backdrop behind it */
            RECT m = mi.rcMonitor, g;
            LONG gw = g_disp_w, gh = g_disp_h;
            SetRect(&g, m.left + ((m.right - m.left) - gw) / 2, m.top + ((m.bottom - m.top) - gh) / 2, 0, 0);
            g.right = g.left + gw; g.bottom = g.top + gh;
            style = (GetWindowLongA(wnd, GWL_STYLE) & ~(WS_OVERLAPPEDWINDOW | WS_DLGFRAME | WS_BORDER))
                    | WS_POPUP | WS_VISIBLE;
            G_I32(0x00617640) = 1;
            SetWindowLongA(wnd, GWL_STYLE, style);
            SetWindowPos(wnd, HWND_TOP, g.left, g.top, gw, gh, SWP_FRAMECHANGED | SWP_NOACTIVATE);
            G_I32(0x00617640) = 0;
            g_back_rect = m;
            g_back_needed = (gw < m.right - m.left - 1) || (gh < m.bottom - m.top - 1);
            ui_restack_backdrop();
            log_msg("mode %dx%d -> borderless %ldx%ld at %ld,%ld%s", w, h, gw, gh, g.left, g.top,
                    g_back_needed ? " (black sides)" : "");
            return;
        }
    }
    aw = (mi.rcWork.right - mi.rcWork.left) * 0.9;
    ah = (mi.rcWork.bottom - mi.rcWork.top) * 0.9 - GetSystemMetrics(SM_CYCAPTION);
    s = min(aw / w, ah / h);
    SetRect(&rc, 0, 0, (int)(w * s), (int)(h * s));
    style = GetWindowLongA(wnd, GWL_STYLE);
    exstyle = GetWindowLongA(wnd, GWL_EXSTYLE);
    g_disp_w = (int)(w * s); g_disp_h = (int)(h * s);   /* windowed: image fills client */
    AdjustWindowRectEx(&rc, style, FALSE, exstyle);
    G_I32(0x00617640) = 1;   /* game's "ignore WM_SIZE while we resize" flag */
    SetWindowPos(wnd, NULL,
                 mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - (rc.right - rc.left)) / 2,
                 mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - (rc.bottom - rc.top)) / 2,
                 rc.right - rc.left, rc.bottom - rc.top, SWP_NOZORDER | SWP_NOACTIVATE);
    G_I32(0x00617640) = 0;
    log_msg("mode %dx%d -> window client %dx%d", w, h, (int)(w * s), (int)(h * s));
}

static int __cdecl set_display_mode_hook(int w, int h, int bpp)
{
    void *dd = *(void **)0x00489A18;
    HRESULT hr;
    G_I32(0x00617610) = w;
    G_I32(0x00617614) = h;
    G_I32(0x00617618) = bpp;
    G_I16(0x0062FA48) = (short)w;
    G_I16(0x0062FB08) = (short)h;
    g_loading_from_menu = (g_mode_w == 320 && w != 320);
    G_I32(0x00617640) = 1;
    hr = ((PFN_SETMODE)(*(void ***)dd)[21])(dd, w, h, bpp);   /* IDirectDraw::SetDisplayMode */
    G_I32(0x00617640) = 0;
    G_I32(0x0062FA40) = hr;
    if (hr == 0) fit_window(w, h);
    if (hr == 0) { g_loading = (w != 320 && g_loading_from_menu); g_loading_t = GetTickCount(); g_loading_presents = 0; }
    if (g_transition) InterlockedExchange(&g_trans_mode_set, 1);
    return hr == 0;
}

/* 0x4137c0: first step of every display teardown (calls the D3D device-release
 * callback). Freeze the current picture before the screen goes black. */
typedef int (__cdecl *PFN_VOIDINT)(void);
static PFN_VOIDINT g_teardown_orig;
static void log_game_stack(const char *tag)
{
    DWORD *sp = (DWORD *)_AddressOfReturnAddress();
    char line[600];
    int i, n = snprintf(line, sizeof line, "%s from:", tag);
    for (i = 0; i < 400 && n < (int)sizeof line - 12; i++)
        if (sp[i] >= 0x401000 && sp[i] < 0x43D000) n += snprintf(line + n, sizeof line - n, " %lX", sp[i]);
    log_msg("%s", line);
}

static int __cdecl teardown_hook(void)
{
    g_in_race_loop = 0;
    if (g_render_vulkan) log_game_stack("display teardown");
    interp_on_teardown();
    if (!g_transition) {
        g_trans_mode_set = 0; g_trans_presents = 0; g_trans_start = GetTickCount();
        ui_show_cover();
        if (IsWindowVisible(g_cover)) { InterlockedExchange(&g_transition, 1); log_msg("transition: frozen"); }
    }
    return g_teardown_orig();
}

/* 0x4058a0 (cdecl, flags): the game's present (Flip/Blt to primary). Once the new
 * mode has shown a few frames, drop the frozen picture. */
typedef int (__cdecl *PFN_PRESENT)(unsigned int);
static PFN_PRESENT g_present_orig;
static void vr_screen_capture(void);   /* vrexport.h */
static void pad_setup_frame(void);     /* pad.h */
static void pacediag(double t_in, double t_out);   /* after interp.h */
static int __cdecl present_hook(unsigned int f)
{
    pad_setup_frame();
    render_menu_poll();
    vr_screen_capture();
    /* The game normally copies only the regions D3DRM drew this frame (its dirty-rect
       list) to the screen. Spots where nothing is drawn (e.g. building doorways with no
       interior) then keep whatever an older frame left there, which flickers. Bit 0
       asks for a full-screen copy every frame; costs nothing on modern GPUs. */
    int r;
    if (g_intro_shown && !RACE_INTRO) {
        /* the race intro (track, lap record, the starter firing his gun) has just finished:
           keep its last frame on screen for a moment before the first race frame is shown;
           it used to flash by. [display] loadscreen = seconds (default 2.5, 0 = off). The race
           loop's limiter only waits for 33 ms since its last frame, so nothing is skipped. */
        static int hold_ms = -1;
        g_intro_shown = 0;
        if (hold_ms < 0) {
            char path[MAX_PATH], v[16];
            snprintf(path, sizeof path, "%smmcda.ini", g_home);
            GetPrivateProfileStringA("display", "loadscreen", "2.5", v, sizeof v, path);
            hold_ms = (int)(atof(v) * 1000);
            if (hold_ms < 0 || hold_ms > 10000) hold_ms = 2500;
        }
        if (g_transition) ui_hide_cover();
        log_msg("race intro: holding the last frame %d ms", hold_ms);
        if (hold_ms > 0) Sleep((DWORD)(hold_ms / g_speed));
    }
    if (GetEnvironmentVariableA("MMCDA_INPUTLOG", NULL, 0)) {   /* debug: record keys/clicks in the game window */
        static BYTE down[256];
        static const struct { int vk; const char *name; } keys[] = {
            { VK_UP, "UP" }, { VK_DOWN, "DOWN" }, { VK_LEFT, "LEFT" }, { VK_RIGHT, "RIGHT" }, { VK_RETURN, "ENTER" },
            { VK_ESCAPE, "ESC" }, { VK_SPACE, "SPACE" }, { VK_TAB, "TAB" }, { VK_LBUTTON, "LCLICK" }, { VK_RBUTTON, "RCLICK" },
            { VK_CONTROL, "CTRL" }, { VK_SHIFT, "SHIFT" }, { VK_MENU, "ALT" } };
        HWND gw = *(HWND *)0x006172A8;
        int i;
        if (GetForegroundWindow() == gw)
            for (i = 0; i < (int)(sizeof keys / sizeof keys[0]); i++) {
                int d = (GetAsyncKeyState(keys[i].vk) & 0x8000) != 0;
                if (d && !down[keys[i].vk]) {
                    POINT pt; RECT rc;
                    GetCursorPos(&pt); ScreenToClient(gw, &pt); GetClientRect(gw, &rc);
                    if (keys[i].vk == VK_LBUTTON || keys[i].vk == VK_RBUTTON)
                        log_msg("input: %s at %ld,%ld of %ldx%ld", keys[i].name, pt.x, pt.y, rc.right, rc.bottom);
                    else log_msg("input: %s", keys[i].name);
                }
                down[keys[i].vk] = (BYTE)d;
            }
    }
    if (RACE_INTRO && g_loadscreen_built && GetEnvironmentVariableA("MMCDA_INTROSHOT", NULL, 0))
        g_shot_force = 1;   /* debug: capture every intro frame (the file ends up with the last) */
    {
        double t_in = now_ms_qpc();
        r = g_present_orig(f | 1);
        pacediag(t_in, now_ms_qpc());
    }
    {   /* frame-time statistics (logged every 100 presents with MMCDA_LOG=1) */
        static LARGE_INTEGER freq, last;
        static double sum, worst, best = 1e9;
        static int n;
        LARGE_INTEGER now;
        if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&now);
        g_last_present_ms = now.QuadPart * 1000.0 / freq.QuadPart;
        if (last.QuadPart) {
            double ms = (now.QuadPart - last.QuadPart) * 1000.0 / freq.QuadPart;
            if (ms > 3.0 && ms < 40.0)   /* vsync interval estimate (EMA) */
                g_present_dt = g_present_dt * 0.95 + ms * 0.05;
            if (ms < 250) {                         /* ignore loading pauses */
                sum += ms; n++;
                if (ms > worst) worst = ms;
                if (ms < best) best = ms;
                if (n == 100) {
                    log_msg("frames: avg %.2f ms (%.1f fps), min %.2f, max %.2f, mode %dx%d",
                            sum / n, 1000.0 * n / sum, best, worst, g_mode_w, g_mode_h);
                    sum = 0; n = 0; worst = 0; best = 1e9;
                }
            }
        }
        last = now;
    }
    /* release once the new mode has presented a couple of frames: the freeze only hides
       the black gap of the mode switch, so the race loading screen (the starter firing his
       gun) plays as in the original. (It used to wait for the first 3D race frame.) */
    /* the race intro's loading screen was on screen (see the hold before the present) */
    if (RACE_INTRO && g_loadscreen_built) {
        g_intro_shown = 1;
    }
    if (g_mode_w == 320) { g_intro_shown = 0; g_loadscreen_built = 0; }
    if (g_transition && g_trans_mode_set &&
        InterlockedIncrement(&g_trans_presents) >= 2) {
        ui_hide_cover();
        log_msg("transition: released after %lu ms", GetTickCount() - g_trans_start);
    }
    return r;
}

static void *make_trampoline(const BYTE *orig, size_t n, BYTE *resume)
{
    BYTE *t = (BYTE *)VirtualAlloc(NULL, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!t) return NULL;
    memcpy(t, orig, n);
    t[n] = 0xE9;
    *(INT32 *)(t + n + 1) = (INT32)(resume - (t + n + 5));
    return t;
}

static void install_transition_hooks(void)
{
    static const BYTE td_expect[5] = { 0xA1, 0x58, 0x93, 0x54, 0x00 };          /* mov eax,[0x549358] */
    static const BYTE pr_expect[9] = { 0x55, 0x8B, 0xEC, 0x81, 0xEC, 0xC4, 0x03, 0x00, 0x00 };
    /* called under the loader lock (DllMain): start the UI thread but don't wait for it */
    HANDLE ready = CreateEventA(NULL, TRUE, FALSE, NULL);
    char v[2];
    if (GetEnvironmentVariableA("MMCDA_NOSEAMLESS", v, sizeof v)) return;
    CloseHandle(CreateThread(NULL, 0, ui_thread, ready, 0, NULL));
    if (memcmp((BYTE *)0x004137C0, td_expect, 5) == 0 && memcmp((BYTE *)0x004058A0, pr_expect, 9) == 0) {
        g_teardown_orig = (PFN_VOIDINT)make_trampoline(td_expect, 5, (BYTE *)0x004137C5);
        g_present_orig = (PFN_PRESENT)make_trampoline(pr_expect, 9, (BYTE *)0x004058A9);
        if (g_teardown_orig && g_present_orig &&
            patch_jmp((BYTE *)0x004137C0, td_expect, 5, teardown_hook) &&
            patch_jmp((BYTE *)0x004058A0, pr_expect, 9, present_hook))
            log_msg("seamless-transition hooks installed");
    } else log_msg("transition sites mismatch, skipped");
}

static int patch_jmp(BYTE *site, const BYTE *expect, size_t n, void *target)
{
    DWORD old;
    if (memcmp(site, expect, n) != 0) return 0;
    VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old);
    site[0] = 0xE9;
    *(INT32 *)(site + 1) = (INT32)((BYTE *)target - (site + 5));
    VirtualProtect(site, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, 5);
    return 1;
}

/* ---- display-mode list -------------------------------------------------------
 * 0x406a40 is the EnumDisplayModes callback (stdcall). It stores modes up to
 * 1024x768 into a fixed 50-entry table at 0x6172f0 (the buffer ends where the next
 * globals start, so the cap cannot be raised). Modern drivers / dgVoodoo report
 * every size at 8, 16 and 32 bpp, so the table filled before the larger and 16:9
 * sizes arrived. Keep the 16-bit modes the game renders in, plus 320x200x8 (its
 * built-in fallback).
 */
static HRESULT WINAPI enum_modes_hook(BYTE *desc, void *ctx)
{
    DWORD h = *(DWORD *)(desc + 0x08), w = *(DWORD *)(desc + 0x0C), bpp = *(DWORD *)(desc + 0x54);
    int n = G_I32(0x00617620);
    DWORD *slot;
    if (w > 0x400 || h > 0x300) return 1;
    if (!(bpp == 16 || (bpp == 8 && w == 320 && h == 200))) return 1;
    /* The in-game Display menu only offers 320x200/320x240/640x480/800x600, so the
       800x600 slot is reported as the widescreen mode (MMCDA_WIDE, default
       1024x576; MMCDA_WIDE=off keeps real 800x600). The real wide mode is not
       listed separately. */
    if (bpp == 16) {
        static DWORD ww, wh; static int init;
        if (!init) {
            char v[32] = "1024x576";
            GetEnvironmentVariableA("MMCDA_WIDE", v, sizeof v);
            if (sscanf(v, "%lux%lu", &ww, &wh) != 2 || ww > 0x400 || wh > 0x300) ww = wh = 0;
            init = 1;
        }
        if (ww && w == ww && h == wh) return 1;
        if (ww && w == 800 && h == 600) {
            w = ww; h = wh;
            /* 0x405160 re-selects the mode matching the remembered size right after
               enumeration; keep that match pointing at the swapped entry */
            if (G_I16(0x0062FA48) == 800 && G_I16(0x0062FB08) == 600) {
                G_I16(0x0062FA48) = (short)ww; G_I16(0x0062FB08) = (short)wh;
            }
        }
    }
    if (n >= 50) return 0;
    slot = (DWORD *)(0x006172F0 + n * 16);
    slot[0] = w; slot[1] = h; slot[2] = bpp; slot[3] = 0;
    G_I32(0x00617620) = n + 1;
    log_msg("mode offered %lux%lux%lu", w, h, bpp);
    return n + 1 != 50;
}

/* ---- texture-name buffer overflow ------------------------------------------------
 * 0x42b540 is the D3DRM load-texture callback (cdecl: name, arg, out texture). It
 * copies the name up to the first '.' into a 16-byte stack buffer with no bound
 * (it only uses the first 8 chars, i.e. 8.3 names). When D3DRM hands it a name with
 * a directory in front, the copy runs over the saved EBP/return address (crash with
 * EIP = "2D.b", EBP = "SNOW"). We pass only the base name, then run the original.
 */
typedef int (__cdecl *PFN_TEXCB)(char *name, void *arg, void *out);
static char *ts_texcb_before(const char *base);
static void ts_texcb_after(char *keyed);
static PFN_TEXCB g_texcb_orig;

static int __cdecl texture_callback_hook(char *name, void *arg, void *out)
{
    char *base = name, *p;
    if (name) {
        for (p = name; *p; p++)
            if (*p == '\\' || *p == '/' || *p == ':') base = p + 1;
        if (base != name) log_msg("texture name trimmed: %s -> %s", name, base);
    }
    {
        char *keyed = ts_texcb_before(base);             /* tracks.h: balls 9-16 see-through like 1-8 */
        int r = g_texcb_orig(base, arg, out);
        ts_texcb_after(keyed);
        if (r != 0) log_msg("texture load FAILED %d: %s", r, name ? name : "(null)");
        return r;
    }
}

static void install_texcb_hook(void)
{
    static const BYTE expect[9] = { 0x55, 0x8B, 0xEC, 0x81, 0xEC, 0x88, 0x01, 0x00, 0x00 };
    BYTE *site = (BYTE *)0x0042B540, *tramp;
    if (memcmp(site, expect, 9) != 0) { log_msg("texcb site mismatch, hook skipped"); return; }
    tramp = (BYTE *)VirtualAlloc(NULL, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!tramp) return;
    memcpy(tramp, expect, 9);                       /* push ebp; mov ebp,esp; sub esp,0x188 */
    tramp[9] = 0xE9;                                /* jmp 0x42b549 */
    *(INT32 *)(tramp + 10) = (INT32)((site + 9) - (tramp + 14));
    g_texcb_orig = (PFN_TEXCB)tramp;
    log_msg(patch_jmp(site, expect, 9, texture_callback_hook)
            ? "texture-callback hook installed" : "texcb patch failed");
}

/* ---- packed-texture lookup overflow (the real race-load crash) -------------------
 * 0x42b1f0 (cdecl, name) looks a texture up in the packed track archive. It copies
 * the whole name into a 12-byte stack buffer and compares 8 chars against archive
 * entries, so it expects a bare 8.3 base name ("SNOW2D"). Its caller decides between
 * "loose file path" and "archive name" from the flag at 0x504fb0, but this function
 * re-reads that flag, and the race loader changes it while loading; when they
 * disagree a full path ("Arctic\maps\SNOW2D.bmp") arrives and smashes the stack
 * (crash with EBP="SNOW", EIP="2D.b"). Reduce any input to the 8-char base name.
 */
typedef void *(__cdecl *PFN_PAKLOOKUP)(char *name);
static void ts_pak_before(char *base);
static void ts_pak_after(void *found);
static PFN_PAKLOOKUP g_paklookup_orig;

static void *__cdecl pak_lookup_hook(char *name)
{
    char base[16];
    const char *s = name, *p;
    int n = 0;
    for (p = name; *p; p++)
        if (*p == '\\' || *p == '/' || *p == ':') s = p + 1;
    while (s[n] && s[n] != '.' && n < 8) { base[n] = s[n]; n++; }
    base[n] = 0;
    ts_pak_before(base);                            /* tracks.h: balls 9-16 are made from ball 1 */
    {
        void *r = g_paklookup_orig(base);
        if (!r) log_msg("archive texture NOT FOUND: %s (%s)", base, name);
        ts_pak_after(r);
        return r;
    }
}

static void install_pak_hook(void)
{
    static const BYTE expect[6] = { 0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x0C };
    BYTE *site = (BYTE *)0x0042B1F0, *tramp;
    if (memcmp(site, expect, 6) != 0) { log_msg("pak site mismatch, hook skipped"); return; }
    tramp = (BYTE *)VirtualAlloc(NULL, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!tramp) return;
    memcpy(tramp, expect, 6);                       /* push ebp; mov ebp,esp; sub esp,0xc */
    tramp[6] = 0xE9;                                /* jmp 0x42b1f6 */
    *(INT32 *)(tramp + 7) = (INT32)((site + 6) - (tramp + 11));
    g_paklookup_orig = (PFN_PAKLOOKUP)tramp;
    log_msg(patch_jmp(site, expect, 6, pak_lookup_hook)
            ? "archive-lookup hook installed" : "pak patch failed");
}

static int vr_race_intro(void) { return RACE_INTRO; }
#include "render.h"
#include "interp.h"
/* debug (MMCDA_PACEDIAG): race frames that miss a vsync, with where the time went */
static void pacediag(double t_in, double t_out)
{
    static double last_out; static int nlog;
    if (!g_race_active || !GetEnvironmentVariableA("MMCDA_PACEDIAG", NULL, 0)) { last_out = 0; return; }
    if (last_out && t_out - last_out > g_present_dt * 1.5 && nlog < 200) {
        nlog++;
        log_msg("pacediag: %.2f ms frame (%s): work %.2f ms, present %.2f ms (fence %.2f, acquire %.2f, queue %.2f)", t_out - last_out,
                g_in_extra ? "in-between" : "tick", t_in - last_out, t_out - t_in, g_vk.t_fence, g_vk.t_acquire, g_vk.t_queue);
    }
    last_out = t_out;
}
#include "tiles.h"
#include "debugmenu.h"
#include "vrexport.h"
#include "steamhap.h"
#include "pad.h"
#include "sixcars.h"
#include "tracks.h"
#include "car.h"
#include "sound.h"
#include "rumble.h"
#include "sndfix.h"
#include "intro.h"
#include "winmode.h"
#include "cams.h"
#include "census.h"
static void interp_note_race(void) { g_race_seen = 1; }
static void interp_on_viewport(void *vp) { install_interp_vtables(vp); }
static void interp_on_teardown(void) { tiles_release(); interp_reset(); vr_on_teardown(); }

/* 0x4097C7: the race-start code rebuilds the front-end text list (0x410BE0) right before it
   lays out the loading screen ("Loading...", track, lap record): note that it happened */
static void __cdecl loadscreen_hook(void)
{
    ((void (__cdecl *)(void))0x00410BE0)();
    g_loadscreen_built = 1;
}

static void install_loadscreen_hook(void)
{
    static const BYTE expect[5] = { 0xE8, 0x14, 0x74, 0x00, 0x00 };   /* call 0x410BE0 */
    BYTE *site = (BYTE *)0x004097C7;
    DWORD old;
    if (memcmp(site, expect, 5) != 0) { log_msg("loading-screen site mismatch, hold disabled"); return; }
    VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old);
    *(INT32 *)(site + 1) = (INT32)((BYTE *)loadscreen_hook - (site + 5));
    VirtualProtect(site, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, 5);
}

/* debug (MMCDA_SKIP=six,camera,...): leave features out, to find which one causes a problem */
static int skip_feature(const char *name)
{
    char v[256], *p;
    size_t n = strlen(name);
    if (!GetEnvironmentVariableA("MMCDA_SKIP", v, sizeof v)) return 0;
    for (p = v; (p = strstr(p, name)) != NULL; p += n)
        if ((p == v || p[-1] == ',') && (p[n] == 0 || p[n] == ',')) { log_msg("skip: %s", name); return 1; }
    return 0;
}
#define MAYBE(name, call) do { if (!skip_feature(name)) call; } while (0)

static void install_hooks(void)
{
    install_texcb_hook();
    install_pak_hook();
    static const BYTE mode_expect[8] = { 0x55, 0x8B, 0xEC, 0x8B, 0x55, 0x10, 0x8B, 0x45 };
    static const BYTE enum_expect[8] = { 0x55, 0x8B, 0xEC, 0x8B, 0x45, 0x08, 0x8B, 0x48 };
    if ((BYTE *)GetModuleHandleA(NULL) != (BYTE *)0x400000) return;
    MAYBE("six", install_sixcars());   /* first: moves tables before other hooks copy any code */
    MAYBE("tracks", install_tracks()); /* moves the front-end object table: also before other hooks */
    MAYBE("render", install_render());
    MAYBE("winmode", install_winmode());
    if (!skip_feature("window")) {
    log_msg(patch_jmp((BYTE *)0x004052C0, mode_expect, 8, set_display_mode_hook)
            ? "window-fit hook installed" : "mode site mismatch, window-fit hook skipped");
    log_msg(patch_jmp((BYTE *)0x00406A40, enum_expect, 8, enum_modes_hook)
            ? "mode-list hook installed" : "enum site mismatch, mode-list hook skipped");
    }
    MAYBE("fov", install_fov_hook());
    MAYBE("camera", install_camera());
    MAYBE("transition", install_transition_hooks());
    MAYBE("loadscreen", install_loadscreen_hook());
    MAYBE("interp", install_interp());
    MAYBE("tiles", install_tiles());
    MAYBE("debugmenu", install_debugmenu());
    MAYBE("vrexport", install_vrexport());
    MAYBE("pad", install_pad());
    MAYBE("car", install_car());
    MAYBE("sound", install_sound());
    MAYBE("rumble", install_rumble());
    MAYBE("sndfix", install_sndfix());
    MAYBE("intro", install_intro());
    install_census();   /* last: wraps vtables the hooks above may also patch */
}

static void install_fov_hook(void)
{
    static const BYTE expect[5] = { 0x8B, 0x10, 0xFF, 0x52, 0x3C };
    BYTE *site = (BYTE *)0x0042A632;
    DWORD old;
    char buf[2];
    if (GetEnvironmentVariableA("MMCDA_NOWIDE", buf, sizeof buf)) return;
    if ((BYTE *)GetModuleHandleA(NULL) != (BYTE *)0x400000) return;
    if (memcmp(site, expect, 5) != 0) { log_msg("fov site mismatch, hook skipped"); return; }
    VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old);
    site[0] = 0xE8;  /* call rel32: stack already holds (vp, 5000.0f) for a stdcall */
    *(INT32 *)(site + 1) = (INT32)((BYTE *)viewport_setback_hook - (site + 5));
    VirtualProtect(site, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, 5);
    log_msg("fov hook installed");
}

/* Crash recorder: on a fault (memory access, bad instruction, divide...) write where it
   happened to crash.txt next to mmcda.ini, before the game dies. Some crashes only happen
   without a debugger attached and Windows did not report them, so this is the only trace.
   First-chance: a fault the code handles itself is recorded too (at most 4 per run). */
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
static LONG WINAPI crash_handler(EXCEPTION_POINTERS *ep)
{
    static volatile LONG n;
    EXCEPTION_RECORD *er = ep->ExceptionRecord;
    CONTEXT *c = ep->ContextRecord;
    DWORD code = er->ExceptionCode, *sp;
    char path[MAX_PATH];
    FILE *f;
    SYSTEMTIME t;
    int i, k;
    if (code < 0xC0000000u || code == 0xC0000374u || InterlockedIncrement(&n) > 4) return EXCEPTION_CONTINUE_SEARCH;
    snprintf(path, sizeof path, "%scrash.txt", g_home);
    if (!(f = fopen(path, "a"))) return EXCEPTION_CONTINUE_SEARCH;
    GetLocalTime(&t);
    fprintf(f, "\n%04d-%02d-%02d %02d:%02d:%02d pid %lu thread %lu: exception %08lX at ", t.wYear, t.wMonth, t.wDay,
            t.wHour, t.wMinute, t.wSecond, GetCurrentProcessId(), GetCurrentThreadId(), code);
    crash_where(f, (DWORD)(INT_PTR)er->ExceptionAddress);
    if (code == 0xC0000005u && er->NumberParameters >= 2)
        fprintf(f, ", %s of %08lX", er->ExceptionInformation[0] == 0 ? "read" : er->ExceptionInformation[0] == 8 ? "execute" : "write",
                (DWORD)er->ExceptionInformation[1]);
    fprintf(f, "\n  eax %08lX ebx %08lX ecx %08lX edx %08lX esi %08lX edi %08lX ebp %08lX esp %08lX\n  stack:",
            c->Eax, c->Ebx, c->Ecx, c->Edx, c->Esi, c->Edi, c->Ebp, c->Esp);
    sp = (DWORD *)(INT_PTR)c->Esp;
    for (i = 0, k = 0; i < 256 && k < 16; i++) {      /* return addresses in code modules */
        DWORD v;
        HMODULE m;
        if (IsBadReadPtr(sp + i, 4)) break;
        v = sp[i];
        if (v < 0x401000 || !GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                                (LPCSTR)(INT_PTR)v, &m)) continue;
        fprintf(f, "\n    [esp+%03X] ", i * 4); crash_where(f, v); k++;
    }
    fprintf(f, "\n");
    fclose(f);
    log_msg("crash: exception %08lX recorded in crash.txt", code);
    return EXCEPTION_CONTINUE_SEARCH;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID r)
{
    if (reason == DLL_PROCESS_ATTACH) {
        char *slash;
        DisableThreadLibraryCalls(inst);
        InitializeCriticalSection(&g_lock);
        InitializeCriticalSection(&g_sdl_cs);
        g_done = CreateEventA(NULL, FALSE, FALSE, NULL);
        GetModuleFileNameA(NULL, g_dir, MAX_PATH);
        if ((slash = strrchr(g_dir, '\\'))) slash[1] = 0;
        /* the launcher keeps settings/log in a folder that survives updates */
        if (GetEnvironmentVariableA("MMCDA_HOME", g_home, MAX_PATH - 2) > 0) {
            size_t n = strlen(g_home);
            if (g_home[n - 1] != '\\') { g_home[n] = '\\'; g_home[n + 1] = 0; }
        } else strcpy(g_home, g_dir);
        testaid_init();
        AddVectoredExceptionHandler(1, crash_handler);
        install_hooks();
    }
    return TRUE;
}
