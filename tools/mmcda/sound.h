/* ==== Sound through SDL3 ===============================================================
 * Included by mmcda.c after car.h (before rumble.h and sndfix.h, which call into it).
 *
 * The game plays its effects through DirectSound: one buffer per sample (0x616fb8), so a
 * sample can only sound once at a time and two cars using it cut each other off; music is
 * the fake CD of mmcda.c. Here both go into one mixer of our own, which an SDL3 audio
 * stream pulls on the sound device's clock.
 *
 * - Effects: DirectSoundCreate (import slot 0x43d034) hands the game our own IDirectSound /
 *   IDirectSoundBuffer objects, with the few methods it uses. Its code is untouched.
 * - Voices: every car has its own voice of a sample. The hooks on the game's positional
 *   calls (0x41c5d0 car, 0x41c660 car update, 0x41c6f0 / 0x41c780 objects, 0x41c810 a spot)
 *   say who a sound belongs to and where it is while the game makes the call (g_sc). The
 *   game still works out every volume and pitch itself; we add left / right.
 * - One caller restarting its own sample replaces it, as the rewound buffer did.
 * - Samples (11 and 22 kHz) are played through a windowed-sinc interpolator; volume changes
 *   are ramped, stops fade over 5 ms, and a look-ahead limiter turns the sum down while a
 *   peak lasts (more voices can sound at once than before), leaving the rest untouched.
 * - Music plays exactly as on the CD (but for one wrapped sample, see snd_music_play).
 * - Mixing is at 44.1 kHz, the music's own rate; SDL converts to the device's rate and
 *   follows the default output device when it changes.
 * - As with DirectSound, effects are silent while the game is not in front.
 * - Options > Sound > music: the page drew a volume bar but only switched the music on and
 *   off (a CD player's volume was out of its hands); it is a slider now, as for effects.
 *
 * mmcda.ini [sound] engine = sdl | dsound (the old path: DirectSound + waveOut), stereo = 1
 * (0 = all effects centred), music = 10..100 (percent, the menu's slider). If SDL cannot open a device the old path is used.
 * Testing: MMCDA_SOUND=dsound, MMCDA_MUTE=1 (silence to the device, the mixer runs),
 * MMCDA_SNDDUMP=<file.wav> (the mixer's output), MMCDA_SNDLOG=1 (every play).
 */
#define SND_RATE   44100
#define SND_TAPS   16
#define SND_PHASES 256
#define SND_CUTS   4
#define SND_VOICES 96

typedef struct snddata { LONG ref; int n, rate; float *s; } snddata;   /* mono samples */
typedef struct sndbuf {
    void **vt; LONG ref;
    WORD ch, bits; DWORD bytes, rate;
    BYTE *raw;                            /* what Lock hands out */
    snddata *d;                           /* converted on Unlock */
    LONG vol;                             /* DirectSound volume, 1/100 dB */
    int id;
} sndbuf;
typedef struct sndvoice {
    snddata *d; sndbuf *b;
    int owner;                            /* 0 none, 1.. car + 1, 0x100.. object */
    int loop, muted, dying;
    int armed;                            /* started, waiting for its first volume and pitch */
    double pos, step;
    float gain, pan;                      /* targets */
    float gl, gr;                         /* ramped */
    DWORD born;
} sndvoice;

typedef struct SDL_AudioStream SDL_AudioStream;
typedef struct { int format, channels, freq; } snd_spec;
typedef void (__cdecl *PFN_SNDCB)(void *, SDL_AudioStream *, int, int);
static struct {
    int state;                            /* 0 not tried, 1 on, -1 off */
    CRITICAL_SECTION cs;
    SDL_AudioStream *st;
    unsigned char (__cdecl *Put)(SDL_AudioStream *, const void *, int);
    sndvoice v[SND_VOICES];
    int stereo, mute, log, nbuf;
    DWORD serial, frames;
    float sfx;                            /* ramped: 0 while the game is not in front */
    struct {                              /* music */
        stb_vorbis *ogg; BYTE *mem;       /* decoded as it plays */
        short *pcm; int npcm, at;         /* or a WAV */
        int ch, rate, stopping;
        float tmp[2][256]; int have, taken;   /* decoded, not played yet */
        double frac; float last[2], next[2];
        float gl, gr;
        HWND notify; int track;
    } m;
    FILE *dump; DWORD dumped;
    int peak_voices; float peak;
    int music;                            /* percent; on or off is the game's 0x43f1fc */
    float dl[2 * 64]; int dat; float lim, want; int hold;   /* limiter */
} g_snd;
static float g_sinc[SND_CUTS][SND_PHASES + 1][SND_TAPS];
static const float k_snd_cut[SND_CUTS] = { 0.92f, 0.66f, 0.46f, 0.30f };

/* who the sound call in progress belongs to (game thread only) */
static struct { int owner, placed; float pan; } g_sc;
static float g_snd_fwd[2] = { 0, 1 };     /* cams.h: the view's heading (x, z); original: north up */

static int snd_on(void) { return g_snd.state == 1; }

