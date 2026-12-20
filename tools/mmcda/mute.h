/* MMCDA_MUTE=1: silence this process in the Windows mixer, whichever way it makes sound (the SDL mixer is also
   silenced by itself, sound.h). Again every second: the sound may start late or move to another device. */
#ifndef COBJMACROS
#define COBJMACROS
#endif
#include <mmdeviceapi.h>
#include <audiopolicy.h>
#pragma comment(lib, "ole32.lib")
static DWORD WINAPI mute_thread(LPVOID p)
{
    static const GUID clsid = { 0xBCDE0395, 0xE52F, 0x467C, { 0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E } };
    static const GUID iid_enum = { 0xA95664D2, 0x9614, 0x4F35, { 0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6 } };
    static const GUID iid_mgr = { 0xBFA971F1, 0x4D5E, 0x40BB, { 0x93, 0x5E, 0x96, 0x70, 0x39, 0xBF, 0xBE, 0xE4 } };
    IMMDeviceEnumerator *e = NULL;
    int said = 0;
    (void)p;
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(CoCreateInstance(&clsid, NULL, CLSCTX_ALL, &iid_enum, (void **)&e)) || !e) { log_msg("mute: no sound devices"); return 0; }
    for (;;) {
        IMMDeviceCollection *all = NULL;
        UINT n = 0, i, ok = 0;
        if (SUCCEEDED(IMMDeviceEnumerator_EnumAudioEndpoints(e, eRender, DEVICE_STATE_ACTIVE, &all)) && all) {
            IMMDeviceCollection_GetCount(all, &n);
            for (i = 0; i < n; i++) {
                IMMDevice *d = NULL; IAudioSessionManager *m = NULL; ISimpleAudioVolume *v = NULL;
                BOOL on = FALSE;
                if (SUCCEEDED(IMMDeviceCollection_Item(all, i, &d)) && d &&
                    SUCCEEDED(IMMDevice_Activate(d, &iid_mgr, CLSCTX_ALL, NULL, (void **)&m)) && m &&
                    SUCCEEDED(IAudioSessionManager_GetSimpleAudioVolume(m, NULL, 0, &v)) && v) {
                    ISimpleAudioVolume_SetMute(v, TRUE, NULL);
                    ISimpleAudioVolume_GetMute(v, &on);
                    ok += on != 0;
                }
                if (v) ISimpleAudioVolume_Release(v);
                if (m) IAudioSessionManager_Release(m);
                if (d) IMMDevice_Release(d);
            }
            IMMDeviceCollection_Release(all);
        }
        if (!said) { said = 1; log_msg("mute: silent on %u of %u devices", ok, n); }
        Sleep(1000);
    }
}
static void install_mute(void)
{
    HANDLE t;
    if (GetEnvironmentVariableA("MMCDA_MUTE", NULL, 0) && (t = CreateThread(NULL, 0, mute_thread, NULL, 0, NULL))) CloseHandle(t);
}
