/* In-game VR: the Quest Touch Plus controller models, read from the player's own SteamVR
 * install (resources/rendermodels/oculus_quest_plus_controller_left|right: an OBJ, its colour
 * PNG and a JSON whose "openxr_grip" component is where the OpenXR grip pose sits in the
 * model). Those are not shipped; without SteamVR (or with [vr] controller_models = webxr) the
 * WebXR Input Profiles models (MIT) in vrmodels\webxr are used, then plain blocks.
 *
 * Loaded on a thread when the session starts. Drawn textured (the colour map halved to 1024,
 * filtered smooth: there are no mipmaps), with a little light from above in the vertex colours. [vr] controller_models = 0 keeps the blocks;
 * [vr] rendermodels = <folder> points at another rendermodels folder.
 */
#ifndef COBJMACROS
#define COBJMACROS
#endif
#include <wincodec.h>
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "advapi32.lib")

typedef struct { float p[3], uv[2]; DWORD col; } xrm_vert;
struct vtex;
static struct vtex *vr_xr_make_tex(BYTE *bgra, int w, int h);   /* vkrender.h: takes the pixels */
static struct {
    xrm_vert *v[2];          /* triangles in grip space, 3 per triangle */
    int n[2];
    BYTE *px[2]; int tw[2], th[2];   /* the colour texture (BGRA, halved) until it becomes tex */
    struct vtex *tex[2];
    volatile LONG ready;     /* 1 loaded, -1 none */
} g_xrm;

/* RGBA pixels of a PNG (WIC); free() the result */
static BYTE *xrm_png(const char *path, UINT *w, UINT *h)
{
    IWICImagingFactory *f = NULL;
    IWICBitmapDecoder *d = NULL;
    IWICBitmapFrameDecode *fr = NULL;
    IWICBitmapSource *cv = NULL;
    WCHAR wp[MAX_PATH];
    BYTE *px = NULL;
    HRESULT init = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    MultiByteToWideChar(CP_ACP, 0, path, -1, wp, MAX_PATH);
    if (SUCCEEDED(CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, &IID_IWICImagingFactory, (void **)&f)) &&
        SUCCEEDED(IWICImagingFactory_CreateDecoderFromFilename(f, wp, NULL, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &d)) &&
        SUCCEEDED(IWICBitmapDecoder_GetFrame(d, 0, &fr)) &&
        SUCCEEDED(WICConvertBitmapSource(&GUID_WICPixelFormat32bppRGBA, (IWICBitmapSource *)fr, &cv)) &&
        SUCCEEDED(IWICBitmapSource_GetSize(cv, w, h)) && *w && *h) {
        px = (BYTE *)malloc((size_t)*w * *h * 4);
        if (px && FAILED(IWICBitmapSource_CopyPixels(cv, NULL, *w * 4, *w * *h * 4, px))) { free(px); px = NULL; }
    }
    if (cv) IWICBitmapSource_Release(cv);
    if (fr) IWICBitmapFrameDecode_Release(fr);
    if (d) IWICBitmapDecoder_Release(d);
    if (f) IWICImagingFactory_Release(f);
    if (SUCCEEDED(init)) CoUninitialize();
    return px;
}

static char *xrm_read(const char *path, long *len)
{
    FILE *fp = fopen(path, "rb");
    char *b;
    if (!fp) return NULL;
    fseek(fp, 0, SEEK_END); *len = ftell(fp); fseek(fp, 0, SEEK_SET);
    b = (char *)malloc(*len + 1);
    if (b) { b[fread(b, 1, *len, fp)] = 0; }
    fclose(fp);
    return b;
}

/* "openxr_grip": { "component_local": { "origin": [x,y,z], "rotate_xyz": [a,b,c] } } */
static int xrm_grip(const char *json, float o[3], float r[3])
{
    const char *s = json ? strstr(json, "\"openxr_grip\"") : NULL, *t;
    if (!s) return 0;
    if (!(t = strstr(s, "\"origin\"")) || !(t = strchr(t, '['))) return 0;
    if (sscanf(t + 1, "%f , %f , %f", &o[0], &o[1], &o[2]) != 3) return 0;
    if (!(t = strstr(s, "\"rotate_xyz\"")) || !(t = strchr(t, '['))) return 0;
    return sscanf(t + 1, "%f , %f , %f", &r[0], &r[1], &r[2]) == 3;
}