static void snd_make_sinc(void)
{
    int c, p, t;
    for (c = 0; c < SND_CUTS; c++)
        for (p = 0; p <= SND_PHASES; p++) {
            double sum = 0, w[SND_TAPS];
            for (t = 0; t < SND_TAPS; t++) {
                double x = t - (SND_TAPS / 2 - 1) - (double)p / SND_PHASES, f = k_snd_cut[c], a = 3.14159265358979 * x * f;
                double win = 0.42 + 0.5 * cos(3.14159265358979 * x / (SND_TAPS / 2)) + 0.08 * cos(2 * 3.14159265358979 * x / (SND_TAPS / 2));
                if (fabs(x) >= SND_TAPS / 2) win = 0;
                w[t] = (fabs(a) < 1e-9 ? 1.0 : sin(a) / a) * win;
                sum += w[t];
            }
            for (t = 0; t < SND_TAPS; t++) g_sinc[c][p][t] = (float)(w[t] / sum);
        }
}

static void snd_data_release(snddata *d)
{
    if (d && --d->ref == 0) { free(d->s); free(d); }
}

static void snd_voice_free(sndvoice *v)
{
    snd_data_release(v->d);
    memset(v, 0, sizeof *v);
}

/* ---- mixing (SDL's audio thread, lock held) ------------------------------------------ */
static void snd_mix_voice(sndvoice *v, float *out, int n, float sfx)
{
    const snddata *d = v->d;
    const float k = 1.0f / (0.005f * SND_RATE);       /* 5 ms to a new level */
    float gain = v->dying || v->muted ? 0 : v->gain * sfx, tl = gain, tr = gain;
    int i, c = 0, len = d->n;
    if (v->pan > 0) tl *= 1 - v->pan; else tr *= 1 + v->pan;
    while (c < SND_CUTS - 1 && v->step * k_snd_cut[c] > 0.95) c++;
    for (i = 0; i < n; i++) {
        int ip = (int)v->pos, t, first = ip - (SND_TAPS / 2 - 1);
        float fp = (float)(v->pos - ip) * SND_PHASES, s = 0;
        int ph = (int)fp;
        const float *a = g_sinc[c][ph], *b = g_sinc[c][ph + 1];
        float f = fp - ph;
        if (first >= 0 && first + SND_TAPS <= len)
            for (t = 0; t < SND_TAPS; t++) s += d->s[first + t] * (a[t] + (b[t] - a[t]) * f);
        else
            for (t = 0; t < SND_TAPS; t++) {
                int j = first + t;
                if (v->loop) { j %= len; if (j < 0) j += len; }
                else if (j < 0 || j >= len) continue;
                s += d->s[j] * (a[t] + (b[t] - a[t]) * f);
            }
        v->gl += max(-k, min(k, tl - v->gl));
        v->gr += max(-k, min(k, tr - v->gr));
        out[2 * i] += s * v->gl; out[2 * i + 1] += s * v->gr;
        v->pos += v->step;
        if (v->pos >= len) {
            if (!v->loop) { snd_voice_free(v); return; }
            v->pos = fmod(v->pos, len);
        }
        if (v->dying && v->gl <= 0 && v->gr <= 0) { snd_voice_free(v); return; }
    }
}

static int snd_music_read(float o[2])     /* the next music frame at its own rate; 0 = the end */
{
    if (g_snd.m.ogg) {
        if (g_snd.m.taken >= g_snd.m.have) {
            float *p[2];
            p[0] = g_snd.m.tmp[0]; p[1] = g_snd.m.tmp[1];
            g_snd.m.have = stb_vorbis_get_samples_float(g_snd.m.ogg, 2, p, 256); g_snd.m.taken = 0;
            if (g_snd.m.have <= 0) return 0;
        }
        o[0] = g_snd.m.tmp[0][g_snd.m.taken]; o[1] = g_snd.m.tmp[g_snd.m.ch > 1][g_snd.m.taken]; g_snd.m.taken++;
        return 1;
    }
    if (g_snd.m.pcm && g_snd.m.at < g_snd.m.npcm) {
        const short *p = g_snd.m.pcm + g_snd.m.at++ * g_snd.m.ch;
        o[0] = p[0] / 32768.0f; o[1] = p[g_snd.m.ch > 1 ? 1 : 0] / 32768.0f;
        return 1;
    }
    return 0;
}

static void snd_music_close(void)
{
    if (g_snd.m.ogg) stb_vorbis_close(g_snd.m.ogg);
    free(g_snd.m.mem);
    memset(&g_snd.m, 0, sizeof g_snd.m);
}

