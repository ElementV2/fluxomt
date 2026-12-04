#include "mire.h"
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <dwmapi.h>
#include <algorithm>
#include <cmath>

namespace {
const wchar_t* const kMireClass = L"FluxOMTMire";
constexpr int kRate = 48000;
constexpr int kBeepFrames = kRate / 10;          // 100 ms
constexpr int kFlashMs = 100;

int64_t Now100ns() {
    const int64_t c = QpcNow(), f = QpcFreq();
    return (c / f) * 10'000'000 + (c % f) * 10'000'000 / f;
}
} // namespace

Mire::Mire(const RECT& screen, const std::wstring& device, int count, int periodMs, int leadMs, const std::wstring& message)
    : device_(device), message_(message), count_(count), period_(periodMs), lead_(leadMs) {
    static bool registered = false;
    HINSTANCE inst = GetModuleHandleW(nullptr);
    if (!registered) {
        WNDCLASSEXW wc{ sizeof(wc) };
        wc.lpfnWndProc = Proc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kMireClass;
        registered = RegisterClassExW(&wc) != 0;
    }
    // A plain window (not one of the interface's): it must appear in the captured picture.
    hwnd_ = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kMireClass, L"FluxOMT - mire", WS_POPUP,
                            screen.left, screen.top, screen.right - screen.left, screen.bottom - screen.top, nullptr, nullptr, inst, this);
    ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
    UpdateWindow(hwnd_);
    thread_ = std::thread([this] { Run(); });
}

Mire::~Mire() {
    quit_ = true;
    if (thread_.joinable()) thread_.join();
    if (hwnd_) DestroyWindow(hwnd_);
}

std::vector<MireEvent> Mire::Events() const { std::lock_guard<std::mutex> lock(mx_); return events_; }
std::wstring Mire::Error() const { std::lock_guard<std::mutex> lock(mx_); return error_; }

LRESULT CALLBACK Mire::Proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
    auto* self = reinterpret_cast<Mire*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        if (self) self->Paint(dc);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void Mire::Paint(HDC dc) {
    RECT r;
    GetClientRect(hwnd_, &r);
    const bool white = white_.load();
    HBRUSH b = CreateSolidBrush(white ? RGB(255, 255, 255) : RGB(0, 0, 0));
    FillRect(dc, &r, b);
    DeleteObject(b);
    if (!white && !message_.empty()) {
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(150, 150, 150));
        HFONT f = CreateFontW(-28, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        HGDIOBJ old = SelectObject(dc, f);
        RECT t = r;
        t.top = r.bottom - 120;
        DrawTextW(dc, message_.c_str(), -1, &t, DT_CENTER | DT_SINGLELINE | DT_VCENTER);
        SelectObject(dc, old);
        DeleteObject(f);
    }
}

void Mire::Run() {
    SetThreadDescription(GetCurrentThread(), L"FluxOMT mire");
    const bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    {
        // the beeps: a playback stream kept full of silence, the beep written into it on demand
        ComPtr<IMMDeviceEnumerator> en;
        ComPtr<IMMDevice> dev;
        ComPtr<IAudioClient> client;
        ComPtr<IAudioRenderClient> render;
        ComPtr<IAudioClock> clock;
        UINT32 bufferFrames = 0;
        bool audio = SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)));
        audio = audio && SUCCEEDED(device_.empty() ? en->GetDefaultAudioEndpoint(eRender, eConsole, &dev) : en->GetDevice(device_.c_str(), &dev));
        audio = audio && SUCCEEDED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.GetAddressOf())));
        WAVEFORMATEX wf{};
        wf.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
        wf.nChannels = 2;
        wf.nSamplesPerSec = kRate;
        wf.wBitsPerSample = 32;
        wf.nBlockAlign = 8;
        wf.nAvgBytesPerSec = kRate * 8;
        audio = audio && SUCCEEDED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                                      500'000, 0, &wf, nullptr));       // 50 ms
        audio = audio && SUCCEEDED(client->GetBufferSize(&bufferFrames));
        audio = audio && SUCCEEDED(client->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void**>(render.GetAddressOf())));
        audio = audio && SUCCEEDED(client->GetService(__uuidof(IAudioClock), reinterpret_cast<void**>(clock.GetAddressOf())));
        UINT64 clockFreq = 0;
        audio = audio && SUCCEEDED(clock->GetFrequency(&clockFreq)) && clockFreq > 0;
        audio = audio && SUCCEEDED(client->Start());
        if (!audio) { std::lock_guard<std::mutex> lock(mx_); error_ = L"sortie audio indisponible"; }

        int64_t written = 0;            // frames handed to the device so far
        int beepLeft = 0, beepPos = 0;
        auto feed = [&]() {
            if (!audio) return;
            UINT32 padding = 0;
            if (FAILED(client->GetCurrentPadding(&padding))) return;
            const UINT32 room = bufferFrames - padding;
            if (!room) return;
            BYTE* p = nullptr;
            if (FAILED(render->GetBuffer(room, &p))) return;
            float* f = reinterpret_cast<float*>(p);
            for (UINT32 i = 0; i < room; i++) {
                float v = 0.0f;
                if (beepLeft > 0) {
                    // 3150 Hz at -14 dBFS, 2 ms fades so it does not click
                    const float env = std::min({ 1.0f, beepPos / 96.0f, beepLeft / 96.0f });
                    v = 0.2f * env * (float)std::sin(2.0 * 3.14159265358979 * 3150.0 * beepPos / kRate);
                    beepPos++; beepLeft--;
                }
                f[2 * i] = v; f[2 * i + 1] = v;
            }
            render->ReleaseBuffer(room, 0);
            written += room;
        };
        // When will frame `index` of the stream be heard? From the device clock, read now.
        auto heardAt = [&](int64_t index) -> int64_t {
            UINT64 pos = 0, qpc = 0;
            if (!audio || FAILED(clock->GetPosition(&pos, &qpc))) return 0;
            const double posFrames = (double)pos * kRate / clockFreq;
            return (int64_t)qpc + (int64_t)std::llround((index - posFrames) * 10'000'000.0 / kRate);
        };
        auto paintNow = [&](bool white) {
            white_ = white;
            HDC dc = GetDC(hwnd_);
            Paint(dc);
            ReleaseDC(hwnd_, dc);
            GdiFlush();
        };
        auto waitUntil = [&](int64_t t100) {
            for (;;) {
                feed();
                const int64_t left = t100 - Now100ns();
                if (left <= 0 || quit_) return;
                Sleep((DWORD)std::clamp<int64_t>(left / 10'000 - 1, 0, 4));
            }
        };

        const int64_t start = Now100ns() + (int64_t)lead_ * 10'000;
        for (int k = 0; k < count_ && !quit_; k++) {
            waitUntil(start + (int64_t)k * period_ * 10'000);
            if (quit_) break;
            // the flash: painted, then the composition that shows it
            paintNow(true);
            DwmFlush();
            MireEvent e;
            e.flash = Now100ns();
            // the beep: from the next frame written; when it will be heard, from the device clock
            feed();
            beepLeft = kBeepFrames; beepPos = 0;
            const int64_t beepIndex = written;
            feed();
            e.beep = heardAt(beepIndex);
            { std::lock_guard<std::mutex> lock(mx_); events_.push_back(e); }
            flashes_++;
            waitUntil(e.flash + (int64_t)kFlashMs * 10'000);
            paintNow(false);
        }
        waitUntil(Now100ns() + 3'000'000);      // the last beep heard out
        if (audio) client->Stop();
    }
    if (com) CoUninitialize();
    done_ = true;
}
