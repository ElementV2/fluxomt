#include "mvrender.h"
#include "ui.h"

#include <d3d11.h>
#include <dxgi1_3.h>
#include <dwrite.h>
#include <dwmapi.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <iterator>
#include <mutex>
#include <thread>
#include <map>

namespace {

struct WakeEvent {
    HANDLE handle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ~WakeEvent() { if (handle) CloseHandle(handle); }
};

std::wstring Fr(double v, int decimals) {
    wchar_t buf[32];
    swprintf_s(buf, L"%.*f", decimals, v);
    for (wchar_t* p = buf; *p; p++) if (*p == L'.') *p = L',';
    return buf;
}

D2D1_COLOR_F White(float alpha = 1.0f) { return D2D1::ColorF(1.0f, 1.0f, 1.0f, alpha); }
D2D1_COLOR_F Black(float alpha = 1.0f) { return D2D1::ColorF(0.0f, 0.0f, 0.0f, alpha); }

// What the renderer keeps for one receiver: its picture (CPU and GPU side) and what was last
// drawn of its state, to tell whether a new frame is needed at all.
struct TileGpu {
    std::shared_ptr<const ReceivedPicture> pic;     // the picture on the bitmap (held: its buffer stays as it is)
    ComPtr<ID2D1Bitmap1> bitmap;
    int bitmapW = 0, bitmapH = 0;
    ReceiverInfo info;
    int meterPx[2] = { -1, -1 };
    std::wstring details;                   // hover text last drawn
    ComPtr<IDWriteTextLayout> nameLayout, hostLayout;
    std::wstring nameText, hostText;
    float nameMax = 0, nameWidth = 0, hostMax = 0, barH = 0;     // what the cached layouts were made for
    bool seen = false;                      // still in the scene (swept otherwise)
};

} // namespace

struct Renderer::Impl {
    HWND window = nullptr;
    std::shared_ptr<WakeEvent> wake = std::make_shared<WakeEvent>();
    HANDLE quit = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::thread thread;

    std::mutex mx;                          // guards `pending` and `pendingNew`
    Scene pending;
    bool pendingNew = false;
    std::atomic<bool> resize{ false };

    // ---- render thread only
    Scene scene;
    ComPtr<ID3D11Device> device;
    ComPtr<IDXGISwapChain1> swap;
    HANDLE frameReady = nullptr;            // signalled when the swap chain can take a new frame
    ComPtr<ID2D1Factory1> factory;
    ComPtr<ID2D1DeviceContext> dc;
    ComPtr<ID2D1Bitmap1> target;
    ComPtr<ID2D1SolidColorBrush> brush;
    int width = 0, height = 0;
    float formatScale = 0;
    ComPtr<IDWriteTextFormat> fmtName, fmtHost, fmtStatus, fmtHint, fmtDetail;
    ComPtr<ID2D1PathGeometry> speakerBody, speakerWaves;       // drawn in a 14 x 12 box
    // per tile: two tiles of one source share the receiver, not their caches (sizes, texts differ)
    std::map<std::pair<const Receiver*, size_t>, TileGpu> gpu;

    ~Impl() { CloseHandle(quit); }

    void ReleaseDevice() {
        gpu.clear();        // bitmaps belong to the device; the pictures come again with the next frames
        speakerBody.Reset(); speakerWaves.Reset();
        brush.Reset(); target.Reset(); dc.Reset(); factory.Reset();
        if (frameReady) { CloseHandle(frameReady); frameReady = nullptr; }
        swap.Reset(); device.Reset();
        width = height = 0;
    }