static void snd_mix_music(float *out, int n)
{
    const float k = 1.0f / (0.010f * SND_RATE);
    DWORD vol = g_volume;
    float p = g_snd.music / 100.0f, tl = LOWORD(vol) / 65535.0f * p * p, tr = HIWORD(vol) / 65535.0f * p * p;
    int i;
    if (!g_snd.m.ogg && !g_snd.m.pcm) return;
    if (g_snd.m.stopping) tl = tr = 0;
    for (i = 0; i < n; i++) {
        float s[2];
        int end = 0;
        if (g_snd.m.rate == SND_RATE) end = !snd_music_read(s);
        else {                                        /* not a CD rip: straight-line conversion */
            g_snd.m.frac += (double)g_snd.m.rate / SND_RATE;
            while (g_snd.m.frac >= 1 && !end) {
                g_snd.m.last[0] = g_snd.m.next[0]; g_snd.m.last[1] = g_snd.m.next[1];
                end = !snd_music_read(g_snd.m.next); g_snd.m.frac -= 1;
            }
            s[0] = g_snd.m.last[0] + (g_snd.m.next[0] - g_snd.m.last[0]) * (float)g_snd.m.frac;
            s[1] = g_snd.m.last[1] + (g_snd.m.next[1] - g_snd.m.last[1]) * (float)g_snd.m.frac;
        }
        if (end) {                                    /* the track is over: tell the game, as MCI does */
            if (g_snd.m.notify && !g_snd.m.stopping) PostMessageA(g_snd.m.notify, MM_MCINOTIFY, MCI_NOTIFY_SUCCESSFUL, FAKE_CD_ID);
            snd_music_close();
            return;
        }
        g_snd.m.gl += max(-k, min(k, tl - g_snd.m.gl));
        g_snd.m.gr += max(-k, min(k, tr - g_snd.m.gr));
        out[2 * i] += s[0] * g_snd.m.gl; out[2 * i + 1] += s[1] * g_snd.m.gr;
        if (g_snd.m.stopping && g_snd.m.gl <= 0 && g_snd.m.gr <= 0) { snd_music_close(); return; }
    }
}

/* 64 samples (1.5 ms) of delay: the gain is down before a peak over 0.98 comes out, stays for
   30 ms and comes back over about 200 ms. Nothing changes below that level. */
static void snd_limit(float *io, int n)
{
    int i;
    for (i = 0; i < n; i++) {
        float l = io[2 * i], r = io[2 * i + 1], a = max(fabsf(l), fabsf(r)), need = a > 0.98f ? 0.98f / a : 1.0f;
        if (need <= g_snd.want) { g_snd.want = need; g_snd.hold = SND_RATE * 30 / 1000; }
        else if (g_snd.hold > 0) g_snd.hold--;
        else g_snd.want += (1.0f - g_snd.want) * (1.0f / (0.07f * SND_RATE));
        g_snd.lim += (g_snd.want - g_snd.lim) * (g_snd.want < g_snd.lim ? 0.10f : 0.02f);
        io[2 * i] = max(-1.0f, min(1.0f, g_snd.dl[2 * g_snd.dat] * g_snd.lim));
        io[2 * i + 1] = max(-1.0f, min(1.0f, g_snd.dl[2 * g_snd.dat + 1] * g_snd.lim));
        g_snd.dl[2 * g_snd.dat] = l; g_snd.dl[2 * g_snd.dat + 1] = r;
        g_snd.dat = (g_snd.dat + 1) % 64;
    }
}

static void snd_render(float *out, int n)
{
    HWND game = *(HWND *)0x006172A8;
    float want = !game || GetForegroundWindow() == game || g_snd.mute ? 1.0f : 0.0f, step = n / (0.03f * SND_RATE);
    int i, live = 0;
    memset(out, 0, n * 2 * sizeof(float));
    EnterCriticalSection(&g_snd.cs);
    g_snd.sfx += max(-step, min(step, want - g_snd.sfx));
    for (i = 0; i < SND_VOICES; i++) {
        sndvoice *v = &g_snd.v[i];
        if (!v->d) continue;
        if (v->armed && --v->armed > 0) continue;     /* its volume and pitch follow at once */
        live++;
        snd_mix_voice(v, out, n, g_snd.sfx);
    }
    snd_mix_music(out, n);
    g_snd.frames += n;
    if (live > g_snd.peak_voices) g_snd.peak_voices = live;
    LeaveCriticalSection(&g_snd.cs);
    for (i = 0; i < 2 * n; i++) if (fabsf(out[i]) > g_snd.peak) g_snd.peak = fabsf(out[i]);
    snd_limit(out, n);
    if (g_snd.dump) {
        short s[1024];
        for (i = 0; i < 2 * n; i++) s[i] = (short)(out[i] * 32767.0f);
        fwrite(s, 4, n, g_snd.dump); g_snd.dumped += n * 4;
        if ((g_snd.frames / n) % 64 == 0) {           /* keep the header right: the game may be ended any time */
            DWORD riff = g_snd.dumped + 36;
            fseek(g_snd.dump, 4, SEEK_SET); fwrite(&riff, 4, 1, g_snd.dump);
            fseek(g_snd.dump, 40, SEEK_SET); fwrite(&g_snd.dumped, 4, 1, g_snd.dump);
            fseek(g_snd.dump, 0, SEEK_END); fflush(g_snd.dump);
        }
    }
    if (g_snd.mute) memset(out, 0, n * 2 * sizeof(float));
}

static void __cdecl snd_pull(void *user, SDL_AudioStream *st, int need, int total)
{
    float buf[2 * 256];
    (void)user; (void)total;
    while (need > 0) {
        int n = min(256, (need + 7) / 8);
        snd_render(buf, n);
        if (!g_snd.Put(st, buf, n * 8)) return;
        need -= n * 8;
    }
}

