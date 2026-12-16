/* What Windows says about the screen the window is on: HDR on or off, its peak brightness and its SDR white level in nits.
 * DXGI is only asked, never drawn with (the renderer is Vulkan). */
#ifdef _WIN32
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <dxgi1_6.h>
#include <stdlib.h>
#include <string.h>

static float sdr_white(const WCHAR *gdi) {   /* gdi: \\.\DISPLAYn; 0 = unknown */
    UINT32 np = 0, nm = 0;
    float w = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm) != ERROR_SUCCESS || !np) return 0;
    DISPLAYCONFIG_PATH_INFO *p = calloc(np, sizeof *p);
    DISPLAYCONFIG_MODE_INFO *m = calloc(nm ? nm : 1, sizeof *m);
    if (p && m && QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, p, &nm, m, NULL) == ERROR_SUCCESS)
        for (UINT32 i = 0; i < np; i++) {
            DISPLAYCONFIG_SOURCE_DEVICE_NAME sn;
            memset(&sn, 0, sizeof sn);
            sn.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME; sn.header.size = sizeof sn;
            sn.header.adapterId = p[i].sourceInfo.adapterId; sn.header.id = p[i].sourceInfo.id;
            if (DisplayConfigGetDeviceInfo(&sn.header) != ERROR_SUCCESS || wcscmp(sn.viewGdiDeviceName, gdi)) continue;
            DISPLAYCONFIG_SDR_WHITE_LEVEL wl;
            memset(&wl, 0, sizeof wl);
            wl.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL; wl.header.size = sizeof wl;
            wl.header.adapterId = p[i].targetInfo.adapterId; wl.header.id = p[i].targetInfo.id;
            if (DisplayConfigGetDeviceInfo(&wl.header) == ERROR_SUCCESS) w = (float)wl.SDRWhiteLevel / 1000.0f * 80;
            break;
        }
    free(p); free(m);
    return w;
}

int hdr_screen(HWND wnd, float *peak, float *white) {
    typedef HRESULT (WINAPI *Create)(REFIID, void **);
    static Create create;
    static int tried;
    if (!tried++) {   /* loaded, not linked: the game must start without it */
        HMODULE d = LoadLibraryW(L"dxgi.dll");
        if (d) create = (Create)(void *)GetProcAddress(d, "CreateDXGIFactory1");
    }
    IDXGIFactory1 *fac = NULL;
    *peak = *white = 0;
    if (!create || !wnd || FAILED(create(&IID_IDXGIFactory1, (void **)&fac))) return 0;
    HMONITOR mon = MonitorFromWindow(wnd, MONITOR_DEFAULTTONEAREST);
    IDXGIOutput *o = NULL;
    IDXGIAdapter1 *a = NULL;
    for (UINT i = 0; !o && IDXGIFactory1_EnumAdapters1(fac, i, &a) == S_OK; i++) {   /* the screen may hang on another GPU */
        IDXGIOutput *t = NULL;
        for (UINT j = 0; !o && IDXGIAdapter1_EnumOutputs(a, j, &t) == S_OK; j++) {
            DXGI_OUTPUT_DESC od;
            if (SUCCEEDED(IDXGIOutput_GetDesc(t, &od)) && od.Monitor == mon) o = t; else IDXGIOutput_Release(t);
        }
        IDXGIAdapter1_Release(a);
    }
    IDXGIFactory1_Release(fac);
    if (!o) return 0;
    int on = 0;
    IDXGIOutput6 *o6 = NULL;
    if (SUCCEEDED(IDXGIOutput_QueryInterface(o, &IID_IDXGIOutput6, (void **)&o6))) {
        DXGI_OUTPUT_DESC1 d;
        if (SUCCEEDED(IDXGIOutput6_GetDesc1(o6, &d))) {
            on = d.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
            *peak = d.MaxLuminance;
            if (on) *white = sdr_white(d.DeviceName);
        }
        IDXGIOutput6_Release(o6);
    }
    IDXGIOutput_Release(o);
    return on;
}
#endif
