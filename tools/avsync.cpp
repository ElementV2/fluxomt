// avsync - lip-sync test pattern: every 2 seconds a white flash on screen and a short 3150 Hz beep
// on the default playback device, at the same instant. omtprobe measures how far apart they arrive.
// Usage: avsync [seconds]
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <vector>

#pragma comment(lib, "winmm.lib")

int WINAPI WinMain(HINSTANCE inst, HINSTANCE, LPSTR cmd, int) {
    const int seconds = cmd && *cmd ? atoi(cmd) : 20;
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = inst;
    wc.lpszClassName = L"FluxAvSync";
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    RegisterClassW(&wc);
    const int w = 960, h = 540;
    HWND hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST, wc.lpszClassName, L"FluxOMT A/V sync",
                                WS_POPUP | WS_VISIBLE, 40, 40, w, h, nullptr, nullptr, inst, nullptr);
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);

    // 60 ms tone, 5 ms ramps, 48 kHz stereo 16-bit, kept open so each beep starts with minimal delay
    const int rate = 48000, n = rate * 60 / 1000;
    std::vector<int16_t> pcm((size_t)n * 2);
    for (int i = 0; i < n; i++) {
        const double ramp = std::fmin(1.0, std::fmin(i, n - 1 - i) / (rate * 0.005));
        const int16_t v = (int16_t)(8000.0 * ramp * std::sin(2.0 * 3.14159265358979 * 3150.0 * i / rate));
        pcm[2 * i] = v; pcm[2 * i + 1] = v;
    }
    WAVEFORMATEX wf{ WAVE_FORMAT_PCM, 2, (DWORD)rate, (DWORD)rate * 4, 4, 16, 0 };
    HWAVEOUT out = nullptr;
    waveOutOpen(&out, WAVE_MAPPER, &wf, 0, 0, CALLBACK_NULL);
    WAVEHDR hdr{};
    hdr.lpData = reinterpret_cast<LPSTR>(pcm.data());
    hdr.dwBufferLength = (DWORD)(pcm.size() * sizeof(int16_t));
    waveOutPrepareHeader(out, &hdr, sizeof(hdr));

    HDC dc = GetDC(hwnd);
    RECT rc = { 0, 0, w, h };
    const DWORD end = GetTickCount() + seconds * 1000;
    DWORD next = GetTickCount() + 1000;
    bool white = false;
    DWORD whiteUntil = 0;
    while (GetTickCount() < end) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
        const DWORD now = GetTickCount();
        if (now >= next) {
            FillRect(dc, &rc, (HBRUSH)GetStockObject(WHITE_BRUSH));
            GdiFlush();
            waveOutReset(out);
            waveOutWrite(out, &hdr, sizeof(hdr));
            white = true;
            whiteUntil = now + 150;
            next += 2000;
        }
        if (white && now >= whiteUntil) {
            FillRect(dc, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
            white = false;
        }
        Sleep(1);
    }
    waveOutReset(out);
    waveOutUnprepareHeader(out, &hdr, sizeof(hdr));
    waveOutClose(out);
    ReleaseDC(hwnd, dc);
    DestroyWindow(hwnd);
    return 0;
}