/* ---- start-up ------------------------------------------------------------------------ */
static int snd_start(void)                /* game thread; the first sound or music call */
{
    char path[MAX_PATH], v[MAX_PATH] = "sdl";
    HMODULE dll;
    unsigned char (__cdecl *Hint)(const char *, const char *), (__cdecl *InitSub)(unsigned), (__cdecl *Resume)(SDL_AudioStream *);
    SDL_AudioStream *(__cdecl *Open)(unsigned, const snd_spec *, PFN_SNDCB, void *);
    const char *(__cdecl *Err)(void), *(__cdecl *Driver)(void);
    snd_spec sp = { 0x8120 /* SDL_AUDIO_F32LE */, 2, SND_RATE };
    if (g_snd.state) return snd_on();
    g_snd.state = -1;
    snprintf(path, sizeof path, "%smmcda.ini", g_home);
    GetPrivateProfileStringA("sound", "engine", "sdl", v, sizeof v, path);
    GetEnvironmentVariableA("MMCDA_SOUND", v, sizeof v);
    if (_stricmp(v, "sdl") != 0) { log_msg("sound: DirectSound and waveOut ([sound] engine = %s)", v); return 0; }
    g_snd.stereo = GetPrivateProfileIntA("sound", "stereo", 1, path) != 0;
    g_snd.lim = g_snd.want = 1.0f;
    g_snd.music = max(10, min(100, GetPrivateProfileIntA("sound", "music", 100, path)));
    g_snd.mute = GetEnvironmentVariableA("MMCDA_MUTE", NULL, 0) != 0;
    g_snd.log = GetEnvironmentVariableA("MMCDA_SNDLOG", NULL, 0) != 0;
    snprintf(path, sizeof path, "%sSDL3.dll", g_home);
    if (!(dll = LoadLibraryA(path)) && !(dll = LoadLibraryA("SDL3.dll"))) { log_msg("sound: SDL3.dll not found, using DirectSound"); return 0; }
    *(FARPROC *)&Hint = GetProcAddress(dll, "SDL_SetHint");
    *(FARPROC *)&InitSub = GetProcAddress(dll, "SDL_InitSubSystem");
    *(FARPROC *)&Open = GetProcAddress(dll, "SDL_OpenAudioDeviceStream");
    *(FARPROC *)&Resume = GetProcAddress(dll, "SDL_ResumeAudioStreamDevice");
    *(FARPROC *)&Err = GetProcAddress(dll, "SDL_GetError");
    *(FARPROC *)&Driver = GetProcAddress(dll, "SDL_GetCurrentAudioDriver");
    *(FARPROC *)&g_snd.Put = GetProcAddress(dll, "SDL_PutAudioStreamData");
    if (!Hint || !InitSub || !Open || !Resume || !Err || !Driver || !g_snd.Put) { log_msg("sound: SDL3.dll lacks audio functions, using DirectSound"); return 0; }
    InitializeCriticalSection(&g_snd.cs);
    snd_make_sinc();
    if (GetEnvironmentVariableA("MMCDA_SNDDUMP", v, sizeof v) && (g_snd.dump = fopen(v, "wb"))) {
        struct { char a[4]; DWORD n; char b[8]; DWORD fl; WORD f, c; DWORD r, br; WORD al, bi; char d[4]; DWORD dn; } w =
            { { 'R','I','F','F' }, 36, { 'W','A','V','E','f','m','t',' ' }, 16, 1, 2, SND_RATE, SND_RATE * 4, 4, 16, { 'd','a','t','a' }, 0 };
        fwrite(&w, 1, 44, g_snd.dump);
    }
    EnterCriticalSection(&g_sdl_cs);
    Hint("SDL_AUDIO_DEVICE_SAMPLE_FRAMES", "480");    /* 10 ms at 48 kHz */
    Hint("SDL_APP_NAME", "Motor Mash");
    if (!InitSub(0x10 /* SDL_INIT_AUDIO */) || !(g_snd.st = Open(0xFFFFFFFFu /* default output */, &sp, snd_pull, NULL))) {
        log_msg("sound: SDL could not open a device (%s), using DirectSound", Err());
        LeaveCriticalSection(&g_sdl_cs);
        return 0;
    }
    g_snd.state = 1;
    Resume(g_snd.st);
    LeaveCriticalSection(&g_sdl_cs);
    log_msg("sound: SDL3 (%s), %d Hz mixer, effects %s", Driver(), SND_RATE, g_snd.stereo ? "stereo" : "centred");
    return 1;
}

/* ---- the DirectSound objects the game gets -------------------------------------------- */
static HRESULT WINAPI ds_notimpl(void) { return E_NOTIMPL; }   /* never called by the game */

static sndvoice *snd_find(sndbuf *b, int owner)   /* the caller's newest voice of this sample */
{
    sndvoice *best = NULL;
    int i;
    for (i = 0; i < SND_VOICES; i++) {
        sndvoice *v = &g_snd.v[i];
        if (v->d && v->b == b && !v->dying && (!owner || v->owner == owner) && (!best || v->born > best->born)) best = v;
    }
    return best;
}
static void snd_kill(sndvoice *v) { if (v->armed) snd_voice_free(v); else v->dying = 1; }

