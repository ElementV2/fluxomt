// avsync - lip-sync test pattern: every 2 seconds a white flash on screen and a short 3150 Hz beep
// on the default playback device, at the same instant. omtprobe measures how far apart they arrive.
// Usage: avsync [seconds [period_ms x y width height]]   (2013 ms apart, 960 x 540 at 40,40 by default)
//        avsync calibrate   measures how long after it is asked for the beep really enters Windows'
//                           audio mix (written to avsync-calibration.txt): that much is the tool's
//                           own lateness, to subtract from what omtprobe reports.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdint>
#include <cstdlib>
#include <vector>

#pragma comment(lib, "winmm.lib")

static int64_t Now100ns() {
    LARGE_INTEGER c, f;
    QueryPerformanceCounter(&c); QueryPerformanceFrequency(&f);
    return (c.QuadPart / f.QuadPart) * 10'000'000 + (c.QuadPart % f.QuadPart) * 10'000'000 / f.QuadPart;
}

// Plays the beep a few times while recording what Windows mixes (loopback of the default device),
// and reports the time between the request and the first sample of the beep in the mix.
static int Calibrate(HWAVEOUT out, WAVEHDR* hdr) {
    FILE* report = fopen("avsync-calibration.txt", "w");
    if (!report) return 1;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IMMDeviceEnumerator* en = nullptr; IMMDevice* dev = nullptr; IAudioClient* client = nullptr; IAudioCaptureClient* cap = nullptr;
    WAVEFORMATEX* fmt = nullptr;
    const bool ok =
        SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void**)&en)) &&
        SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) &&
        SUCCEEDED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&client)) &&
        SUCCEEDED(client->GetMixFormat(&fmt)) &&
        SUCCEEDED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, 10'000'000, 0, fmt, nullptr)) &&
        SUCCEEDED(client->GetService(__uuidof(IAudioCaptureClient), (void**)&cap)) && SUCCEEDED(client->Start());
    if (!ok) { fprintf(report, "loopback capture failed\n"); fclose(report); return 2; }
    const int rate = (int)fmt->nSamplesPerSec, nch = fmt->nChannels;
    const int block = rate / 400;       // 2.5 ms, as omtprobe
    const double coeff = 2.0 * std::cos(2.0 * 3.14159265358979 * 3150.0 / rate);
    std::vector<float> mono;
    double sum = 0, sumArrival = 0;
    int found = 0;
    for (int n = 0; n < 8; n++) {
        Sleep(700);
        // drop what was recorded so far
        for (;;) { BYTE* d; UINT32 fr; DWORD fl; if (cap->GetBuffer(&d, &fr, &fl, nullptr, nullptr) != S_OK) break; cap->ReleaseBuffer(fr); }
        const int64_t asked = Now100ns();
        waveOutReset(out);
        waveOutWrite(out, hdr, sizeof(*hdr));
        bool hit = false;
        const int64_t until = asked + 4'000'000;
        while (!hit && Now100ns() < until) {
            BYTE* d; UINT32 fr; DWORD fl; UINT64 devPos = 0, qpc = 0;
            if (cap->GetBuffer(&d, &fr, &fl, &devPos, &qpc) != S_OK) { Sleep(1); continue; }
            const int64_t arrived = Now100ns();
            mono.resize(fr);
            const float* x = (const float*)d;
            for (UINT32 i = 0; i < fr; i++) mono[i] = (fl & AUDCLNT_BUFFERFLAGS_SILENT) ? 0.0f : x[(size_t)i * nch];
            for (UINT32 b0 = 0; !hit && b0 + block <= fr; b0 += block) {
                double s1 = 0, s2 = 0;
                for (int i = 0; i < block; i++) { const double s0 = mono[b0 + i] + coeff * s1 - s2; s2 = s1; s1 = s0; }
                const double amp = 2.0 * std::sqrt(std::fmax(0.0, s1 * s1 + s2 * s2 - coeff * s1 * s2)) / block;
                if (amp > 0.02) {
                    const double byPosition = ((int64_t)qpc + (int64_t)b0 * 10'000'000 / rate - asked) / 10000.0;
                    const double byArrival = (arrived - (int64_t)(fr - b0) * 10'000'000 / rate - asked) / 10000.0;
                    fprintf(report, "beep %d: in the mix %.1f ms after the request (%.1f ms by packet arrival)\n", n + 1, byPosition, byArrival);
                    sum += byPosition; sumArrival += byArrival; found++;
                    hit = true;
                }
            }
            cap->ReleaseBuffer(fr);
        }
        if (!hit) fprintf(report, "beep %d: not heard\n", n + 1);
    }
    if (found) fprintf(report, "mean: %.1f ms (%.1f ms by packet arrival), %d Hz mix\n", sum / found, sumArrival / found, rate);
    fclose(report);
    client->Stop();
    return 0;
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE, LPSTR cmd, int) {
    int seconds = 20, period = 2013, wx = 40, wy = 40, w = 960, h = 540;
    if (cmd && *cmd && !strstr(cmd, "calibrate")) sscanf(cmd, "%d %d %d %d %d %d", &seconds, &period, &wx, &wy, &w, &h);
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = inst;
    wc.lpszClassName = L"FluxAvSync";
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST, wc.lpszClassName, L"FluxOMT A/V sync",
                                WS_POPUP | WS_VISIBLE, wx, wy, w, h, nullptr, nullptr, inst, nullptr);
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
    if (cmd && strstr(cmd, "calibrate")) {
        const int rc = Calibrate(out, &hdr);
        waveOutReset(out);
        waveOutUnprepareHeader(out, &hdr, sizeof(hdr));
        waveOutClose(out);
        return rc;
    }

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
            next += period;    // not a whole number of frames: the flash sweeps through the frame period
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
