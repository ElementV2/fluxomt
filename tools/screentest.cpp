// Development tool - tries the screen capture the way FluxOMT does it (DXGI desktop duplication
// on the adapter that drives the display) and prints what Windows answers at each step, for every
// display: which adapter, which result, how many pictures come in a few seconds.
// Usage: screentest [seconds]
//        screentest --pref-test [seconds]   the same with Windows' "power saving" graphics setting
//                                           set for this tool alone (in this process, then in a
//                                           new one), taken back at the end
//        screentest --late-pref [seconds]   the same, the setting put only after this process has
//                                           already used the graphics card (as FluxOMT's window does)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "advapi32.lib")

using Microsoft::WRL::ComPtr;

static const char* Name(HRESULT hr) {
    switch (hr) {
    case S_OK: return "ok";
    case E_ACCESSDENIED: return "E_ACCESSDENIED (bureau securise, session verrouillee)";
    case E_INVALIDARG: return "E_INVALIDARG";
    case DXGI_ERROR_UNSUPPORTED: return "DXGI_ERROR_UNSUPPORTED (capture refusee sur cette carte graphique)";
    case DXGI_ERROR_NOT_CURRENTLY_AVAILABLE: return "DXGI_ERROR_NOT_CURRENTLY_AVAILABLE (trop de captures en cours)";
    case DXGI_ERROR_SESSION_DISCONNECTED: return "DXGI_ERROR_SESSION_DISCONNECTED";
    case DXGI_ERROR_ACCESS_LOST: return "DXGI_ERROR_ACCESS_LOST";
    case DXGI_ERROR_WAIT_TIMEOUT: return "DXGI_ERROR_WAIT_TIMEOUT";
    case DXGI_ERROR_DEVICE_REMOVED: return "DXGI_ERROR_DEVICE_REMOVED";
    default: return "autre";
    }
}

static std::string Narrow(const wchar_t* w) {
    char buf[256];
    WideCharToMultiByte(CP_UTF8, 0, w, -1, buf, sizeof(buf), nullptr, nullptr);
    return buf;
}

// Duplicates `output` with a device made on `adapter`, counts the pictures for `seconds`.
static void Try(IDXGIAdapter1* adapter, IDXGIOutput* output, double seconds) {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    static const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };
    HRESULT hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, levels, ARRAYSIZE(levels), D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    if (hr == E_INVALIDARG)
        hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, levels + 1, ARRAYSIZE(levels) - 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    printf("      capture comme FluxOMT : carte 3D 0x%08lX %s\n", (unsigned long)hr, Name(hr));
    if (FAILED(hr)) return;
    ComPtr<IDXGIOutputDuplication> dup;
    ComPtr<IDXGIOutput5> o5;
    HRESULT h1 = E_NOINTERFACE, h2 = E_NOINTERFACE;
    if (SUCCEEDED(output->QueryInterface(IID_PPV_ARGS(&o5)))) {
        const DXGI_FORMAT formats[] = { DXGI_FORMAT_B8G8R8A8_UNORM };
        h1 = o5->DuplicateOutput1(dev.Get(), 0, 1, formats, &dup);
    }
    if (FAILED(h1)) {
        ComPtr<IDXGIOutput1> o1;
        if (SUCCEEDED(output->QueryInterface(IID_PPV_ARGS(&o1)))) h2 = o1->DuplicateOutput(dev.Get(), &dup);
    }
    printf("      DuplicateOutput1 0x%08lX %s", (unsigned long)h1, Name(h1));
    if (FAILED(h1)) printf(" ; DuplicateOutput 0x%08lX %s", (unsigned long)h2, Name(h2));
    printf("\n");
    if (!dup) return;
    LARGE_INTEGER f, t0, t;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    int frames = 0;
    HRESULT last = S_OK;
    for (;;) {
        QueryPerformanceCounter(&t);
        if ((double)(t.QuadPart - t0.QuadPart) / f.QuadPart >= seconds) break;
        DXGI_OUTDUPL_FRAME_INFO info{};
        ComPtr<IDXGIResource> res;
        hr = dup->AcquireNextFrame(100, &info, &res);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) continue;
        if (FAILED(hr)) { last = hr; break; }
        if (info.LastPresentTime.QuadPart) frames++;
        dup->ReleaseFrame();
    }
    printf("      images en %.0f s : %d", seconds, frames);
    if (FAILED(last)) printf(", arret 0x%08lX %s", (unsigned long)last, Name(last));
    printf("  (bougez la souris pendant le test pour en voir passer)\n");
}