static HRESULT WINAPI dsb_QI(sndbuf *b, REFIID iid, void **o) { (void)b; (void)iid; *o = NULL; return E_NOINTERFACE; }
static ULONG WINAPI dsb_AddRef(sndbuf *b) { return ++b->ref; }
static ULONG WINAPI dsb_Release(sndbuf *b)
{
    int i;
    if (--b->ref > 0) return b->ref;
    EnterCriticalSection(&g_snd.cs);
    for (i = 0; i < SND_VOICES; i++)          /* they keep the samples until they have faded */
        if (g_snd.v[i].d && g_snd.v[i].b == b) { g_snd.v[i].b = NULL; snd_kill(&g_snd.v[i]); }
    snd_data_release(b->d);
    LeaveCriticalSection(&g_snd.cs);
    free(b->raw); free(b);
    return 0;
}
static HRESULT WINAPI dsb_GetCurrentPosition(sndbuf *b, DWORD *play, DWORD *write)
{
    sndvoice *v;
    EnterCriticalSection(&g_snd.cs);
    v = snd_find(b, 0);
    if (play) *play = v ? (DWORD)v->pos * b->ch * b->bits / 8 : 0;
    if (write) *write = v ? (DWORD)v->pos * b->ch * b->bits / 8 : 0;
    LeaveCriticalSection(&g_snd.cs);
    return S_OK;
}
static HRESULT WINAPI dsb_GetVolume(sndbuf *b, LONG *vol) { *vol = b->vol; return S_OK; }
static HRESULT WINAPI dsb_GetStatus(sndbuf *b, DWORD *st)
{
    sndvoice *v;
    EnterCriticalSection(&g_snd.cs);
    v = snd_find(b, 0);
    *st = v ? (v->loop ? 5 : 1) : 0;
    LeaveCriticalSection(&g_snd.cs);
    return S_OK;
}
static HRESULT WINAPI dsb_Lock(sndbuf *b, DWORD at, DWORD n, void **p1, DWORD *n1, void **p2, DWORD *n2, DWORD fl)
{
    (void)fl;
    if (at >= b->bytes) return E_INVALIDARG;
    if (n > b->bytes) n = b->bytes;
    *p1 = b->raw + at; *n1 = min(n, b->bytes - at);
    if (p2) *p2 = *n1 < n ? b->raw : NULL;
    if (n2) *n2 = n - *n1;
    return S_OK;
}
static HRESULT WINAPI dsb_Unlock(sndbuf *b, void *p1, DWORD n1, void *p2, DWORD n2)
{
    int i, c, fr = b->bytes / (b->ch * b->bits / 8);
    snddata *d = (snddata *)calloc(1, sizeof *d);
    (void)p1; (void)n1; (void)p2; (void)n2;
    if (!d || fr <= 0 || !(d->s = (float *)malloc(fr * sizeof(float)))) { free(d); return E_OUTOFMEMORY; }
    for (i = 0; i < fr; i++) {
        float s = 0;
        for (c = 0; c < b->ch; c++)
            s += b->bits == 8 ? (b->raw[i * b->ch + c] - 128) / 128.0f : ((short *)b->raw)[i * b->ch + c] / 32768.0f;
        d->s[i] = s / b->ch;
    }
    d->ref = 1; d->n = fr; d->rate = b->rate;
    EnterCriticalSection(&g_snd.cs);
    snd_data_release(b->d); b->d = d;
    LeaveCriticalSection(&g_snd.cs);
    return S_OK;
}
static HRESULT WINAPI dsb_SetCurrentPosition(sndbuf *b, DWORD p) { (void)b; (void)p; return S_OK; }   /* Play starts anew */
static HRESULT WINAPI dsb_Play(sndbuf *b, DWORD r1, DWORD r2, DWORD fl)
{
    sndvoice *v, *slot = NULL, *old = NULL;
    int i;
    (void)r1; (void)r2;
    if (!b->d) return S_OK;                  /* the primary buffer, or no samples */
    EnterCriticalSection(&g_snd.cs);
    for (i = 0; i < SND_VOICES; i++) {
        v = &g_snd.v[i];
        if (!v->d) { if (!slot) slot = v; continue; }
        if (v->b == b && v->owner == g_sc.owner && !v->dying) snd_kill(v);   /* the same caller: start again */
        if (!v->d) { if (!slot) slot = v; continue; }
        if (!v->loop && (!old || v->born < old->born)) old = v;
    }
    if (!slot && old) { snd_voice_free(old); slot = old; }
    if (slot) {
        slot->d = b->d; b->d->ref++; slot->b = b;
        slot->owner = g_sc.owner; slot->loop = (fl & 1) != 0; slot->born = ++g_snd.serial;
        slot->armed = 3;                     /* SetVolume and SetFrequency follow */
        slot->step = (double)b->rate / SND_RATE;
        slot->gain = (float)pow(10.0, b->vol / 2000.0);
        slot->pan = g_sc.placed ? g_sc.pan : 0;
    }
    LeaveCriticalSection(&g_snd.cs);
    if (g_snd.log) log_msg("sound: play %d owner %X%s pan %.2f", b->id, g_sc.owner, fl & 1 ? " loop" : "", g_sc.placed ? g_sc.pan : 0);
    return S_OK;
}
static HRESULT WINAPI dsb_SetVolume(sndbuf *b, LONG vol)
{
    DWORD ra = (DWORD)_ReturnAddress();
    sndvoice *v;
    int i;
    EnterCriticalSection(&g_snd.cs);
    if (ra >= 0x0042BBF0 && ra < 0x0042BC90) {       /* the pause screen: 0x42bbf0 mutes every sample, 0x42bc40 restores */
        for (i = 0; i < SND_VOICES; i++) if (g_snd.v[i].d && g_snd.v[i].b == b) g_snd.v[i].muted = ra < 0x0042BC40;
    } else {
        b->vol = vol;
        if ((v = snd_find(b, g_sc.owner))) {
            v->gain = vol <= -10000 ? 0 : (float)pow(10.0, min(vol, 0) / 2000.0);
            if (g_sc.placed) v->pan = g_sc.pan;
            if (v->armed) {                          /* starts at its level, no ramp up */
                v->gl = v->gain * g_snd.sfx * (v->pan > 0 ? 1 - v->pan : 1);
                v->gr = v->gain * g_snd.sfx * (v->pan < 0 ? 1 + v->pan : 1);
            }
        }
    }
    LeaveCriticalSection(&g_snd.cs);
    return S_OK;
}
static HRESULT WINAPI dsb_SetFrequency(sndbuf *b, DWORD hz)
{
    sndvoice *v;
    EnterCriticalSection(&g_snd.cs);
    if ((v = snd_find(b, g_sc.owner))) {
        if (hz >= 100 && hz <= 200000) v->step = (double)hz / SND_RATE;
        v->armed = 0;
    }
    LeaveCriticalSection(&g_snd.cs);
    return S_OK;
}
static HRESULT WINAPI dsb_Stop(sndbuf *b)
{
    int i;
    EnterCriticalSection(&g_snd.cs);
    for (i = 0; i < SND_VOICES; i++)
        if (g_snd.v[i].d && g_snd.v[i].b == b && (!g_sc.owner || g_snd.v[i].owner == g_sc.owner)) snd_kill(&g_snd.v[i]);
    LeaveCriticalSection(&g_snd.cs);
    return S_OK;
}
static HRESULT WINAPI dsb_Restore(sndbuf *b) { (void)b; return S_OK; }
static HRESULT WINAPI dsb_GetCaps(sndbuf *b, void *c) { (void)b; (void)c; return E_NOTIMPL; }