/* rotation from rotate_xyz (degrees; x, then y, then z): m = Rz Ry Rx, rows m[i][j] */
static void xrm_euler(float m[3][3], const float r[3])
{
    float a = r[0] * 0.01745329f, b = r[1] * 0.01745329f, c = r[2] * 0.01745329f;
    float ca = cosf(a), sa = sinf(a), cb = cosf(b), sb = sinf(b), cc = cosf(c), sc = sinf(c);
    m[0][0] = cc * cb; m[0][1] = cc * sb * sa - sc * ca; m[0][2] = cc * sb * ca + sc * sa;
    m[1][0] = sc * cb; m[1][1] = sc * sb * sa + cc * ca; m[1][2] = sc * sb * ca - cc * sa;
    m[2][0] = -sb;     m[2][1] = cb * sa;                m[2][2] = cb * ca;
}

static int xrm_load_one(int h, const char *dir)
{
    char base[MAX_PATH], path[MAX_PATH];
    const char *name = h ? "oculus_quest_plus_controller_right" : "oculus_quest_plus_controller_left";
    char *obj, *json, *line;
    long len;
    float o[3] = { 0, 0, 0 }, r[3] = { 0, 0, 0 }, rm[3][3];
    float (*pv)[3] = NULL, (*pn)[3] = NULL, (*pt)[2] = NULL;
    int nv = 0, nn = 0, nt = 0, cv = 0, cn = 0, ct = 0, out = 0, cap = 0;
    UINT tw = 0, th = 0;
    BYTE *tex;
    snprintf(base, sizeof base, "%s\\%s\\%s", dir, name, name);
    snprintf(path, sizeof path, "%s.obj", base);
    if (!(obj = xrm_read(path, &len))) return 0;
    snprintf(path, sizeof path, "%s.json", base);
    json = xrm_read(path, &len);
    if (!xrm_grip(json, o, r)) log_msg("vr: %s: no openxr_grip, using the model origin", name);
    free(json);
    xrm_euler(rm, r);
    snprintf(path, sizeof path, "%s_color.png", base);
    tex = xrm_png(path, &tw, &th);
    for (line = obj; line && *line; ) {   /* pass 1: count */
        if (line[0] == 'v' && line[1] == ' ') cv++;
        else if (line[0] == 'v' && line[1] == 'n') cn++;
        else if (line[0] == 'v' && line[1] == 't') ct++;
        else if (line[0] == 'f' && line[1] == ' ') cap += 3 * 4;
        line = strchr(line, '\n'); if (line) line++;
    }
    pv = malloc(sizeof *pv * (cv + 1)); pn = malloc(sizeof *pn * (cn + 1)); pt = malloc(sizeof *pt * (ct + 1));
    g_xrm.v[h] = (xrm_vert *)malloc(sizeof(xrm_vert) * (cap + 3));
    if (!pv || !pn || !pt || !g_xrm.v[h]) goto done;
    for (line = obj; line && *line; ) {
        if (line[0] == 'v' && line[1] == ' ') { sscanf(line + 2, "%f %f %f", &pv[nv][0], &pv[nv][1], &pv[nv][2]); nv++; }
        else if (line[0] == 'v' && line[1] == 'n') { sscanf(line + 3, "%f %f %f", &pn[nn][0], &pn[nn][1], &pn[nn][2]); nn++; }
        else if (line[0] == 'v' && line[1] == 't') { sscanf(line + 3, "%f %f", &pt[nt][0], &pt[nt][1]); nt++; }
        else if (line[0] == 'f' && line[1] == ' ') {
            int idx[8][3], k = 0, j;
            const char *s = line + 2;
            while (k < 8) {   /* v/t/n, v//n, v/t or v */
                int a = 0, b = 0, c = 0;
                while (*s == ' ' || *s == '\t') s++;
                if (*s < '0' || *s > '9') break;
                a = strtol(s, (char **)&s, 10);
                if (*s == '/') { s++; if (*s != '/') b = strtol(s, (char **)&s, 10); if (*s == '/') { s++; c = strtol(s, (char **)&s, 10); } }
                idx[k][0] = a; idx[k][1] = b; idx[k][2] = c; k++;
            }
            for (j = 1; j + 1 < k && out + 3 <= cap; j++) {   /* fan */
                int t3[3] = { 0, j, j + 1 }, q;
                for (q = 0; q < 3; q++) {
                    const int *ix = idx[t3[q]];
                    xrm_vert *ov = &g_xrm.v[h][out++];
                    float d[3], lit = 1, cr = 1, cg = 1, cb2 = 1;
                    int vi = ix[0] - 1;
                    if (vi < 0 || vi >= nv) { out--; continue; }
                    /* model -> grip: inverse of (origin, rotation) */
                    d[0] = pv[vi][0] - o[0]; d[1] = pv[vi][1] - o[1]; d[2] = pv[vi][2] - o[2];
                    ov->p[0] = rm[0][0] * d[0] + rm[1][0] * d[1] + rm[2][0] * d[2];
                    ov->p[1] = rm[0][1] * d[0] + rm[1][1] * d[1] + rm[2][1] * d[2];
                    ov->p[2] = rm[0][2] * d[0] + rm[1][2] * d[1] + rm[2][2] * d[2];
                    ov->uv[0] = ov->uv[1] = 0;
                    if (ix[1] > 0 && ix[1] <= nt) { ov->uv[0] = pt[ix[1] - 1][0]; ov->uv[1] = 1 - pt[ix[1] - 1][1]; }
                    if (!tex) { cr = cg = cb2 = 0.3f; }   /* no texture: dark grey */
                    if (ix[2] > 0 && ix[2] <= nn) {   /* light from above and a little in front */
                        const float *n = pn[ix[2] - 1];
                        float dl = n[1] * 0.8f - n[2] * 0.6f;
                        lit = 0.55f + 0.6f * (dl > 0 ? dl : 0);
                    }
                    cr *= lit; cg *= lit; cb2 *= lit;
                    ov->col = 0xFF000000u | ((DWORD)(min(cr, 1.0f) * 255) << 16) | ((DWORD)(min(cg, 1.0f) * 255) << 8) | (DWORD)(min(cb2, 1.0f) * 255);
                }
            }
        }
        line = strchr(line, '\n'); if (line) line++;
    }
    g_xrm.n[h] = out - out % 3;
    if (tex && tw >= 2 && th >= 2) {   /* halve (2x2 average), RGBA -> BGRA */
        int w2 = tw / 2, h2 = th / 2, x, y, c;
        BYTE *o2 = (BYTE *)malloc((size_t)w2 * h2 * 4);
        if (o2) {
            for (y = 0; y < h2; y++)
                for (x = 0; x < w2; x++)
                    for (c = 0; c < 4; c++) {
                        const BYTE *a = tex + ((size_t)(2 * y) * tw + 2 * x) * 4 + c, *b2 = a + (size_t)tw * 4;
                        int dc = c == 0 ? 2 : c == 2 ? 0 : c;
                        o2[((size_t)y * w2 + x) * 4 + dc] = (BYTE)((a[0] + a[4] + b2[0] + b2[4] + 2) / 4);
                    }
            g_xrm.px[h] = o2; g_xrm.tw[h] = w2; g_xrm.th[h] = h2;
        }
    }
done:
    free(pv); free(pn); free(pt); free(tex); free(obj);
    log_msg("vr: %s model: %d triangles, texture %ux%u, grip at %.4f %.4f %.4f turned %.1f %.1f %.1f",
            name, g_xrm.n[h] / 3, tw, th, o[0], o[1], o[2], r[0], r[1], r[2]);
    return g_xrm.n[h] > 0;
}

