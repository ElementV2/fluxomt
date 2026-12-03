// camtest - opens a video capture device through FluxOMT's camera module and reports what it gets.
// Usage: camtest [part of the device name] [seconds]     (no argument: lists the devices)
#include "camera.h"
#include <objbase.h>
#include <cstdio>
#include <cwchar>

int wmain(int argc, wchar_t** argv) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const auto cams = EnumerateCameras();
    if (argc < 2) {
        for (const auto& c : cams) wprintf(L"%ls\n", c.name.c_str());
        return 0;
    }
    const int seconds = argc > 2 ? _wtoi(argv[2]) : 3;
    for (const auto& c : cams) {
        if (!wcsstr(c.name.c_str(), argv[1])) continue;
        wprintf(L"== %ls\n", c.name.c_str());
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