static void *g_dsb_vt[21] = { dsb_QI, dsb_AddRef, dsb_Release, dsb_GetCaps, dsb_GetCurrentPosition, ds_notimpl, dsb_GetVolume,
    ds_notimpl, ds_notimpl, dsb_GetStatus, ds_notimpl, dsb_Lock, dsb_Play, dsb_SetCurrentPosition, ds_notimpl, dsb_SetVolume,
    ds_notimpl, dsb_SetFrequency, dsb_Stop, dsb_Unlock, dsb_Restore };

typedef struct snddev { void **vt; LONG ref; } snddev;
static HRESULT WINAPI dsd_QI(snddev *d, REFIID iid, void **o) { (void)d; (void)iid; *o = NULL; return E_NOINTERFACE; }
static ULONG WINAPI dsd_AddRef(snddev *d) { return ++d->ref; }
static ULONG WINAPI dsd_Release(snddev *d) { return d->ref > 0 ? --d->ref : 0; }   /* static object */
static HRESULT WINAPI dsd_CreateSoundBuffer(snddev *d, const DWORD *desc, sndbuf **out, void *unk)
{
    /* DSBUFFERDESC: size, flags, bytes, reserved, WAVEFORMATEX* */
    const WAVEFORMATEX *wf = (const WAVEFORMATEX *)desc[4];
    sndbuf *b;
    (void)d; (void)unk;
    *out = NULL;
    if (!(desc[1] & 1) && (!wf || !desc[2] || (wf->wBitsPerSample != 8 && wf->wBitsPerSample != 16) || wf->nChannels < 1 || wf->nChannels > 2)) return E_INVALIDARG;
    if (!(b = (sndbuf *)calloc(1, sizeof *b))) return E_OUTOFMEMORY;
    b->vt = g_dsb_vt; b->ref = 1; b->id = ++g_snd.nbuf;
    if (!(desc[1] & 1)) {
        b->ch = wf->nChannels; b->bits = wf->wBitsPerSample; b->rate = wf->nSamplesPerSec; b->bytes = desc[2];
        if (!(b->raw = (BYTE *)calloc(1, b->bytes + 4))) { free(b); return E_OUTOFMEMORY; }
    }
    *out = b;
    return S_OK;
}
static HRESULT WINAPI dsd_SetCooperativeLevel(snddev *d, HWND w, DWORD l) { (void)d; (void)w; (void)l; return S_OK; }
static void *g_dsd_vt[11] = { dsd_QI, dsd_AddRef, dsd_Release, dsd_CreateSoundBuffer, ds_notimpl, ds_notimpl,
    dsd_SetCooperativeLevel, ds_notimpl, ds_notimpl, ds_notimpl, ds_notimpl };