// Every display of every adapter, each tried as FluxOMT would; then the adapter Windows gives
// this program for each preference.
static void Survey(double seconds) {
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) { printf("DXGI indisponible\n"); return; }
    printf("Cartes graphiques et ecrans :\n");
    ComPtr<IDXGIAdapter1> a;
    for (UINT ai = 0; factory->EnumAdapters1(ai, &a) != DXGI_ERROR_NOT_FOUND; ai++) {
        DXGI_ADAPTER_DESC1 ad{};
        a->GetDesc1(&ad);
        printf("  carte %u : %s%s\n", ai, Narrow(ad.Description).c_str(), (ad.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ? " (logicielle)" : "");
        ComPtr<IDXGIOutput> o;
        for (UINT oi = 0; a->EnumOutputs(oi, &o) != DXGI_ERROR_NOT_FOUND; oi++) {
            DXGI_OUTPUT_DESC od{};
            o->GetDesc(&od);
            printf("    ecran %s %ldx%ld%s\n", Narrow(od.DeviceName).c_str(), od.DesktopCoordinates.right - od.DesktopCoordinates.left,
                   od.DesktopCoordinates.bottom - od.DesktopCoordinates.top, od.AttachedToDesktop ? "" : " (hors bureau)");
            if (od.AttachedToDesktop) Try(a.Get(), o.Get(), seconds);
            o.Reset();
        }
        a.Reset();
    }
    ComPtr<IDXGIFactory6> f6;
    if (SUCCEEDED(factory.As(&f6))) {
        for (int pref = 0; pref < 3; pref++) {
            ComPtr<IDXGIAdapter1> pa;
            if (SUCCEEDED(f6->EnumAdapterByGpuPreference(0, (DXGI_GPU_PREFERENCE)pref, IID_PPV_ARGS(&pa)))) {
                DXGI_ADAPTER_DESC1 ad{};
                pa->GetDesc1(&ad);
                printf("Preference %s : %s\n", pref == 0 ? "par defaut" : pref == 1 ? "economie" : "performance", Narrow(ad.Description).c_str());
            }
        }
    }
}

static const wchar_t kPrefKey[] = L"Software\\Microsoft\\DirectX\\UserGpuPreferences";

int main(int argc, char** argv) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);      // as FluxOMT: needed by DuplicateOutput1
    const bool prefTest = argc > 1 && !strcmp(argv[1], "--pref-test");
    const bool child = argc > 1 && !strcmp(argv[1], "--child");
    const bool late = argc > 1 && !strcmp(argv[1], "--late-pref");
    double seconds = 3.0;
    if (prefTest || child || late) { if (argc > 2) seconds = atof(argv[2]); }
    else if (argc > 1) seconds = atof(argv[1]);
    if (!prefTest && !late) { Survey(seconds); return 0; }
    // --late-pref: this process uses the graphics card first, the setting comes afterwards
    ComPtr<IDXGIFactory1> early;
    ComPtr<ID3D11Device> earlyDev;
    if (late) {
        printf("--- sans reglage, la carte graphique deja utilisee par ce processus :\n");
        Survey(seconds);
        CreateDXGIFactory1(IID_PPV_ARGS(&early));
        D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &earlyDev, nullptr, nullptr);
    }

    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kPrefKey, 0, nullptr, 0, KEY_QUERY_VALUE | KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) {
        printf("reglage graphique de Windows illisible\n");
        return 1;
    }
    wchar_t before[256] = {};
    DWORD size = sizeof(before), type = 0;
    const bool had = RegQueryValueExW(key, exe, nullptr, &type, (BYTE*)before, &size) == ERROR_SUCCESS;
    const wchar_t saving[] = L"GpuPreference=1;";
    RegSetValueExW(key, exe, 0, REG_SZ, (const BYTE*)saving, (DWORD)sizeof(saving));
    printf("--- reglage Windows 'economie d'energie' pose pour screentest seul ; essai dans le meme processus :\n");
    Survey(seconds);
    fflush(stdout);
    if (!late) {
        printf("--- meme reglage, essai dans un nouveau processus :\n");
        fflush(stdout);
        std::wstring cmd = L"\"" + std::wstring(exe) + L"\" --child " + std::to_wstring((int)seconds);
        STARTUPINFOW si{ sizeof(si) };
        PROCESS_INFORMATION pi{};
        if (CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) {
            WaitForSingleObject(pi.hProcess, 30000);
            CloseHandle(pi.hProcess);
            CloseHandle(pi.hThread);
        }
    }
    if (had) RegSetValueExW(key, exe, 0, type, (const BYTE*)before, size);
    else RegDeleteValueW(key, exe);
    RegCloseKey(key);
    printf("--- reglage retire\n");
    return 0;
}
