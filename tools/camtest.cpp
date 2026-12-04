// camtest - opens a video capture device through FluxOMT's camera module and reports what it gets.
// Usage: camtest [part of the device name] [seconds] [--formats]     (no argument: lists the devices)
//   --formats also lists the modes the device advertises.
#include "camera.h"
#include <objbase.h>
#include <dshow.h>
#include <dvdmedia.h>
#include <cstdio>
#include <cstring>
#include <cwchar>

// Lists the modes a device advertises on its output pins.
static void ListFormats(const std::wstring& id) {
    ComPtr<IBindCtx> bind;
    ComPtr<IMoniker> moniker;
    ComPtr<IBaseFilter> source;
    ULONG eaten = 0;
    if (FAILED(CreateBindCtx(0, &bind)) || FAILED(MkParseDisplayName(bind.Get(), id.c_str(), &eaten, &moniker)) ||
        FAILED(moniker->BindToObject(bind.Get(), nullptr, IID_PPV_ARGS(&source)))) { wprintf(L"   bind failed\n"); return; }
    ComPtr<IEnumPins> pins;
    source->EnumPins(&pins);
    ComPtr<IPin> pin;
    while (pins && pins->Next(1, &pin, nullptr) == S_OK) {
        PIN_INFO pi{};
        pin->QueryPinInfo(&pi);
        if (pi.pFilter) pi.pFilter->Release();
        ComPtr<IAMStreamConfig> config;
        if (pi.dir == PINDIR_OUTPUT && SUCCEEDED(pin.As(&config))) {
            int count = 0, size = 0;
            config->GetNumberOfCapabilities(&count, &size);
            wprintf(L"   pin \"%ls\": %d modes\n", pi.achName, count);
            for (int i = 0; i < count; i++) {
                AM_MEDIA_TYPE* mt = nullptr;
                VIDEO_STREAM_CONFIG_CAPS caps{};
                if (FAILED(config->GetStreamCaps(i, &mt, reinterpret_cast<BYTE*>(&caps))) || !mt) continue;
                const BITMAPINFOHEADER* bih = nullptr;
                REFERENCE_TIME avg = 0;
                if (mt->formattype == FORMAT_VideoInfo && mt->pbFormat) { auto* v = (VIDEOINFOHEADER*)mt->pbFormat; bih = &v->bmiHeader; avg = v->AvgTimePerFrame; }
                if (mt->formattype == FORMAT_VideoInfo2 && mt->pbFormat) { auto* v = (VIDEOINFOHEADER2*)mt->pbFormat; bih = &v->bmiHeader; avg = v->AvgTimePerFrame; }
                char fcc[5] = { 0 };
                std::memcpy(fcc, &mt->subtype.Data1, 4);
                for (int k = 0; k < 4; k++) if (fcc[k] < 32 || fcc[k] > 126) fcc[k] = '?';
                if (bih) wprintf(L"     %2d %hs %5ldx%-5ld %6.2f fps (de %.2f a %.2f)\n", i, fcc, bih->biWidth, std::labs(bih->biHeight),
                                 avg ? 1e7 / avg : 0.0, caps.MaxFrameInterval ? 1e7 / caps.MaxFrameInterval : 0.0,
                                 caps.MinFrameInterval ? 1e7 / caps.MinFrameInterval : 0.0);
                if (mt->cbFormat) CoTaskMemFree(mt->pbFormat);
                if (mt->pUnk) mt->pUnk->Release();
                CoTaskMemFree(mt);
            }
        }
        pin.Reset();
    }
}

int wmain(int argc, wchar_t** argv) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const auto cams = EnumerateCameras();
    if (argc < 2) {
        for (const auto& c : cams) wprintf(L"%ls\n", c.name.c_str());
        return 0;
    }
    const int seconds = argc > 2 ? _wtoi(argv[2]) : 3;
    const bool formats = argc > 3 && wcscmp(argv[3], L"--formats") == 0;
    for (const auto& c : cams) {
        if (!wcsstr(c.name.c_str(), argv[1])) continue;
        wprintf(L"== %ls\n", c.name.c_str());
        if (formats) ListFormats(c.id);
        CameraCapture cam;
        if (!cam.Open(c.id, 60, 1)) {
            wprintf(L"   open failed: %ls\n", cam.Error().c_str());
            continue;
        }
        const wchar_t* names[] = { L"UYVY", L"YUY2", L"NV12", L"YV12", L"I420", L"BGRX" };
        CameraFrame f = cam.Format();
        wprintf(L"   opened: %dx%d %ls, BT.%d\n", f.width, f.height, names[(int)f.fmt],
                f.colorSpace ? f.colorSpace : (f.height >= 720 ? 709 : 601));
        std::vector<uint8_t> buf;
        int frames = 0;
        const int64_t end = QpcNow() + seconds * QpcFreq();
        while (QpcNow() < end) {
            if (cam.Latest(buf, f)) frames++;
            Sleep(2);
        }
        wprintf(L"   frames in %d s: %d (%.1f fps), stride %d, %zu bytes\n", seconds, frames, (double)frames / seconds, f.stride, buf.size());
        cam.Close();
    }
    CoUninitialize();
    return 0;
}