static snddev g_dsd = { g_dsd_vt, 0 };

typedef HRESULT (WINAPI *PFN_DSCREATE)(void *, void **, void *);
static PFN_DSCREATE g_dscreate_orig;
static HRESULT WINAPI snd_DirectSoundCreate(void *guid, void **out, void *unk)
{
    if (!snd_start()) return g_dscreate_orig(guid, out, unk);
    g_dsd.ref++;
    *out = &g_dsd;
    return S_OK;
}

/* ---- music (called from mmcda.c's fake CD) -------------------------------------------- */
/* a whole file in memory: an Ogg, or a WAV's 16-bit samples inside it. Takes `mem`. */
static int snd_music_play(BYTE *mem, int bytes, const WAVEFORMATEX *wav, BYTE *data, DWORD datalen, int track, HWND notify, LONG gen)
{
    stb_vorbis *ogg = NULL;
    int err = 0, ok = 0;
    if (!wav) {
        if (!(ogg = stb_vorbis_open_memory(mem, bytes, &err, NULL))) { log_msg("sound: bad ogg, track %d (%d)", track, err); free(mem); return 0; }
    }
    else {
        /* the CD's own mastering slip, on 8 of its 13 tracks: one sample at a loud peak wrapped
           from +32768 to -32768, a small click. Put it back on top. */
        short *q = (short *)data;
        int i, c = wav->nChannels, k = datalen / 2;
        for (i = c; i + c < k; i++) if (q[i] == -32768 && q[i - c] > 16000 && q[i + c] > 16000) q[i] = 32767;
    }
    EnterCriticalSection(&g_snd.cs);
    if (gen == g_generation) {
        snd_music_close();
        g_snd.m.mem = mem; g_snd.m.ogg = ogg; g_snd.m.track = track; g_snd.m.notify = notify;
        if (ogg) { stb_vorbis_info in = stb_vorbis_get_info(ogg); g_snd.m.ch = in.channels; g_snd.m.rate = in.sample_rate; }
        else { g_snd.m.ch = wav->nChannels; g_snd.m.rate = wav->nSamplesPerSec; g_snd.m.pcm = (short *)data; g_snd.m.npcm = datalen / (2 * wav->nChannels); }
        g_snd.m.gl = LOWORD(g_volume) / 65535.0f * g_snd.music * g_snd.music / 10000.0f;
        g_snd.m.gr = HIWORD(g_volume) / 65535.0f * g_snd.music * g_snd.music / 10000.0f;
        ok = 1;
    }
    LeaveCriticalSection(&g_snd.cs);
    if (!ok) { if (ogg) stb_vorbis_close(ogg); free(mem); }
    return ok;
}
static void snd_music_stop(void)
{
    EnterCriticalSection(&g_snd.cs);
    g_snd.m.stopping = 1;
    LeaveCriticalSection(&g_snd.cs);
}
static int snd_music_playing(void) { return (g_snd.m.ogg || g_snd.m.pcm) && !g_snd.m.stopping; }

/* ---- whose sound, and where ------------------------------------------------------------ */
/* x, z: the game's positions (8 per scene unit); the camera's are 0x630b00 / 0x630b10 */
static void snd_from(int owner, int x, int z)
{
    float dx = (float)(x - *(volatile int *)0x00630B00), dz = (float)(z - *(volatile int *)0x00630B10);
    float side = (dx * g_snd_fwd[1] - dz * g_snd_fwd[0]) / 4096.0f;   /* 4096: where the game starts fading by distance */
    g_sc.owner = owner; g_sc.placed = 1;
    g_sc.pan = g_snd.stereo ? 0.7f * max(-1.0f, min(1.0f, side)) : 0;
}
static void snd_from_car(BYTE *car) { snd_from((int)(car - CAR_REC(0)) / 0x460 + 1, CAR_I(car, 900), CAR_I(car, 0x38C)); }
static void snd_from_none(void) { memset(&g_sc, 0, sizeof g_sc); }

/* looping sounds of the scenery (trains, ...): object j at 0x6347e0 / 0x6348a0 */
#define OBJ_X(j) (((volatile int *)0x006347E0)[j])
#define OBJ_Z(j) (((volatile int *)0x006348A0)[j])
static int g_snd_objstop = -1;            /* 0x41c780 said it is out of range: the stop after it is for this one */
typedef int (__cdecl *PFN_OBJSND)(int, unsigned, int, unsigned, int);
typedef int (__cdecl *PFN_OBJUPD)(int, int, unsigned, int);
typedef void (__cdecl *PFN_SPOTSND)(int, unsigned, int, unsigned, int, int);
static PFN_OBJSND g_objsnd_orig;
static PFN_OBJUPD g_objupd_orig;
static PFN_SPOTSND g_spotsnd_orig;
static int __cdecl objsnd_hook(int ch, unsigned sample, int freq, unsigned vol, int j)
{
    int r;
    if (snd_on()) snd_from(0x100 + j, OBJ_X(j), OBJ_Z(j));
    r = g_objsnd_orig(ch, sample, freq, vol, j);
    snd_from_none();
    return r;
}
static int __cdecl objupd_hook(int handle, int freq, unsigned vol, int j)
{
    int r;
    if (snd_on()) snd_from(0x100 + j, OBJ_X(j), OBJ_Z(j));
    r = g_objupd_orig(handle, freq, vol, j);
    snd_from_none();
    if (r == -1) g_snd_objstop = j;
    return r;
}
static void __cdecl spotsnd_hook(int ch, unsigned sample, int freq, unsigned vol, int x, int z)
{
    if (snd_on()) snd_from(0x200 + (int)(((DWORD)_ReturnAddress() >> 2 ^ x ^ z * 31) & 0xFFFF), x, z);   /* each spot its own */
    g_spotsnd_orig(ch, sample, freq, vol, x, z);
    snd_from_none();
}

