#include "mire.h"
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <dwmapi.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <algorithm>
#include <cmath>
#include <functional>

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
    if (!message_.empty()) {
        // the message: a strip of its own over the bottom of the screen (the flashing window is
        // drawn by Direct3D)
        const int w = std::min<int>(screen.right - screen.left, 1100), h = 64;
        label_ = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kMireClass, L"", WS_POPUP,
                                 (screen.left + screen.right - w) / 2, screen.bottom - h - 40, w, h, nullptr, nullptr, inst, this);
        ShowWindow(label_, SW_SHOWNOACTIVATE);
        UpdateWindow(label_);
    }
    thread_ = std::thread([this] { Run(); });
}

Mire::~Mire() {
    quit_ = true;
    if (thread_.joinable()) thread_.join();
    if (label_) DestroyWindow(label_);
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
        if (self && (hwnd == self->label_ || self->gdi_)) self->Paint(hwnd, dc);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void Mire::Paint(HWND hwnd, HDC dc) {
    RECT r;
    GetClientRect(hwnd, &r);
    const bool white = hwnd == hwnd_ && white_.load();
    HBRUSH b = CreateSolidBrush(white ? RGB(255, 255, 255) : RGB(0, 0, 0));
    FillRect(dc, &r, b);
    DeleteObject(b);
    if (hwnd == label_) {
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(150, 150, 150));
        HFONT f = CreateFontW(-26, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        HGDIOBJ old = SelectObject(dc, f);
        DrawTextW(dc, message_.c_str(), -1, &r, DT_CENTER | DT_SINGLELINE | DT_VCENTER);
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
        // The picture: a small Direct3D surface stretched over the window. Presenting it gives,
        // through the swap chain's statistics, the refresh it was shown on.
        ComPtr<ID3D11Device> gpu;
        ComPtr<ID3D11DeviceContext> ctx;
        ComPtr<IDXGISwapChain1> swap;
        {
            ComPtr<IDXGIDevice> dx;
            ComPtr<IDXGIAdapter> adapter;
            ComPtr<IDXGIFactory2> factory;
            DXGI_SWAP_CHAIN_DESC1 d{};
            d.Width = 16; d.Height = 16;
            d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            d.SampleDesc.Count = 1;
            d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            d.BufferCount = 2;
            d.Scaling = DXGI_SCALING_STRETCH;
            d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            d.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
            const bool ok = SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &gpu, nullptr, &ctx)) &&
                            SUCCEEDED(gpu.As(&dx)) && SUCCEEDED(dx->GetAdapter(&adapter)) && SUCCEEDED(adapter->GetParent(IID_PPV_ARGS(&factory))) &&
                            SUCCEEDED(factory->CreateSwapChainForHwnd(gpu.Get(), hwnd_, &d, nullptr, nullptr, &swap));
            if (ok) factory->MakeWindowAssociation(hwnd_, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
            else { swap.Reset(); gdi_ = true; }
        }
        std::function<void()> keepFeeding;      // set below: the sound goes on while a present is awaited
        // Shows white or black; returns when it reached the screen (100 ns units).
        auto showNow = [&](bool white) -> int64_t {
            white_ = white;
            if (swap) {
                ComPtr<ID3D11Texture2D> back;
                ComPtr<ID3D11RenderTargetView> rtv;
                if (SUCCEEDED(swap->GetBuffer(0, IID_PPV_ARGS(&back))) && SUCCEEDED(gpu->CreateRenderTargetView(back.Get(), nullptr, &rtv))) {
                    const float w[4] = { 1, 1, 1, 1 }, k[4] = { 0, 0, 0, 1 };
                    ctx->ClearRenderTargetView(rtv.Get(), white ? w : k);
                    rtv.Reset(); back.Reset();
                    if (SUCCEEDED(swap->Present(1, 0))) {
                        UINT mine = 0;
                        swap->GetLastPresentCount(&mine);
                        const int64_t f = QpcFreq();
                        for (int i = 0; i < 150; i++) {            // the statistics follow within a refresh or two
                            DXGI_FRAME_STATISTICS st{};
                            if (SUCCEEDED(swap->GetFrameStatistics(&st)) && st.PresentCount >= mine && st.SyncQPCTime.QuadPart > 0) {
                                const int64_t q = st.SyncQPCTime.QuadPart;
                                return (q / f) * 10'000'000 + (q % f) * 10'000'000 / f;
                            }
                            if (keepFeeding) keepFeeding();
                            Sleep(1);
                        }
                        // no statistics (remote session, unusual driver): the composition that follows
                        DwmFlush();
                        return Now100ns();
                    }
                }
            }
            HDC dc = GetDC(hwnd_);
            Paint(hwnd_, dc);
            ReleaseDC(hwnd_, dc);
            GdiFlush();
            DwmFlush();
            return Now100ns();
        };
        auto waitUntil = [&](int64_t t100) {
            for (;;) {
                feed();
                const int64_t left = t100 - Now100ns();
                if (left <= 0 || quit_) return;
                Sleep((DWORD)std::clamp<int64_t>(left / 10'000 - 1, 0, 4));
            }
        };

        keepFeeding = feed;
        showNow(false);
        const int64_t start = Now100ns() + (int64_t)lead_ * 10'000;
        for (int k = 0; k < count_ && !quit_; k++) {
            waitUntil(start + (int64_t)k * period_ * 10'000);
            if (quit_) break;
            // the flash, and the refresh that showed it
            MireEvent e;
            e.flash = showNow(true);
            // the beep: from the next frame written; when it will be heard, from the device clock
            feed();
            beepLeft = kBeepFrames; beepPos = 0;
            const int64_t beepIndex = written;
            feed();
            e.beep = heardAt(beepIndex);
            { std::lock_guard<std::mutex> lock(mx_); events_.push_back(e); }
            flashes_++;
            waitUntil(e.flash + (int64_t)kFlashMs * 10'000);
            showNow(false);
        }
        waitUntil(Now100ns() + 3'000'000);      // the last beep heard out
        if (audio) client->Stop();
    }
    if (com) CoUninitialize();
    done_ = true;
}