    bool CreateTarget() {
        ComPtr<IDXGISurface> surface;
        if (FAILED(swap->GetBuffer(0, IID_PPV_ARGS(&surface)))) return false;
        const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f);
        if (FAILED(dc->CreateBitmapFromDxgiSurface(surface.Get(), &props, &target))) return false;
        dc->SetTarget(target.Get());
        return true;
    }

    bool EnsureDevice() {
        if (dc && target) return true;
        ReleaseDevice();
        RECT rc;
        if (!GetClientRect(window, &rc)) return false;
        width = std::max<int>(1, rc.right); height = std::max<int>(1, rc.bottom);

        static const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };
        HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                       levels, ARRAYSIZE(levels), D3D11_SDK_VERSION, &device, nullptr, nullptr);
        if (hr == E_INVALIDARG)     // a system without the 11.1 runtime rejects the first level
            hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                   levels + 1, ARRAYSIZE(levels) - 1, D3D11_SDK_VERSION, &device, nullptr, nullptr);
        if (FAILED(hr))             // no usable GPU (remote session, broken driver): software rendering
            hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                   nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, nullptr);
        if (FAILED(hr)) return false;

        ComPtr<IDXGIDevice1> dxgiDevice;
        ComPtr<IDXGIAdapter> adapter;
        ComPtr<IDXGIFactory2> dxgiFactory;
        if (FAILED(device.As(&dxgiDevice)) || FAILED(dxgiDevice->GetAdapter(&adapter)) ||
            FAILED(adapter->GetParent(IID_PPV_ARGS(&dxgiFactory)))) return false;
        // Our few draws must not queue behind a game's frames (see TuneProcess in viewer.cpp).
        dxgiDevice->SetGPUThreadPriority(7);

        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.Width = width; desc.Height = height;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2;
        desc.Scaling = DXGI_SCALING_STRETCH;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        desc.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
        hr = dxgiFactory->CreateSwapChainForHwnd(device.Get(), window, &desc, nullptr, nullptr, &swap);
        if (FAILED(hr)) {           // before Windows 10
            desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
            hr = dxgiFactory->CreateSwapChainForHwnd(device.Get(), window, &desc, nullptr, nullptr, &swap);
        }
        if (FAILED(hr)) return false;
        dxgiFactory->MakeWindowAssociation(window, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
        ComPtr<IDXGISwapChain2> swap2;
        if (SUCCEEDED(swap.As(&swap2))) {
            // one frame in flight at most: what is drawn is what the next refresh shows
            swap2->SetMaximumFrameLatency(1);
            frameReady = swap2->GetFrameLatencyWaitableObject();
        }

        ComPtr<ID2D1Device> d2dDevice;
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), nullptr, &factory)) ||
            FAILED(factory->CreateDevice(dxgiDevice.Get(), &d2dDevice)) ||
            FAILED(d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &dc))) return false;
        dc->SetDpi(96.0f, 96.0f);       // everything below is in pixels
        dc->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        if (ui::TextParams()) dc->SetTextRenderingParams(ui::TextParams());
        if (FAILED(dc->CreateSolidColorBrush(White(), &brush))) return false;
        return CreateTarget();
    }

    void Resize() {
        RECT rc;
        if (!GetClientRect(window, &rc)) return;
        const int w = std::max<int>(1, rc.right), h = std::max<int>(1, rc.bottom);
        if (w == width && h == height) return;
        dc->SetTarget(nullptr);
        target.Reset();
        if (FAILED(swap->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT)) || !CreateTarget()) {
            ReleaseDevice();
            return;
        }
        width = w; height = h;
    }

    void EnsureFormats() {
        if (formatScale == scene.scale && fmtName) return;
        formatScale = scene.scale;
        const float s = scene.scale;
        auto make = [&](float size, ui::Weight weight, bool centred) {
            ComPtr<IDWriteTextFormat> f;
            f.Attach(ui::NewTextFormat(size * s, weight));
            if (!f) return f;
            f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            f->SetTextAlignment(centred ? DWRITE_TEXT_ALIGNMENT_CENTER : DWRITE_TEXT_ALIGNMENT_LEADING);
            ComPtr<IDWriteInlineObject> sign;
            if (SUCCEEDED(ui::DWrite()->CreateEllipsisTrimmingSign(f.Get(), &sign))) {
                const DWRITE_TRIMMING trim = { DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
                f->SetTrimming(&trim, sign.Get());
            }
            return f;
        };
        fmtName = make(13.0f, ui::Weight::Semibold, false);
        fmtHost = make(12.0f, ui::Weight::Regular, false);
        fmtStatus = make(15.0f, ui::Weight::Medium, true);
        fmtHint = make(12.0f, ui::Weight::Regular, true);
        fmtDetail = make(12.0f, ui::Weight::Regular, false);
        for (auto& g : gpu) { g.second.nameLayout.Reset(); g.second.hostLayout.Reset(); }
    }

    // ---- drawing helpers (pixels)

    void Fill(const D2D1_RECT_F& r, const D2D1_COLOR_F& c) { brush->SetColor(c); dc->FillRectangle(r, brush.Get()); }
    void FillRound(const D2D1_RECT_F& r, float radius, const D2D1_COLOR_F& c) {
        brush->SetColor(c);
        if (radius <= 0.0f) dc->FillRectangle(r, brush.Get());
        else dc->FillRoundedRectangle(D2D1::RoundedRect(r, radius, radius), brush.Get());
    }
    void StrokeRound(D2D1_RECT_F r, float inset, float radius, const D2D1_COLOR_F& c, float width) {
        r.left += inset; r.top += inset; r.right -= inset; r.bottom -= inset;
        brush->SetColor(c);
        if (radius <= 0.0f) dc->DrawRectangle(r, brush.Get(), width);
        else dc->DrawRoundedRectangle(D2D1::RoundedRect(r, radius, radius), brush.Get(), width);
    }
    void Text(const std::wstring& t, IDWriteTextFormat* f, const D2D1_RECT_F& r, const D2D1_COLOR_F& c) {
        if (!f || t.empty() || r.right <= r.left) return;
        brush->SetColor(c);
        dc->DrawText(t.c_str(), (UINT32)t.size(), f, r, brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }

    // A loudspeaker with two sound waves, 14 x 12 units, centred on (cx, cy).
    void DrawSpeaker(float cx, float cy, float unit, const D2D1_COLOR_F& c) {
        if (!speakerBody) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(factory->CreatePathGeometry(&speakerBody)) && SUCCEEDED(speakerBody->Open(&sink))) {
                const D2D1_POINT_2F body[5] = { { 3, 4 }, { 7, 1 }, { 7, 11 }, { 3, 8 }, { 0, 8 } };
                sink->BeginFigure({ 0, 4 }, D2D1_FIGURE_BEGIN_FILLED);
                sink->AddLines(body, 5);
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->Close();
            }
            sink.Reset();
            if (SUCCEEDED(factory->CreatePathGeometry(&speakerWaves)) && SUCCEEDED(speakerWaves->Open(&sink))) {
                sink->BeginFigure({ 9.2f, 3.6f }, D2D1_FIGURE_BEGIN_HOLLOW);
                sink->AddArc(D2D1::ArcSegment({ 9.2f, 8.4f }, { 3.2f, 3.2f }, 0, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
                sink->EndFigure(D2D1_FIGURE_END_OPEN);
                sink->BeginFigure({ 11.0f, 1.8f }, D2D1_FIGURE_BEGIN_HOLLOW);
                sink->AddArc(D2D1::ArcSegment({ 11.0f, 10.2f }, { 5.6f, 5.6f }, 0, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
                sink->EndFigure(D2D1_FIGURE_END_OPEN);
                sink->Close();
            }
        }
        if (!speakerBody || !speakerWaves) return;
        dc->SetTransform(D2D1::Matrix3x2F::Scale(unit, unit) * D2D1::Matrix3x2F::Translation(cx - 7 * unit, cy - 6 * unit));
        brush->SetColor(c);
        dc->FillGeometry(speakerBody.Get(), brush.Get());
        dc->DrawGeometry(speakerWaves.Get(), brush.Get(), 1.3f);
        dc->SetTransform(D2D1::Matrix3x2F::Identity());
    }

    static int MeterPixels(float peak, float widthPx) {
        const float db = peak > 0 ? 20.0f * std::log10(peak) : -100.0f;
        return (int)std::lround(std::clamp((db + 60.0f) / 60.0f, 0.0f, 1.0f) * widthPx);
    }
    static std::wstring Details(const ReceiverInfo& i) {
        std::wstring d = std::to_wstring(i.sourceWidth) + L" × " + std::to_wstring(i.sourceHeight);
        if (i.frameRate > 0) d += L"  ·  " + Fr(i.fps, 0) + L"/" + Fr(i.frameRate, i.frameRate == std::floor(i.frameRate) ? 0 : 2) + L" i/s";
        d += L"  ·  " + Fr(i.mbps, i.mbps < 10 ? 1 : 0) + L" Mb/s";
        d += i.preview ? L"  ·  aperçu" : L"  ·  pleine qualité";
        if (i.networkLoss) d += std::wstring(i.overWifi ? L"  ·  Wi-Fi saturé" : i.saturatedHere ? L"  ·  réseau saturé ici" : L"  ·  émetteur saturé") +
                                (i.lostPercent >= 0.5f ? L"  ·  " + Fr(i.lostPercent, 0) + L" % perdues" : std::wstring());
        return d;
    }

    void DrawTile(const TileView& tv, TileGpu* g) {
        const float s = scene.scale;
        const D2D1_RECT_F r = { (float)tv.rect.left, (float)tv.rect.top, (float)tv.rect.right, (float)tv.rect.bottom };
        const float w = r.right - r.left, h = r.bottom - r.top;
        if (w < 2 || h < 2) return;
        // square, like the pictures they hold
        FillRound(r, 0.0f, Black());

        const ReceiverInfo info = g ? g->info : ReceiverInfo{};
        const bool live = g && g->bitmap && info.state == ReceiverInfo::Live;
        D2D1_RECT_F pic = r;            // the picture when there is one, the tile otherwise
        if (live) {
            // fitted with the proportions of the stream (the preview has the same)
            const float aspect = info.sourceWidth > 0 && info.sourceHeight > 0 ? (float)info.sourceWidth / info.sourceHeight
                                                                               : (float)g->bitmapW / std::max(1, g->bitmapH);
            float pw = w, ph = pw / aspect;
            if (ph > h) { ph = h; pw = ph * aspect; }
            const float cx = (r.left + r.right) * 0.5f, cy = (r.top + r.bottom) * 0.5f;
            const D2D1_RECT_F dst = { std::round(cx - pw / 2), std::round(cy - ph / 2), std::round(cx + pw / 2), std::round(cy + ph / 2) };
            pic = dst;
            // shrinking a full-quality picture a lot needs more than two samples per pixel
            const bool shrink = pw < g->bitmapW * 0.6f;
            dc->PushAxisAlignedClip(r, D2D1_ANTIALIAS_MODE_ALIASED);
            dc->DrawBitmap(g->bitmap.Get(), &dst, 1.0f, shrink ? D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC : D2D1_INTERPOLATION_MODE_LINEAR);
            dc->PopAxisAlignedClip();
        }

        const float cy = (r.top + r.bottom) * 0.5f;
        if (!tv.rx && scene.output) {
            Text(L"Sélectionnez une source dans le Multiviewer", fmtStatus.Get(), { r.left, cy - 11 * s, r.right, cy + 11 * s }, White(0.55f));
        } else if (!tv.rx) {
            // the hint only where it fits whole; a small tile just says it is empty
            if (w >= 230 * s && h >= 70 * s) {
                Text(L"Aucune source", fmtStatus.Get(), { r.left, cy - 22 * s, r.right, cy }, White(0.75f));
                Text(L"Clic droit pour en choisir une", fmtHint.Get(), { r.left, cy + 2 * s, r.right, cy + 22 * s }, White(0.55f));
            } else {
                Text(L"Aucune source", fmtStatus.Get(), { r.left, cy - 11 * s, r.right, cy + 11 * s }, White(0.75f));
            }
        } else if (!live) {
            Text(info.state == ReceiverInfo::NoSignal ? L"Pas de signal" : L"Connexion…", fmtStatus.Get(),
                 { r.left, cy - 11 * s, r.right, cy + 11 * s }, White(0.75f));
        }

        // Full screen is immersive: nothing is drawn over the picture (no name bar, no meters, no
        // details). A tile without a picture still says why.
        const bool overlays = !scene.square;
        // They sit on the picture itself, not on the black around it.
        const D2D1_RECT_F o = pic;
        const float ow = o.right - o.left, oh = o.bottom - o.top;

        // name bar: state, name, host, sound meter
        if (tv.rx && g && overlays) {
            // a thinner bar on a small tile: the picture keeps most of it
            const float bar = (oh >= 140 * s ? 28.0f : oh >= 90 * s ? 22.0f : 18.0f) * s;
            const D2D1_RECT_F strip = { o.left, o.bottom - bar, o.right, o.bottom };
            const float sy = (strip.top + strip.bottom) * 0.5f;
            dc->PushAxisAlignedClip(o, D2D1_ANTIALIAS_MODE_ALIASED);
            Fill(strip, Black(0.59f));
            // yellow while pictures are lost on the way: the network, not the source nor this application
            brush->SetColor(info.state == ReceiverInfo::Live ? (info.networkLoss ? scene.yellow : scene.green)
                            : info.state == ReceiverInfo::Connecting ? scene.yellow : scene.red);
            dc->FillEllipse(D2D1::Ellipse({ strip.left + 14 * s, sy }, 3.5f * s, 3.5f * s), brush.Get());

            // The name comes first: on a narrow tile the meter, then the speaker, give it their room.
            const bool meter = info.audio && ow >= 220 * s;
            const bool speaker = tv.listening && ow >= 140 * s;
            const float meterW = (meter ? 46.0f * s : 0.0f) + (speaker ? 22.0f * s : 0.0f);
            if (speaker) DrawSpeaker(strip.right - (meter ? 64.0f : 22.0f) * s, sy, s, White());
            const float nameMax = std::max(0.0f, ow - 40 * s - meterW);
            if (g->barH != bar) { g->nameLayout.Reset(); g->hostLayout.Reset(); g->barH = bar; }      // laid out for another height
            if (!g->nameLayout || g->nameText != tv.name || g->nameMax != nameMax) {
                g->nameLayout.Reset();
                g->nameText = tv.name; g->nameMax = nameMax; g->nameWidth = 0;
                if (fmtName && nameMax > 0 &&
                    SUCCEEDED(ui::DWrite()->CreateTextLayout(tv.name.c_str(), (UINT32)tv.name.size(), fmtName.Get(), nameMax, bar, &g->nameLayout))) {
                    DWRITE_TEXT_METRICS m{};
                    if (SUCCEEDED(g->nameLayout->GetMetrics(&m))) g->nameWidth = std::min(m.width, nameMax);
                }
            }
            if (g->nameLayout) {
                brush->SetColor(White());
                dc->DrawTextLayout({ strip.left + 24 * s, strip.top }, g->nameLayout.Get(), brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
            // after the name: the computer, or where it saturates while pictures are lost on the way
            const bool saturated = info.networkLoss && info.state == ReceiverInfo::Live;
            const std::wstring after = saturated ? std::wstring(info.overWifi ? L"Wi-Fi saturé" : info.saturatedHere ? L"Réseau saturé ici" : L"Émetteur saturé") : tv.host;
            if (!after.empty() && (ow > 260 * s || (saturated && ow > 150 * s))) {
                const float hostMax = strip.right - 12 * s - meterW - (strip.left + 32 * s + g->nameWidth);
                if (!g->hostLayout || g->hostText != after || g->hostMax != hostMax) {
                    g->hostLayout.Reset();
                    g->hostText = after; g->hostMax = hostMax;
                    if (fmtHost && hostMax > 0)
                        ui::DWrite()->CreateTextLayout(after.c_str(), (UINT32)after.size(), fmtHost.Get(), hostMax, bar, &g->hostLayout);
                }
                if (g->hostLayout && hostMax >= 40 * s) {
                    if (saturated) brush->SetColor(scene.yellow);
                    else brush->SetColor(White(0.55f));
                    dc->DrawTextLayout({ strip.left + 32 * s + g->nameWidth, strip.top }, g->hostLayout.Get(), brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                }
            }
            if (meter) {
                // two bars, -60..0 dBFS: green, yellow above -12, red above -3
                for (int ch = 0; ch < 2; ch++) {
                    const float db = info.peak[ch] > 0 ? 20.0f * std::log10(info.peak[ch]) : -100.0f;
                    const float x = strip.right - 52 * s, y = sy - 4.5f * s + ch * 6.0f * s;
                    Fill({ x, y, x + 40 * s, y + 3 * s }, White(0.16f));
                    const int px = MeterPixels(info.peak[ch], 40.0f * s);
                    if (px > 0) Fill({ x, y, x + px, y + 3 * s }, db > -3 ? scene.red : db > -12 ? scene.yellow : scene.green);
                }
            }
            dc->PopAxisAlignedClip();
        }

        // details while the pointer is over the tile
        if (overlays && (tv.hovered || tv.pinInfo) && g && info.state == ReceiverInfo::Live && !g->details.empty() && ow > 120 * s) {
            const D2D1_RECT_F box = { o.left + 8 * s, o.top + 8 * s, o.right - 8 * s, o.top + 30 * s };
            ComPtr<IDWriteTextLayout> layout;
            float tw = box.right - box.left - 16 * s;
            if (fmtDetail && SUCCEEDED(ui::DWrite()->CreateTextLayout(g->details.c_str(), (UINT32)g->details.size(), fmtDetail.Get(), tw, box.bottom - box.top, &layout))) {
                DWRITE_TEXT_METRICS m{};
                if (SUCCEEDED(layout->GetMetrics(&m))) tw = std::min(tw, m.width);
                FillRound({ box.left, box.top, box.left + tw + 16 * s, box.bottom }, 6 * s, Black(0.63f));
                brush->SetColor(White(0.86f));
                dc->DrawTextLayout({ box.left + 8 * s, box.top }, layout.Get(), brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
        }

        // The frames go around the whole tile, whatever the proportions of the picture inside: the
        // same frame for every tile of a size. A whole number of pixels wide, on pixel edges: no blur.
        // In a window they sit just outside the tile, in the room left around it. In full screen
        // the tiles touch each other and the screen's edges: they sit on the tile's outermost
        // pixels instead, the selection a little thicker so that the source heard can be told.
        const float thick = std::max(1.0f, std::round(3.0f * s)), thin = std::max(1.0f, std::round(2.0f * s));
        if (scene.output) return;
        if (!scene.square) {
            if (tv.dropTarget || tv.focusRing) StrokeRound(r, -thick / 2, 0.0f, scene.accent, thick);
            else if (tv.selected) StrokeRound(r, -thin / 2, 0.0f, scene.accent, thin);
        } else if (tv.dropTarget || tv.focusRing || tv.selected) {
            StrokeRound(r, thick / 2, 0.0f, scene.accent, thick);
        }
    }

    void Run() {
        SetThreadDescription(GetCurrentThread(), L"Multiviewer render");
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        // A source that is listened to shows the picture of the instant its sound is heard: the
        // next one is due at a known time, which this timer wakes the loop for.
        HANDLE dueTimer = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002, TIMER_ALL_ACCESS);     // high resolution
        if (!dueTimer) dueTimer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
        const HANDLE events[3] = { quit, wake->handle, dueTimer };
        int64_t refresh = 166'667;      // the display's refresh period (100 ns units): a picture drawn is seen that much later
        int passes = 0;
        bool sceneChanged = true;
        // Diagnostics: with FLUXOMT_MV_LOG set to a file path, one line per second with the frames
        // presented, the pictures uploaded and the longest gap between two presents.
        wchar_t logPath[MAX_PATH] = {};
        FILE* log = GetEnvironmentVariableW(L"FLUXOMT_MV_LOG", logPath, MAX_PATH) ? _wfopen(logPath, L"a") : nullptr;
        bool armed = false;         // the swap chain said it can take a frame, and none was presented since
        PreciseTimer pacer;
        int64_t lastDraw = 0, minGap = 0;
        int presents = 0, uploads = 0, followN = 0, readyTimeouts = 0, occluded = 0;
        int64_t readyWait = 0, drawTime = 0, presentTime = 0, gpuTime = 0, uploadTime = 0, uploadBytes = 0;
        double composeHz = 0;
        ComPtr<ID3D11Query> gpuDone;
        if (log) {
            using Fn = LONG (WINAPI*)(HANDLE, int*);
            int cls = -1;
            if (HMODULE gdi = GetModuleHandleW(L"gdi32.dll"))
                if (auto fn = reinterpret_cast<Fn>(GetProcAddress(gdi, "D3DKMTGetProcessSchedulingPriorityClass"))) fn(GetCurrentProcess(), &cls);
            fprintf(log, "graphics scheduling class %d (2 normal, 3 above normal, 4 high, 5 realtime)\n", cls);
        }
        double followSum = 0, followMax = 0, followBehind = 0;
        int64_t lastPresent = 0, maxGap = 0, logAt = QpcNow();
        for (;;) {
            if (WaitForMultipleObjects(3, events, FALSE, INFINITE) == WAIT_OBJECT_0) break;
            if (log && passes % 240 != 0) {
                // diagnostics: the rate the desktop is composed at (a game in front can slow it)
                DWM_TIMING_INFO ci{ sizeof(ci) };
                if (SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &ci)) && ci.rateCompose.uiDenominator)
                    composeHz = (double)ci.rateCompose.uiNumerator / ci.rateCompose.uiDenominator;
            }
            if (passes++ % 240 == 0) {
                DWM_TIMING_INFO ti{ sizeof(ti) };
                if (SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &ti)) && ti.qpcRefreshPeriod > 0)
                    refresh = (int64_t)(ti.qpcRefreshPeriod * 10'000'000 / QpcFreq());
            }
            {
                std::lock_guard<std::mutex> lock(mx);
                if (pendingNew) { scene = std::move(pending); pendingNew = false; sceneChanged = true; }
            }
            if (scene.paused) continue;
            if (!EnsureDevice()) {
                // no device right now (driver restart, session change): try again shortly
                if (WaitForSingleObject(quit, 500) == WAIT_OBJECT_0) break;
                SetEvent(wake->handle);
                continue;
            }
            if (resize.exchange(false) || sceneChanged) { Resize(); if (!dc) { SetEvent(wake->handle); continue; } }
            EnsureFormats();
            // Wait until the swap chain wants a frame (just after a refresh), then take the newest
            // pictures: they are on screen at the very next refresh. The signal comes once per
            // frame presented: it is waited for once, and kept if this pass draws nothing.
            if (frameReady && !armed) {
                const int64_t w0 = log ? QpcNow() : 0;
                armed = WaitForSingleObject(frameReady, 100) == WAIT_OBJECT_0;
                if (log) { readyWait += QpcNow() - w0; if (!armed) readyTimeouts++; }
            }
            // A fast display (144, 240 Hz) has nothing to gain from redrawing more often than
            // twice the rate of the fastest source: leave the pictures of one burst time to arrive.
            if (minGap > 0 && lastDraw) {
                const int64_t next = lastDraw + minGap;
                if (QpcNow() < next && !pacer.WaitUntil(next, quit)) break;
            }

            bool changed = sceneChanged;
            bool flashOn = false;       // diagnostics: this pass draws the first white picture of a flash
            float fastest = 0;
            int64_t nextDue = -1;
            for (auto& g : gpu) g.second.seen = false;
            for (size_t ti = 0; ti < scene.tiles.size(); ti++) {
                const TileView& tv = scene.tiles[ti];
                if (!tv.rx) continue;
                TileGpu& g = gpu[{ tv.rx.get(), ti }];
                g.seen = true;
                int64_t dueIn = -1;
                std::shared_ptr<const ReceivedPicture> pic = tv.rx->displayPicture(refresh, &dueIn);
                if (dueIn >= 0 && (nextDue < 0 || dueIn < nextDue)) nextDue = dueIn;
                if (log) {
                    const int64_t age = tv.rx->followAge.load();
                    if (age != INT64_MIN) { followSum += age / 10'000.0; followMax = std::max(followMax, age / 10'000.0); followBehind = tv.rx->followBehind.load() / 10'000.0; followN++; }
                }
                if (pic && !pic->bgra.empty() && (!g.pic || pic->seq != g.pic->seq || !g.bitmap)) {
                    g.pic = std::move(pic);
                    if (!g.bitmap || g.bitmapW != g.pic->width || g.bitmapH != g.pic->height) {
                        g.bitmap.Reset();
                        const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
                            D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f);
                        if (SUCCEEDED(dc->CreateBitmap(D2D1::SizeU(g.pic->width, g.pic->height), nullptr, 0, &props, &g.bitmap))) {
                            g.bitmapW = g.pic->width; g.bitmapH = g.pic->height;
                        }
                    }
                    const int64_t u0 = log ? QpcNow() : 0;
                    if (g.bitmap) g.bitmap->CopyFromMemory(nullptr, g.pic->bgra.data(), g.pic->stride);
                    if (log) { uploadTime += QpcNow() - u0; uploadBytes += (int64_t)g.pic->stride * g.pic->height; }
                    if (log && g.pic->width > 0 && g.pic->height > 0) {
                        static bool wasBright = false;
                        const bool bright = g.pic->bgra[(size_t)(g.pic->height / 2) * g.pic->stride + (size_t)(g.pic->width / 2) * 4 + 1] > 128;
                        if (bright && !wasBright) flashOn = true;
                        wasBright = bright;
                    }
                    uploads++;
                    changed = true;
                }
                const ReceiverInfo info = tv.rx->info();
                const int px[2] = { MeterPixels(info.peak[0], 40.0f * scene.scale), MeterPixels(info.peak[1], 40.0f * scene.scale) };
                const bool metersMoved = !scene.square && (info.audio != g.info.audio || px[0] != g.meterPx[0] || px[1] != g.meterPx[1]);
                if (info.state != g.info.state || metersMoved || info.sourceWidth != g.info.sourceWidth || info.sourceHeight != g.info.sourceHeight ||
                    info.networkLoss != g.info.networkLoss || info.saturatedHere != g.info.saturatedHere || info.overWifi != g.info.overWifi)
                    changed = true;
                g.meterPx[0] = px[0]; g.meterPx[1] = px[1];
                g.info = info;
                fastest = std::max(fastest, info.frameRate);
                std::wstring details = !scene.square && (tv.hovered || tv.pinInfo) && info.state == ReceiverInfo::Live ? Details(info) : std::wstring();
                if (details != g.details) { g.details = std::move(details); changed = true; }
            }
            if (sceneChanged) {
                for (auto it = gpu.begin(); it != gpu.end();) it = it->second.seen ? std::next(it) : gpu.erase(it);
            }
            sceneChanged = false;
            if (nextDue >= 0) {
                LARGE_INTEGER due;
                due.QuadPart = -std::max<int64_t>(1, nextDue);
                SetWaitableTimer(dueTimer, &due, 0, nullptr, nullptr, FALSE);
            } else {
                CancelWaitableTimer(dueTimer);
            }
            minGap = fastest > 0 ? (int64_t)(QpcFreq() / (2.0 * std::clamp(fastest, 24.0f, 120.0f))) - QpcFreq() / 2000 : 0;
            if (!changed) continue;
            lastDraw = QpcNow();

            dc->BeginDraw();
            dc->SetTransform(D2D1::Matrix3x2F::Identity());
            dc->Clear(scene.background);
            for (size_t ti = 0; ti < scene.tiles.size(); ti++) {
                const TileView& tv = scene.tiles[ti];
                auto it = tv.rx ? gpu.find({ tv.rx.get(), ti }) : gpu.end();
                DrawTile(tv, it != gpu.end() ? &it->second : nullptr);
            }
            const int64_t d0 = log ? QpcNow() : 0;
            HRESULT hr = dc->EndDraw();
            const int64_t d1 = log ? QpcNow() : 0;
            if (SUCCEEDED(hr)) hr = swap->Present(1, 0);
            if (log) {
                const int64_t d2 = QpcNow();
                drawTime += d1 - d0; presentTime += d2 - d1;
                if (hr == DXGI_STATUS_OCCLUDED) occluded++;
                // diagnostics: how long the graphics card takes to run what was just sent
                if (!gpuDone) {
                    D3D11_QUERY_DESC qd{ D3D11_QUERY_EVENT, 0 };
                    device->CreateQuery(&qd, &gpuDone);
                }
                ComPtr<ID3D11DeviceContext> immediate;
                device->GetImmediateContext(&immediate);
                if (gpuDone && immediate) {
                    immediate->End(gpuDone.Get());
                    BOOL done = FALSE;
                    while (immediate->GetData(gpuDone.Get(), &done, sizeof(done), 0) == S_FALSE && QpcNow() - d2 < QpcFreq() / 5) Sleep(0);
                    gpuTime += QpcNow() - d2;
                }
            }
            armed = false;
            if (log) {
                const int64_t t = QpcNow();
                if (flashOn) {
                    // when the flash really reached the screen, by the swap chain's own statistics
                    UINT target = 0;
                    swap->GetLastPresentCount(&target);
                    DXGI_FRAME_STATISTICS st{};
                    for (int i = 0; i < 80; i++) {
                        if (SUCCEEDED(swap->GetFrameStatistics(&st)) && st.PresentCount >= target) break;
                        Sleep(1);
                    }
                    fprintf(log, "flash: drawn at %.1f ms, presented at %.1f ms, on screen at %.1f ms (present %u, statistics of %u)\n",
                            lastDraw * 1000.0 / QpcFreq(), t * 1000.0 / QpcFreq(), st.SyncQPCTime.QuadPart * 1000.0 / QpcFreq(), target, st.PresentCount);
                    fflush(log);
                }
                if (lastPresent) maxGap = std::max(maxGap, t - lastPresent);
                lastPresent = t;
                presents++;
                if (t - logAt >= QpcFreq()) {
                    fprintf(log, "tiles %zu  presents %d  uploads %d  longest gap %.1f ms  waited for the swap chain %.0f ms (%d timeouts)  occluded %d  refresh %.1f ms  desktop composed at %.1f Hz  per frame: draw %.1f, present %.1f, graphics card %.1f ms  uploads %.1f ms for %.0f MB\n",
                            scene.tiles.size(), presents, uploads, maxGap * 1000.0 / QpcFreq(), readyWait * 1000.0 / QpcFreq(), readyTimeouts, occluded, refresh / 10'000.0, composeHz,
                            presents ? drawTime * 1000.0 / QpcFreq() / presents : 0.0, presents ? presentTime * 1000.0 / QpcFreq() / presents : 0.0,
                            presents ? gpuTime * 1000.0 / QpcFreq() / presents : 0.0, uploadTime * 1000.0 / QpcFreq(), uploadBytes / 1e6);
                    readyWait = 0; readyTimeouts = 0; occluded = 0; drawTime = presentTime = gpuTime = uploadTime = uploadBytes = 0;
                    if (followN) fprintf(log, "  following the sound: picture %.1f ms older than the sound on average (max %.1f), sound heard %.1f ms after the newest picture, refresh %.1f ms\n",
                                         followSum / followN, followMax, followBehind, refresh / 10'000.0);
                    followN = 0; followSum = 0; followMax = 0;
                    fflush(log);
                    presents = uploads = 0; maxGap = 0; logAt = t;
                }
            }
            if (hr == D2DERR_RECREATE_TARGET || hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
                ReleaseDevice();        // the pictures are uploaded again as they arrive
                sceneChanged = true;
                SetEvent(wake->handle);
            }
        }
        if (log) fclose(log);
        if (dueTimer) CloseHandle(dueTimer);
        // the receivers the scene refers to are released here, before the device
        scene.tiles.clear();
        ReleaseDevice();
    }
};

Renderer::Renderer(HWND window) : d_(new Impl) {
    d_->window = window;
    d_->thread = std::thread([this] { d_->Run(); });
}

Renderer::~Renderer() {
    SetEvent(d_->quit);
    if (d_->thread.joinable()) d_->thread.join();
    {
        std::lock_guard<std::mutex> lock(d_->mx);
        d_->pending.tiles.clear();
    }
    delete d_;
}

void Renderer::setScene(Scene scene) {
    {
        std::lock_guard<std::mutex> lock(d_->mx);
        d_->pending = std::move(scene);
        d_->pendingNew = true;
    }
    SetEvent(d_->wake->handle);
}

void Renderer::resized() {
    d_->resize = true;
    SetEvent(d_->wake->handle);
}

std::function<void()> Renderer::waker() const {
    std::shared_ptr<WakeEvent> wake = d_->wake;
    return [wake] { SetEvent(wake->handle); };
}