/* ---- the music volume page (0x40e430) -------------------------------------------------- */
#define MUSIC_ON (*(volatile int *)0x0043F1FC)        /* the game: 0 off, else on; its page draws it as 0..127 */
typedef void (__cdecl *PFN_PAGE)(void);
static PFN_PAGE g_musicpage_orig;
static void music_show(int pct)
{
    int was = MUSIC_ON, v = (int)ceil(pct * 1.27);
    MUSIC_ON = v;
    *(volatile int *)0x00454C1C = v;                  /* what Set.ini keeps */
    if (!was != !v) ((int (__cdecl *)(int))0x0042BEE0)(v);   /* stops or starts the track */
}
static void __cdecl musicpage_hook(void)
{
    static int entry;
    volatile int *in = (volatile int *)0x00505930;
    if (snd_on()) {
        int pct, step = *in == 0x40 || *in == 0x2000 ? 10 : *in == 0x80 || *in == 0x8000 ? -10 : 0;
        if (*(volatile int *)0x005050D8 == 0) { entry = g_snd.music; if (MUSIC_ON) music_show(g_snd.music); }
        pct = MUSIC_ON ? g_snd.music : 0;
        if (*in == 0x200) g_snd.music = entry;        /* cancel: the page restores on / off itself */
        else if (step) {
            pct = max(0, min(100, pct + step));
            if (pct) g_snd.music = pct;               /* 0 = off; the level is kept for next time */
            music_show(pct);
            *in = 0;
            ((void (__cdecl *)(int, int, int, int))0x004130D0)(0, *(volatile int *)0x005076E4, step > 0 ? 6000 : 5000, 0x7F);
        }
        if (step || *in == 0x200) {
            char path[MAX_PATH], v[8];
            snprintf(path, sizeof path, "%smmcda.ini", g_home);
            snprintf(v, sizeof v, "%d", g_snd.music);
            WritePrivateProfileStringA("sound", "music", v, path);
        }
    }
    g_musicpage_orig();
}

static void install_sound(void)
{
    static const BYTE thunk[6] = { 0xFF, 0x25, 0x34, 0xD0, 0x43, 0x00 };      /* 0x43c1f0: jmp [0x43d034] */
    static const BYTE pos[9] = { 0x55, 0x8B, 0xEC, 0x8B, 0x15, 0x00, 0x0B, 0x63, 0x00 };
    static const BYTE spot[6] = { 0x55, 0x8B, 0xEC, 0x8B, 0x45, 0x18 };
    static const BYTE page[6] = { 0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x0C };
    DWORD *slot = (DWORD *)0x0043D034, old;
    int ok = 0;
    if (memcmp((BYTE *)0x0043C1F0, thunk, 6) != 0) { log_msg("sound: DirectSoundCreate import not found, sound left as it is"); g_snd.state = -1; return; }
    g_dscreate_orig = (PFN_DSCREATE)*slot;
    VirtualProtect(slot, 4, PAGE_READWRITE, &old);
    *slot = (DWORD)snd_DirectSoundCreate;
    VirtualProtect(slot, 4, old, &old);
    if (memcmp((BYTE *)0x0041C6F0, pos, 9) == 0 && (g_objsnd_orig = (PFN_OBJSND)make_trampoline(pos, 9, (BYTE *)0x0041C6F9)) &&
        patch_jmp((BYTE *)0x0041C6F0, pos, 9, objsnd_hook)) ok++;
    if (memcmp((BYTE *)0x0041C780, pos, 9) == 0 && (g_objupd_orig = (PFN_OBJUPD)make_trampoline(pos, 9, (BYTE *)0x0041C789)) &&
        patch_jmp((BYTE *)0x0041C780, pos, 9, objupd_hook)) ok++;
    if (memcmp((BYTE *)0x0041C810, spot, 6) == 0 && (g_spotsnd_orig = (PFN_SPOTSND)make_trampoline(spot, 6, (BYTE *)0x0041C816)) &&
        patch_jmp((BYTE *)0x0041C810, spot, 6, spotsnd_hook)) ok++;
    if (memcmp((BYTE *)0x0040E430, page, 6) == 0 && (g_musicpage_orig = (PFN_PAGE)make_trampoline(page, 6, (BYTE *)0x0040E436)) &&
        patch_jmp((BYTE *)0x0040E430, page, 6, musicpage_hook)) ok++;
    log_msg("sound: hooks installed (%d/4)", ok);
}