/* the SteamVR rendermodels folder: [vr] rendermodels, else each Steam library */
static int xrm_find_dir(char *dir, size_t n)
{
    char path[MAX_PATH], steam[MAX_PATH], test[MAX_PATH];
    DWORD sz = sizeof steam, type;
    HKEY k;
    snprintf(path, sizeof path, "%smmcda.ini", g_home);
    GetPrivateProfileStringA("vr", "rendermodels", "", dir, (DWORD)n, path);
    if (dir[0]) return 1;
    if (RegOpenKeyExA(HKEY_CURRENT_USER, "Software\\Valve\\Steam", 0, KEY_READ, &k) != ERROR_SUCCESS) return 0;
    steam[0] = 0;
    if (RegQueryValueExA(k, "SteamPath", NULL, &type, (BYTE *)steam, &sz) != ERROR_SUCCESS) steam[0] = 0;
    RegCloseKey(k);
    if (!steam[0]) return 0;
    {   /* libraryfolders.vdf: every "path" "<library>" */
        char *vdf, *s;
        long len;
        snprintf(path, sizeof path, "%s\\steamapps\\libraryfolders.vdf", steam);
        vdf = xrm_read(path, &len);
        for (s = vdf; s && (s = strstr(s, "\"path\"")); ) {
            char lib[MAX_PATH], *q = strchr(s + 6, '"'), *e;
            int j = 0;
            if (!q || !(e = strchr(q + 1, '"'))) break;
            for (q++; q < e && j < MAX_PATH - 1; q++) { if (q[0] == '\\' && q[1] == '\\') q++; lib[j++] = *q; }
            lib[j] = 0;
            snprintf(test, sizeof test, "%s\\steamapps\\common\\SteamVR\\resources\\rendermodels", lib);
            if (GetFileAttributesA(test) != INVALID_FILE_ATTRIBUTES) { snprintf(dir, n, "%s", test); free(vdf); return 1; }
            s = e;
        }
        free(vdf);
    }
    snprintf(dir, n, "%s\\steamapps\\common\\SteamVR\\resources\\rendermodels", steam);
    return GetFileAttributesA(dir) != INVALID_FILE_ATTRIBUTES;
}

static int g_xrm_source;   /* 0 auto (SteamVR, else the bundled WebXR models), 1 SteamVR, 2 WebXR */

static DWORD WINAPI xrm_thread(LPVOID p)
{
    char dir[MAX_PATH];
    int ok = 0;
    (void)p;
    if (g_xrm_source != 2 && xrm_find_dir(dir, sizeof dir)) ok = xrm_load_one(0, dir) & xrm_load_one(1, dir);
    if (!ok && g_xrm_source != 1) {   /* vrmodels\webxr next to the game (tools/vrmodels/convert_webxr.py) */
        snprintf(dir, sizeof dir, "%svrmodels\\webxr", g_home);
        g_xrm.n[0] = g_xrm.n[1] = 0;
        ok = xrm_load_one(0, dir) & xrm_load_one(1, dir);
    }
    if (!ok) log_msg("vr: no controller models found: plain controller blocks");
    InterlockedExchange(&g_xrm.ready, ok ? 1 : -1);
    return 0;
}

static void xrm_start(void)
{
    char path[MAX_PATH];
    HANDLE t;
    snprintf(path, sizeof path, "%smmcda.ini", g_home);
    {   /* [vr] controller_models = auto | steamvr | webxr | 0 */
        char v[16];
        GetPrivateProfileStringA("vr", "controller_models", "auto", v, sizeof v, path);
        if (!strcmp(v, "0") || !_stricmp(v, "off")) { g_xrm.ready = -1; return; }
        g_xrm_source = !_stricmp(v, "steamvr") ? 1 : !_stricmp(v, "webxr") ? 2 : 0;
    }
    if ((t = CreateThread(NULL, 0, xrm_thread, NULL, 0, NULL))) CloseHandle(t);
}
