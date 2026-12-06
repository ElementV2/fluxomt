// FluxOMT - video engine implementation.
//
// Two threads:
//   * capture thread: paces the stream on an exact rational clock and fetches the newest picture,
//     either from DXGI Desktop Duplication (converted to UYVY on the GPU, then mapped) or from a
//     DirectShow capture device.
//   * sender thread: hands that memory (no copy) to libomt, which VMX-encodes it and sends it.
//     A slow encode or a network hiccup can therefore never disturb pacing.
//
// When nothing changed on screen no GPU work happens: the last picture is simply sent again.
#include "video.h"
#include "camera.h"
#include "overlay.h"
#include "syncprobe.h"
#include "scale.h"
#include "libomt.h"

#include <objbase.h>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <avrt.h>
#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>

#include "convert_vs.h"
#include "convert_ps.h"

namespace {

constexpr int kSlots = 4;

enum class MsgType { New, Repeat, Reset, Idle };     // Idle: the last receiver left

struct Msg {
    MsgType  type = MsgType::Repeat;
    int      slot = -1;
    uint8_t* data = nullptr;
    int      pitch = 0;
    int      w = 0, h = 0;
    PixFmt   fmt = PixFmt::UYVY;
    int      cs = 709;          // colour space of the picture (601 or 709)
    int64_t  ts = 0;
    int64_t  shownLag = INT64_MIN;  // screens: timestamp minus the instant Windows presented this picture (unknown: INT64_MIN)
};

// Sampling right at the instant the source delivers makes ticks alternately see 0 and 2 new
// frames (visible stutter) when the source and the stream run at about the same rate. Watch how
// old the newest frame is when we sample and, if we sit on that edge, move the sampling instant
// by half a frame. Timestamps stay on the tick grid.
struct PhaseGuard {
    int64_t offset = 0, lastShift = 0;
    int hits = 0, window = 0;
    void feed(int64_t age, int64_t period, int64_t interval, int64_t freq) {
        if (age < 0 || period <= 0 || period * 4 < interval * 3) return;
        const int64_t guard = freq / 400;       // 2.5 ms
        if (age < guard || age > period - guard) hits++;
        if (++window < 30) return;
        // 20 of 30 only happens when the phase really sits on the edge; scattered updates land
        // there about a third of the time and must not trigger it.
        const int64_t now = QpcNow();
        if (hits >= 20 && now - lastShift > freq * 2) {
            offset = offset ? 0 : interval / 2;
            lastShift = now;
        }
        hits = window = 0;
    }
};

struct ShaderParams {
    float uvXform[4];
    float rot[4];
    float rotOfs[2];
    float deskSize[2];
    float cursorRect[4];
    int   taps;
    int   linearInput;      // the desktop arrived as linear scRGB (HDR desktop, old duplication API)
    float pipLod;           // the level of the camera's mip chain to read (0: its picture is at its size)
    float pad;
    float pipRect[4];       // the camera laid over the picture: x0, y0, x1, y1 in output pixels (empty: none)
};
static_assert(sizeof(ShaderParams) == 96, "constant buffer layout");


} // namespace

std::wstring MonitorFriendlyName(const wchar_t* gdiName) {
    UINT32 np = 0, nm = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm) != ERROR_SUCCESS) return {};
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(np);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(nm);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths.data(), &nm, modes.data(), nullptr) != ERROR_SUCCESS) return {};
    for (UINT32 i = 0; i < np; i++) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME src{};
        src.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        src.header.size = sizeof(src);
        src.header.adapterId = paths[i].sourceInfo.adapterId;
        src.header.id = paths[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&src.header) != ERROR_SUCCESS) continue;
        if (wcscmp(src.viewGdiDeviceName, gdiName) != 0) continue;
        DISPLAYCONFIG_TARGET_DEVICE_NAME tgt{};
        tgt.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
        tgt.header.size = sizeof(tgt);
        tgt.header.adapterId = paths[i].targetInfo.adapterId;
        tgt.header.id = paths[i].targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&tgt.header) == ERROR_SUCCESS) return tgt.monitorFriendlyDeviceName;
    }
    return {};
}

std::vector<DisplayInfo> EnumerateDisplays() {
    std::vector<DisplayInfo> out;
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return out;
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT a = 0; factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; a++) {
        ComPtr<IDXGIOutput> output;
        for (UINT o = 0; adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; o++) {
            DXGI_OUTPUT_DESC desc{};
            if (SUCCEEDED(output->GetDesc(&desc)) && desc.AttachedToDesktop) {
                DisplayInfo info;
                info.deviceName = desc.DeviceName;
                info.left = desc.DesktopCoordinates.left;
                info.top = desc.DesktopCoordinates.top;
                info.width = desc.DesktopCoordinates.right - desc.DesktopCoordinates.left;
                info.height = desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top;
                DEVMODEW dm{};
                dm.dmSize = sizeof(dm);
                if (EnumDisplaySettingsW(desc.DeviceName, ENUM_CURRENT_SETTINGS, &dm)) info.hz = (int)dm.dmDisplayFrequency;
                std::wstring name = MonitorFriendlyName(desc.DeviceName);
                if (name.empty()) name = L"Écran " + std::to_wstring(out.size() + 1);
                wchar_t buf[256];
                if (info.hz > 0) swprintf_s(buf, L"%s  ·  %d×%d  ·  %d Hz", name.c_str(), info.width, info.height, info.hz);
                else swprintf_s(buf, L"%s  ·  %d×%d", name.c_str(), info.width, info.height);
                info.label = buf;
                out.push_back(std::move(info));
            }
            output.Reset();
        }
        adapter.Reset();
    }
    // Two identical monitors have the same label: tell them apart by where they are.
    for (size_t i = 0; i < out.size(); i++) {
        std::vector<size_t> same;
        for (size_t j = 0; j < out.size(); j++) if (out[j].label == out[i].label) same.push_back(j);
        if (same.size() < 2) continue;
        const bool sideBySide = [&] {
            for (size_t a : same) for (size_t b : same) if (a != b && out[a].left == out[b].left) return false;
            return true;
        }();
        std::sort(same.begin(), same.end(), [&](size_t a, size_t b) {
            return sideBySide ? out[a].left < out[b].left : out[a].top < out[b].top;
        });
        const std::wstring base = out[i].label;
        for (size_t k = 0; k < same.size(); k++) {
            std::wstring where;
            if (same.size() == 2) where = sideBySide ? (k == 0 ? L"à gauche" : L"à droite") : (k == 0 ? L"en haut" : L"en bas");
            else if (same.size() == 3 && sideBySide) where = k == 0 ? L"à gauche" : k == 1 ? L"au centre" : L"à droite";
            else where = L"n° " + std::to_wstring(k + 1);
            out[same[k]].label = base + L"  ·  " + where;
        }
    }
    return out;
}

struct VideoEngine::Impl {
    VideoStats* stats = nullptr;
    omt_send_t* sender = nullptr;
    VideoConfig cfg;
    int64_t     origin = 0;
    int64_t     freq = 1;
    int64_t     interval = 1;

    HANDLE      stopEvent = nullptr;
    std::thread capThread, encThread;

    // capture -> encoder queue, and slots handed back by the encoder
    std::mutex              mx;
    std::condition_variable cv, cvAck;
    std::deque<Msg>         queue;
    std::vector<int>        returned;
    bool                    encQuit = false;
    bool                    resetAck = false;

    enum SlotState { Free, Pending, Busy } slotState[kSlots] = {};
    std::atomic<bool> receivers{ false };       // updated once per tick by the capture thread
    std::atomic<int64_t>* delay = nullptr;      // picture delay in 100 ns units, owned by the VideoEngine
    std::atomic<bool>* thumbs = nullptr;        // a preview is wanted (capture devices)
    std::mutex thumbMx;
    std::vector<uint8_t> thumbPix, thumbScratch, thumbWork;
    int thumbW = 0, thumbH = 0;
    bool thumbFresh = false;
    int64_t lastThumb = 0;

    // A preview of a captured frame, at most five a second. Capture thread.
    void Thumb(const uint8_t* data, const CameraFrame& f) {
        const int64_t now = QpcNow();
        if (now - lastThumb < freq / 5) return;
        lastThumb = now;
        int w = 0, h = 0;
        const int cs = f.colorSpace ? f.colorSpace : (f.height >= 720 ? 709 : 601);
        MakeThumbnail(data, f.width, f.height, f.stride, f.fmt, cs, cfg.outW, cfg.outH, 320, 180, thumbWork, w, h);
        if (!w) return;
        std::lock_guard<std::mutex> lock(thumbMx);
        std::swap(thumbPix, thumbWork);
        thumbW = w; thumbH = h;
        thumbFresh = true;
    }
    // synchronisation measurement
    std::atomic<bool> measuring{ false };
    std::mutex probeMx;
    std::shared_ptr<SyncProbe> probe;
    int64_t nextPoll = 0;                       // capture thread: tick of the next look at the connections
    bool    watched = false;
    std::vector<int> scratch;                   // capture thread: swapped with `returned`, keeps its capacity

    // Direct3D (capture thread only)
    ComPtr<IDXGIFactory1>          factory;
    ComPtr<ID3D11Device>           dev;
    ComPtr<ID3D11DeviceContext>    ctx;
    ComPtr<IDXGIOutput>            output;
    ComPtr<IDXGIOutputDuplication> dup;
    ComPtr<ID3D11VertexShader>     vs;
    ComPtr<ID3D11PixelShader>      ps;
    ComPtr<ID3D11Buffer>           cb;
    ComPtr<ID3D11SamplerState>     sampler;
    ComPtr<ID3D11RasterizerState>  raster;
    ComPtr<ID3D11ShaderResourceView> blankSrv;

    DXGI_MODE_ROTATION rotation = DXGI_MODE_ROTATION_IDENTITY;
    ComPtr<ID3D11Texture2D>          desk;
    ComPtr<ID3D11ShaderResourceView> deskSrv;
    int  texW = 0, texH = 0;
    DXGI_FORMAT texFmt = DXGI_FORMAT_UNKNOWN;
    int  dupFailures = 0;
    int64_t lastInitAttempt = 0;
    int64_t refreshQpc = 0;         // display refresh period, in QPC units

    ComPtr<ID3D11Texture2D>        rt;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11Texture2D>        staging[kSlots];
    int outW = 0, outH = 0;
    int64_t deskPresent = 0;            // QPC time Windows presented the desktop picture now held
    int64_t slotPresent[kSlots] = {};

    // the camera laid over the screen: its picture at its size on screen, in a texture
    ComPtr<ID3D11Texture2D>          pipTex;
    ComPtr<ID3D11ShaderResourceView> pipSrv;
    int      pipW = 0, pipH = 0;
    bool     pipMips = false;            // pipTex is the camera's own picture with its mip chain
    float    pipLod = 0;                 // the level of it matching the camera's size in the output
    uint64_t pipSeq = 0;
    RECT     pipRect{};                 // where it is drawn in the output (empty: not drawn)
    std::vector<uint8_t> pipFrame, pipScaled, pipBgra;

    // pointer
    ComPtr<ID3D11ShaderResourceView> curColor, curXor;
    int   curW = 0, curH = 0;
    POINT curPos{};
    bool  curVisible = false;
    std::vector<uint8_t> shapeBuf;

    // camera mode: frames live in plain memory
    std::vector<uint8_t> cpuSlot[kSlots];

    // why the source is not delivering, for the interface
    std::mutex   errMx;
    std::wstring captureError;
    void SetError(const std::wstring& text) {
        std::lock_guard<std::mutex> lock(errMx);
        captureError = text;
    }
    bool CaptureErrorIs(const wchar_t* text) {
        std::lock_guard<std::mutex> lock(errMx);
        return captureError == text;
    }

    // ---------------------------------------------------------------- clock

    // Split so that neither product can overflow, whatever the uptime.
    // Who is connected is asked about ten times a second: a call into libomt on every tick of the
    // pacing thread is not needed. The sender thread is told when the last receiver leaves, so
    // that nothing stale waits in its delay queue for the next one.
    bool PollReceivers(int64_t tick) {
        if (tick >= nextPoll) {
            nextPoll = tick + std::max<int64_t>(1, cfg.fpsN / ((int64_t)cfg.fpsD * 10));
            const bool now = omt_send_connections(sender) > 0 || measuring.load(std::memory_order_relaxed);
            if (watched && !now) { Msg m; m.type = MsgType::Idle; Post(m); }
            watched = now;
            receivers.store(now, std::memory_order_relaxed);
        }
        return watched;
    }

    int64_t TickQpc(int64_t tick) const {
        return origin + (tick / cfg.fpsN) * cfg.fpsD * freq + (tick % cfg.fpsN) * cfg.fpsD * freq / cfg.fpsN;
    }
    int64_t TimestampOf(int64_t tick) const {
        return kTimestampBase + (tick / cfg.fpsN) * cfg.fpsD * kTicksPerSecond +
               (tick % cfg.fpsN) * cfg.fpsD * kTicksPerSecond / cfg.fpsN;
    }

    // The timestamp of a desktop picture is the instant Windows presented it, which comes with the
    // picture: that keeps it lined up with the sound, dated when it is heard. (The delay between
    // the presentation and the tick that samples it is anything from nothing, on a screen that
    // changes all the time, to more than a frame for a lone change: no fixed figure fits.)
    // Without that instant (the same picture sent again, only the pointer moved), the tick less
    // the longest such delay seen lately (two intervals until known): a picture sent again must
    // not be dated after a change that happened meanwhile and has not been handed over yet.
    int64_t ScreenStamp(int64_t tick) const {
        return TimestampOf(tick) - stampBack * kTicksPerSecond / freq;
    }
    int64_t lastStamp = INT64_MIN, lastPresentUsed = 0;
    int64_t Later(int64_t ts) {             // timestamps only move forward, by a quarter of a frame at least
        const int64_t step = kTicksPerSecond * cfg.fpsD / cfg.fpsN / 4;
        if (lastStamp != INT64_MIN && ts < lastStamp + step) ts = lastStamp + step;
        lastStamp = ts;
        return ts;
    }
    int64_t StampNew(int slot, int64_t tick) {
        // new without a new desktop picture (the camera laid over it, the pointer): what changed
        // did so since the previous tick, half an interval ago on average
        int64_t ts = TimestampOf(tick) - kTicksPerSecond * cfg.fpsD / cfg.fpsN / 2;
        const int64_t p = slotPresent[slot];
        if (p && p != lastPresentUsed) {
            lastPresentUsed = p;
            const int64_t exact = kTimestampBase + (int64_t)((double)(p - origin) * kTicksPerSecond / freq);
            // a sane instant: within 100 ms before its tick (a stall apart)
            if (exact <= TimestampOf(tick) + kTicksPerSecond * cfg.fpsD / cfg.fpsN && exact >= TimestampOf(tick) - kTicksPerSecond / 10) ts = exact;
        }
        return Later(ts);
    }
    int64_t StampRepeat(int64_t tick) { return Later(ScreenStamp(tick)); }
    int64_t stampBack = 0;                      // QPC units; set from the interval at start
    int64_t ageMin = INT64_MAX, ageSum = 0, ageMax = 0;     // of the new pictures of the current window, against their tick
    int     ageCount = 0;
    bool    ageKnown = false;
    void TrackPresent(int64_t tick) {
        const int64_t age = TickQpc(tick) - deskPresent;
        if (!deskPresent || age < -interval || age > freq / 5) return;      // no clock, or a stall
        ageMin = std::min(ageMin, age);
        ageMax = std::max(ageMax, age);
        ageSum += age;
        // a longer delay than known counts at once; a shorter one only after a window without it
        const int64_t reach = std::clamp<int64_t>(age + interval / 4, 0, freq / 10);
        if (reach > stampBack) stampBack = reach;
        if (++ageCount < (ageKnown ? 240 : 8)) return;
        const int64_t back = std::clamp<int64_t>(std::max(ageMax + interval / 4, interval), 0, freq / 10);
        if (back < stampBack) stampBack -= (stampBack - back) / 4;
        ageMax = 0;
        ageKnown = true;
        stats->stampBackMicros = (int)(stampBack * 1'000'000 / freq);
        stats->ageMinMicros = (int)(ageMin * 1'000'000 / freq);
        stats->ageMeanMicros = (int)(ageSum / ageCount * 1'000'000 / freq);
        stats->ageWindows++;
        ageMin = INT64_MAX; ageSum = 0; ageCount = 0;
    }

    // ---------------------------------------------------------------- device

    void ReleaseDevice() {
        DrainEncoder();
        if (ctx) {
            for (int i = 0; i < kSlots; i++)
                if (slotState[i] == Busy && staging[i]) ctx->Unmap(staging[i].Get(), 0);
        }
        for (auto& s : slotState) s = Free;
        for (auto& s : staging) s.Reset();
        rt.Reset(); rtv.Reset();
        desk.Reset(); deskSrv.Reset();
        curColor.Reset(); curXor.Reset();
        pipTex.Reset(); pipSrv.Reset(); pipW = pipH = 0; pipMips = false; pipLod = 0; pipSeq = 0; pipRect = {};
        blankSrv.Reset(); raster.Reset(); sampler.Reset(); cb.Reset(); ps.Reset(); vs.Reset();
        dup.Reset(); output.Reset();
        if (ctx) { ctx->ClearState(); ctx->Flush(); }
        ctx.Reset(); dev.Reset(); factory.Reset();
        outW = outH = texW = texH = 0;
        curVisible = false;
        stats->captureOk = false;
    }

    enum class InitResult { Ok, NoDisplay, GpuFailure };

    InitResult InitDevice() {
        factory.Reset();
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return InitResult::GpuFailure;

        ComPtr<IDXGIAdapter1> adapter;
        ComPtr<IDXGIOutput> found;
        ComPtr<IDXGIAdapter1> a;
        for (UINT ai = 0; !found && factory->EnumAdapters1(ai, &a) != DXGI_ERROR_NOT_FOUND; ai++) {
            ComPtr<IDXGIOutput> o;
            for (UINT oi = 0; a->EnumOutputs(oi, &o) != DXGI_ERROR_NOT_FOUND; oi++) {
                DXGI_OUTPUT_DESC desc{};
                if (SUCCEEDED(o->GetDesc(&desc)) && desc.AttachedToDesktop &&
                    (cfg.displayName.empty() || cfg.displayName == desc.DeviceName)) {
                    found = o; adapter = a;
                    break;
                }
                o.Reset();
            }
            a.Reset();
        }
        // Windows can renumber \\.\DISPLAYn after a driver update: then look for the same monitor
        // by its name, but only when exactly one connected monitor carries it.
        if (!found && !cfg.displayFriendly.empty()) {
            int matches = 0;
            for (UINT ai = 0; factory->EnumAdapters1(ai, &a) != DXGI_ERROR_NOT_FOUND; ai++) {
                ComPtr<IDXGIOutput> o;
                for (UINT oi = 0; a->EnumOutputs(oi, &o) != DXGI_ERROR_NOT_FOUND; oi++) {
                    DXGI_OUTPUT_DESC desc{};
                    if (SUCCEEDED(o->GetDesc(&desc)) && desc.AttachedToDesktop && MonitorFriendlyName(desc.DeviceName) == cfg.displayFriendly) {
                        if (++matches == 1) { found = o; adapter = a; }
                    }
                    o.Reset();
                }
                a.Reset();
            }
            if (matches != 1) { found.Reset(); adapter.Reset(); }
        }
        // The chosen display is gone (asleep, unplugged, KVM): never fall back to another screen,
        // that would put the wrong picture on air. Keep the last image and wait for it to return.
        if (!found) { factory.Reset(); return InitResult::NoDisplay; }

        // The duplication must live on the adapter that drives the display (matters on laptops).
        static const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
                                                    D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };
        D3D_FEATURE_LEVEL got{};
        HRESULT hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, levels, ARRAYSIZE(levels),
                                       D3D11_SDK_VERSION, &dev, &got, &ctx);
        if (hr == E_INVALIDARG)   // pre-11.1 runtime
            hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, levels + 1, ARRAYSIZE(levels) - 1,
                                   D3D11_SDK_VERSION, &dev, &got, &ctx);
        if (FAILED(hr)) { dev.Reset(); ctx.Reset(); factory.Reset(); return InitResult::GpuFailure; }

        // Keep our (tiny) GPU workload ahead of a game that is saturating the GPU.
        ComPtr<IDXGIDevice> dxgiDev;
        if (SUCCEEDED(dev.As(&dxgiDev))) dxgiDev->SetGPUThreadPriority(7);

        bool ok = SUCCEEDED(dev->CreateVertexShader(g_convertVS, sizeof(g_convertVS), nullptr, &vs)) &&
                  SUCCEEDED(dev->CreatePixelShader(g_convertPS, sizeof(g_convertPS), nullptr, &ps));
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = sizeof(ShaderParams);
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        ok = ok && SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &cb));
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        ok = ok && SUCCEEDED(dev->CreateSamplerState(&sd, &sampler));
        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = TRUE;
        ok = ok && SUCCEEDED(dev->CreateRasterizerState(&rd, &raster));
        if (ok) {
            const uint32_t zero = 0;
            blankSrv = MakeTexture(1, 1, &zero);
            ok = blankSrv != nullptr;
        }
        if (!ok) { ReleaseDevice(); return InitResult::GpuFailure; }

        output = found;
        dupFailures = 0;
        CreateDup();   // may fail on the secure desktop; Sample() retries
        return InitResult::Ok;
    }

    bool CreateDup() {
        dup.Reset();
        HRESULT hr = E_FAIL, h1 = E_FAIL;
        ComPtr<IDXGIOutput5> o5;
        if (SUCCEEDED(output.As(&o5))) {
            // Asking for BGRA8 only makes Windows hand us an SDR image even on an HDR desktop.
            const DXGI_FORMAT formats[] = { DXGI_FORMAT_B8G8R8A8_UNORM };
            hr = h1 = o5->DuplicateOutput1(dev.Get(), 0, ARRAYSIZE(formats), formats, &dup);
        }
        if (FAILED(hr)) {
            ComPtr<IDXGIOutput1> o1;
            if (SUCCEEDED(output.As(&o1))) hr = o1->DuplicateOutput(dev.Get(), &dup);
        }
        if (FAILED(hr)) {
            dup.Reset();
            dupFailures++;
            // refused on this card for good (not the lock screen): a laptop running us on the card
            // that does not drive the screen
            if (hr == DXGI_ERROR_UNSUPPORTED && (h1 == DXGI_ERROR_UNSUPPORTED || h1 == E_FAIL) && dupFailures >= 2) SetError(L"cross-gpu");
            return false;
        }
        if (CaptureErrorIs(L"cross-gpu")) SetError(L"");
        DXGI_OUTDUPL_DESC dd{};
        dup->GetDesc(&dd);
        rotation = dd.Rotation;
        refreshQpc = dd.ModeDesc.RefreshRate.Numerator
            ? freq * dd.ModeDesc.RefreshRate.Denominator / dd.ModeDesc.RefreshRate.Numerator : 0;
        // Geometry may have changed with the new duplication: take a fresh copy before rendering again.
        desk.Reset(); deskSrv.Reset();
        dupFailures = 0;
        return true;
    }

    ComPtr<ID3D11ShaderResourceView> MakeTexture(int w, int h, const uint32_t* bgra) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_IMMUTABLE;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init{ bgra, (UINT)w * 4, 0 };
        ComPtr<ID3D11Texture2D> tex;
        ComPtr<ID3D11ShaderResourceView> srv;
        if (SUCCEEDED(dev->CreateTexture2D(&td, &init, &tex))) dev->CreateShaderResourceView(tex.Get(), nullptr, &srv);
        return srv;
    }

    // ---------------------------------------------------------------- pointer

    void BuildCursor(const DXGI_OUTDUPL_POINTER_SHAPE_INFO& si) {
        const int w = (int)si.Width;
        const int h = si.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME ? (int)si.Height / 2 : (int)si.Height;
        if (w <= 0 || h <= 0 || w > 1024 || h > 1024) return;
        std::vector<uint32_t> color((size_t)w * h), xr((size_t)w * h);
        const uint8_t* src = shapeBuf.data();
        const size_t have = shapeBuf.size();
        if (si.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME) {
            if ((size_t)si.Pitch * h * 2 > have) return;
            for (int y = 0; y < h; y++) {
                const uint8_t* andRow = src + (size_t)y * si.Pitch;
                const uint8_t* xorRow = src + (size_t)(y + h) * si.Pitch;
                for (int x = 0; x < w; x++) {
                    const uint8_t bit = (uint8_t)(0x80 >> (x & 7));
                    const bool a = (andRow[x >> 3] & bit) != 0;
                    const bool o = (xorRow[x >> 3] & bit) != 0;
                    const size_t i = (size_t)y * w + x;
                    if (!a) { color[i] = o ? 0xFFFFFFFFu : 0xFF000000u; xr[i] = 0; }
                    else    { color[i] = 0; xr[i] = o ? 0x00FFFFFFu : 0; }
                }
            }
        } else {
            if ((size_t)si.Pitch * h > have) return;
            const bool masked = si.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR;
            for (int y = 0; y < h; y++) {
                const uint32_t* row = reinterpret_cast<const uint32_t*>(src + (size_t)y * si.Pitch);
                for (int x = 0; x < w; x++) {
                    const uint32_t px = row[x];
                    const size_t i = (size_t)y * w + x;
                    if (!masked)               { color[i] = px; xr[i] = 0; }
                    else if ((px >> 24) == 0)  { color[i] = px | 0xFF000000u; xr[i] = 0; }
                    else                       { color[i] = 0; xr[i] = px & 0x00FFFFFFu; }
                }
            }
        }
        auto c = MakeTexture(w, h, color.data());
        auto x = MakeTexture(w, h, xr.data());
        if (c && x) { curColor = c; curXor = x; curW = w; curH = h; }
    }

    // ---------------------------------------------------------------- capture

    // Pulls whatever the desktop produced since the last tick. Returns true when the picture changed.
    // `presentAge` receives how long ago (QPC units) the newest desktop frame was presented, or -1.
    bool Sample(bool& deviceLost, int64_t& presentAge) {
        presentAge = -1;
        if (!dup) {
            const int64_t now = QpcNow();
            if (now - lastInitAttempt < (dupFailures < 8 ? freq / 4 : freq)) return false;
            lastInitAttempt = now;
            if (!CreateDup()) {
                // Lock screen, UAC prompt and disconnected sessions refuse duplication for as long as
                // they last: just keep waiting. Only a dead device or a changed display topology
                // justifies rebuilding everything.
                if (dev->GetDeviceRemovedReason() != S_OK || (dupFailures >= 4 && factory && !factory->IsCurrent()))
                    deviceLost = true;
                return false;
            }
        }
        DXGI_OUTDUPL_FRAME_INFO info{};
        ComPtr<IDXGIResource> res;
        HRESULT hr = dup->AcquireNextFrame(0, &info, &res);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) return false;
        if (FAILED(hr)) {
            // ACCESS_LOST: mode switch, UAC secure desktop, fullscreen transition... recreate and carry on.
            dup.Reset();
            stats->captureOk = false;
            if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) deviceLost = true;
            return false;
        }

        bool changed = false;
        if (info.LastPresentTime.QuadPart != 0 || !desk) {
            if (info.LastPresentTime.QuadPart != 0) { presentAge = QpcNow() - info.LastPresentTime.QuadPart; deskPresent = info.LastPresentTime.QuadPart; }
            ComPtr<ID3D11Texture2D> tex;
            if (SUCCEEDED(res.As(&tex))) {
                D3D11_TEXTURE2D_DESC td{};
                tex->GetDesc(&td);
                if (!desk || (int)td.Width != texW || (int)td.Height != texH || td.Format != texFmt) {
                    desk.Reset(); deskSrv.Reset();
                    D3D11_TEXTURE2D_DESC dd{};
                    dd.Width = td.Width; dd.Height = td.Height; dd.MipLevels = 1; dd.ArraySize = 1;
                    dd.Format = td.Format;
                    dd.SampleDesc.Count = 1;
                    dd.Usage = D3D11_USAGE_DEFAULT;
                    dd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                    if (SUCCEEDED(dev->CreateTexture2D(&dd, nullptr, &desk)) &&
                        SUCCEEDED(dev->CreateShaderResourceView(desk.Get(), nullptr, &deskSrv))) {
                        texW = (int)td.Width; texH = (int)td.Height; texFmt = td.Format;
                    } else {
                        desk.Reset(); deskSrv.Reset();
                    }
                }
                if (desk) {
                    ctx->CopyResource(desk.Get(), tex.Get());
                    changed = true;
                }
            }
        }
        if (cfg.cursor) {
            if (info.LastMouseUpdateTime.QuadPart != 0) {
                const bool vis = info.PointerPosition.Visible != FALSE;
                const POINT p = info.PointerPosition.Position;
                if (vis != curVisible || (vis && (p.x != curPos.x || p.y != curPos.y))) changed = true;
                curVisible = vis;
                curPos = p;
            }
            if (info.PointerShapeBufferSize > 0) {
                shapeBuf.resize(info.PointerShapeBufferSize);
                UINT required = 0;
                DXGI_OUTDUPL_POINTER_SHAPE_INFO si{};
                if (SUCCEEDED(dup->GetFramePointerShape((UINT)shapeBuf.size(), shapeBuf.data(), &required, &si))) {
                    BuildCursor(si);
                    changed = true;
                }
            }
        }
        dup->ReleaseFrame();
        stats->captureOk = true;
        return changed && desk.Get() != nullptr;
    }

    bool EnsureTargets(int w, int h) {
        if (rt && w == outW && h == outH) return true;
        DrainEncoder();
        for (int i = 0; i < kSlots; i++) {
            if (slotState[i] == Busy && staging[i]) ctx->Unmap(staging[i].Get(), 0);
            slotState[i] = Free;
            staging[i].Reset();
        }
        rt.Reset(); rtv.Reset();
        outW = outH = 0;

        D3D11_TEXTURE2D_DESC td{};
        td.Width = (UINT)w / 2; td.Height = (UINT)h; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, &rt))) return false;
        if (FAILED(dev->CreateRenderTargetView(rt.Get(), nullptr, &rtv))) return false;
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        for (auto& s : staging)
            if (FAILED(dev->CreateTexture2D(&td, nullptr, &s))) return false;
        outW = w; outH = h;
        stats->width = w; stats->height = h;
        return true;
    }

    // The camera laid over the screen: its newest picture goes into a texture the conversion pass
    // reads. A BGRX picture (most webcams, their MJPEG decoded) goes as it is, with its mip chain
    // made on the GPU: the pass reads the level matching the camera's size in the output, a 2:1
    // box average per level as the CPU scaler does, at no CPU cost. Other formats are resized and
    // converted on the CPU first. True when what is drawn changed (a new picture, or it moved).
    bool UpdatePip() {
        OverlayCamera* o = cfg.overlay.get();
        if (!o || outW <= 0 || outH <= 0 || o->Device().empty()) {
            const bool was = pipRect.right > pipRect.left;
            pipRect = {};
            return was;
        }
        const RECT r = o->RectIn(outW, outH);
        const int w = r.right - r.left, h = r.bottom - r.top;
        CameraFrame f;
        const bool fresh = o->Frame(pipSeq, pipFrame, f);
        const bool moved = r.left != pipRect.left || r.top != pipRect.top || r.right != pipRect.right || r.bottom != pipRect.bottom;
        if (!fresh) {
            // moved or resized between two pictures: the last one, stretched, until the next
            if (!moved || !pipSrv) return false;
            pipRect = r;
            return true;
        }
        if (f.fmt == PixFmt::BGRX && f.width >= w && f.height >= h) {
            // as it is: the GPU makes the smaller levels
            if (!pipTex || !pipMips || pipW != f.width || pipH != f.height) {
                if (!MakePipTexture(f.width, f.height, true)) return false;
            }
            ctx->UpdateSubresource(pipTex.Get(), 0, nullptr, pipFrame.data(), (UINT)f.stride, 0);
            ctx->GenerateMips(pipSrv.Get());
            // the level just larger than the size in the output (the sampler takes the nearest level):
            // the remaining reduction, under 2:1, is a bilinear read
            pipLod = std::floor(std::max(0.0f, std::log2(std::max((float)f.width / w, (float)f.height / h))));
        } else {
            int stride = 0;
            PixFmt fmt;
            if (!ScaleFrame(pipFrame.data(), f.width, f.height, f.stride, f.fmt, w, h, pipScaled, stride, fmt)) return false;
            const int cs = f.colorSpace ? f.colorSpace : (f.height >= 720 ? 709 : 601);
            int tw = 0, th = 0;
            MakeThumbnail(pipScaled.data(), w, h, stride, fmt, cs, w, h, w, h, pipBgra, tw, th);
            if (tw != w || th != h) return false;
            if (!pipTex || pipMips || pipW != w || pipH != h) {
                if (!MakePipTexture(w, h, false)) return false;
            }
            ctx->UpdateSubresource(pipTex.Get(), 0, nullptr, pipBgra.data(), (UINT)w * 4, 0);
            pipLod = 0;
        }
        pipRect = r;
        return true;
    }

    // The overlay camera's texture: w x h, with a full mip chain the GPU fills (`mips`) or a single level.
    bool MakePipTexture(int w, int h, bool mips) {
        pipTex.Reset(); pipSrv.Reset();
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w; td.Height = h; td.MipLevels = mips ? 0 : 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | (mips ? D3D11_BIND_RENDER_TARGET : 0);
        td.MiscFlags = mips ? D3D11_RESOURCE_MISC_GENERATE_MIPS : 0;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, &pipTex)) || FAILED(dev->CreateShaderResourceView(pipTex.Get(), nullptr, &pipSrv))) {
            pipTex.Reset(); pipSrv.Reset();
            return false;
        }
        pipW = w; pipH = h; pipMips = mips;
        return true;
    }

    // Renders the current desktop into a free staging slot. Returns the slot, or -1.
    int Render() {
        const bool swap = rotation == DXGI_MODE_ROTATION_ROTATE90 || rotation == DXGI_MODE_ROTATION_ROTATE270;
        const int deskW = swap ? texH : texW;
        const int deskH = swap ? texW : texH;
        if (deskW < 16 || deskH < 16) return -1;

        const bool native = cfg.outW <= 0 || cfg.outH <= 0;
        const int w = native ? (deskW & ~1) : (cfg.outW & ~1);
        const int h = native ? deskH : cfg.outH;
        if (!EnsureTargets(w, h)) return -1;

        int slot = -1;
        for (int i = 0; i < kSlots; i++)
            if (slotState[i] == Free) { slot = i; break; }
        if (slot < 0) return -1;

        const double scale = native ? 1.0 : std::min((double)w / deskW, (double)h / deskH);
        const double rw = deskW * scale, rh = deskH * scale;
        const double ox = native ? 0.0 : (w - rw) * 0.5, oy = native ? 0.0 : (h - rh) * 0.5;

        ShaderParams p{};
        p.uvXform[0] = (float)(1.0 / rw); p.uvXform[1] = (float)(1.0 / rh);
        p.uvXform[2] = (float)(-ox / rw); p.uvXform[3] = (float)(-oy / rh);
        switch (rotation) {
        case DXGI_MODE_ROTATION_ROTATE90:  p.rot[1] = 1;  p.rot[2] = -1; p.rotOfs[1] = 1; break;
        case DXGI_MODE_ROTATION_ROTATE180: p.rot[0] = -1; p.rot[3] = -1; p.rotOfs[0] = 1; p.rotOfs[1] = 1; break;
        case DXGI_MODE_ROTATION_ROTATE270: p.rot[1] = -1; p.rot[2] = 1;  p.rotOfs[0] = 1; break;
        default:                           p.rot[0] = 1;  p.rot[3] = 1; break;
        }
        p.deskSize[0] = (float)deskW; p.deskSize[1] = (float)deskH;
        const bool showCursor = cfg.cursor && curVisible && curColor && curXor;
        if (showCursor) {
            p.cursorRect[0] = (float)curPos.x; p.cursorRect[1] = (float)curPos.y;
            p.cursorRect[2] = (float)curW;     p.cursorRect[3] = (float)curH;
        }
        const double shrink = 1.0 / scale;
        p.taps = shrink <= 1.001 ? 1 : std::min(4, (int)std::ceil(shrink - 0.001));
        p.linearInput = texFmt == DXGI_FORMAT_R16G16B16A16_FLOAT ? 1 : 0;
        const bool showPip = pipSrv && pipRect.right > pipRect.left;
        if (showPip) {
            p.pipLod = pipLod;
            p.pipRect[0] = (float)pipRect.left;  p.pipRect[1] = (float)pipRect.top;
            p.pipRect[2] = (float)pipRect.right; p.pipRect[3] = (float)pipRect.bottom;
        }

        ctx->UpdateSubresource(cb.Get(), 0, nullptr, &p, 0, 0);
        D3D11_VIEWPORT vp{ 0, 0, (float)(w / 2), (float)h, 0, 1 };
        ctx->RSSetViewports(1, &vp);
        ctx->RSSetState(raster.Get());
        ID3D11RenderTargetView* rtvs[] = { rtv.Get() };
        ctx->OMSetRenderTargets(1, rtvs, nullptr);
        ctx->IASetInputLayout(nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(vs.Get(), nullptr, 0);
        ctx->PSSetShader(ps.Get(), nullptr, 0);
        ID3D11Buffer* cbs[] = { cb.Get() };
        ctx->PSSetConstantBuffers(0, 1, cbs);
        ID3D11ShaderResourceView* srvs[] = { deskSrv.Get(), showCursor ? curColor.Get() : blankSrv.Get(),
                                             showCursor ? curXor.Get() : blankSrv.Get(), showPip ? pipSrv.Get() : blankSrv.Get() };
        ctx->PSSetShaderResources(0, 4, srvs);
        ID3D11SamplerState* smps[] = { sampler.Get() };
        ctx->PSSetSamplers(0, 1, smps);
        ctx->Draw(3, 0);
        ctx->CopyResource(staging[slot].Get(), rt.Get());
        ctx->Flush();   // start the GPU work now so the readback is ready by the next tick
        slotState[slot] = Pending;
        slotPresent[slot] = deskPresent;
        return slot;
    }

    void CollectReturned() {
        std::vector<int>& r = scratch;
        r.clear();
        {
            std::lock_guard<std::mutex> lock(mx);
            r.swap(returned);
        }
        for (int s : r) {
            if (s >= 0 && s < kSlots && slotState[s] == Busy) {
                if (ctx && staging[s]) ctx->Unmap(staging[s].Get(), 0);
                slotState[s] = Free;
            }
        }
    }

    // Asks the encoder to let go of every slot it holds and waits until it did.
    void DrainEncoder() {
        {
            std::unique_lock<std::mutex> lock(mx);
            if (encQuit || !encThread.joinable()) return;
            resetAck = false;
            Msg m; m.type = MsgType::Reset;
            queue.push_back(m);
            cv.notify_one();
            cvAck.wait(lock, [&] { return resetAck || encQuit; });
        }
        CollectReturned();
    }

    void Post(const Msg& m) {
        std::lock_guard<std::mutex> lock(mx);
        queue.push_back(m);
        cv.notify_one();
    }

    void CaptureThread() {
        SetThreadDescription(GetCurrentThread(), L"FluxOMT capture");
        DWORD taskIndex = 0;
        HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Capture", &taskIndex);
        if (mmcss) AvSetMmThreadPriority(mmcss, AVRT_PRIORITY_HIGH);
        else SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

        if (cfg.cameraId.empty()) ScreenLoop();
        else CameraLoop();

        if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    }

    // Waits for the next tick; resynchronises after a stall. Returns false when asked to stop.
    bool NextTick(PreciseTimer& timer, int64_t& tick, int64_t offset) {
        const int64_t target = TickQpc(tick) + offset;
        if (!timer.WaitUntil(target, stopEvent)) return false;
        const int64_t late = QpcNow() - target;
        if (late >= interval) {         // the system stalled: skip ahead instead of sending ticks back to back
            const int64_t skip = late / interval;
            tick += skip;
            stats->ticksLate += (uint64_t)skip;
        }
        return true;
    }

    void ScreenLoop() {
        PreciseTimer timer;
        PhaseGuard phase;
        int64_t tick = 0;
        int     pending = -1;
        bool    dirty = true;       // the desktop changed since the last frame we rendered
        bool    haveFrame = false;  // the encoder holds something it can repeat

        for (;;) {
            if (!NextTick(timer, tick, phase.offset)) break;
            CollectReturned();
            const bool hasReceivers = PollReceivers(tick);

            // 1. sample the desktop first, as close to the tick as possible
            bool deviceLost = false;
            if (!dev) {
                const int64_t now = QpcNow();
                if (now - lastInitAttempt > freq / 2) {
                    lastInitAttempt = now;
                    const InitResult r = InitDevice();
                    SetError(r == InitResult::Ok ? L"" : r == InitResult::NoDisplay ? L"display" : L"gpu");
                }
            }
            if (dev) {
                int64_t age = -1;
                if (Sample(deviceLost, age)) { dirty = true; if (age >= 0) TrackPresent(tick); }
                phase.feed(age, refreshQpc, interval, freq);
            }

            // 2. deliver what was rendered one tick ago (the GPU has had a full frame to finish it).
            //    Never wait for the GPU here: if a game keeps it busy, repeat the last frame instead.
            bool stillDrawing = false;
            if (pending >= 0 && ctx) {
                D3D11_MAPPED_SUBRESOURCE map{};
                const HRESULT hr = ctx->Map(staging[pending].Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &map);
                if (SUCCEEDED(hr)) {
                    slotState[pending] = Busy;
                    Msg m;
                    m.type = MsgType::New; m.slot = pending;
                    m.data = static_cast<uint8_t*>(map.pData); m.pitch = (int)map.RowPitch;
                    // delivered in the slot of the previous tick, even if the GPU made it a tick late:
                    // the repeat sent meanwhile already used the earlier timestamp
                    m.w = outW; m.h = outH; m.fmt = PixFmt::UYVY; m.cs = 709; m.ts = StampNew(pending, tick - 1);
                    // when Windows presented this desktop picture, on the stream's clock (diagnostics)
                    if (slotPresent[pending])
                        m.shownLag = m.ts - (kTimestampBase + (int64_t)((double)(slotPresent[pending] - origin) * kTicksPerSecond / freq));
                    Post(m);
                    haveFrame = true;
                    pending = -1;
                } else if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
                    stillDrawing = true;
                    stats->framesRepeated++;
                    if (hasReceivers && haveFrame && tick > 0) { Msg m; m.ts = StampRepeat(tick - 1); Post(m); }
                } else {
                    slotState[pending] = Free;
                    pending = -1;
                    dirty = true;
                    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) deviceLost = true;
                    if (hasReceivers && haveFrame && tick > 0) { Msg m; m.ts = StampRepeat(tick - 1); Post(m); }
                }
            } else if (hasReceivers && haveFrame && tick > 0) {
                Msg m;
                m.ts = StampRepeat(tick - 1);
                Post(m);
            }

            // 3. render the new picture for the next tick
            if (deviceLost) {
                ReleaseDevice();
                pending = -1;
                dirty = true;
            } else if (dev && hasReceivers && cfg.overlay && UpdatePip()) {
                dirty = true;
            }
            if (!deviceLost && dev && dirty && !stillDrawing) {
                if (!hasReceivers) {
                    // Nobody is watching: spend nothing on rendering, and make sure a receiver that
                    // connects later starts from the current desktop rather than from an old frame.
                    haveFrame = false;
                } else if (desk) {
                    const int slot = Render();
                    if (slot >= 0) {
                        pending = slot;
                        dirty = false;
                    } else if (dev) {
                        stats->framesRepeated++;
                    }
                }
            }
            tick++;
        }
    }

    // The device is opened, watched and closed by a worker thread: opening a camera can take
    // seconds, and the tick loop must keep sending frames (repeats) meanwhile.
    void CameraOpener(CameraCapture& cam) {
        SetThreadDescription(GetCurrentThread(), L"FluxOMT camera");
        const bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
        cam.SetAbort(stopEvent);
        int64_t openedAt = 0, nextAttempt = 0;
        int failures = 0;
        for (;;) {
            const int64_t now = QpcNow();
            if (!cam.IsOpen() && now >= nextAttempt) {
                if (cam.Open(cfg.cameraId, cfg.fpsN, cfg.fpsD, cfg.outW, cfg.outH)) {
                    openedAt = QpcNow();
                    failures = 0;
                    SetError(L"");
                } else {
                    SetError(cam.Error());
                    failures = std::min(failures + 1, 4);
                    nextAttempt = QpcNow() + freq * (1ll << (failures - 1));      // 1, 2, 4, 8 s
                }
            } else if (cam.IsOpen()) {
                // a device that stops delivering (unplugged, driver reset, no signal) is reopened
                const int64_t last = cam.LastFrameTime();
                if (now - (last ? last : openedAt) > freq * 3) {
                    cam.Close();
                    stats->captureOk = false;
                    SetError(L"silent");
                    nextAttempt = QpcNow() + freq;
                }
            }
            if (WaitForSingleObject(stopEvent, 250) == WAIT_OBJECT_0) break;
        }
        cam.Close();
        if (com) CoUninitialize();
    }

    void CameraLoop() {
        CameraCapture cam;
        std::thread opener([this, &cam] { CameraOpener(cam); });
        PreciseTimer timer;
        PhaseGuard phase;
        int64_t tick = 0, lastSeen = 0, period = interval;
        bool haveFrame = false;

        for (;;) {
            if (!NextTick(timer, tick, phase.offset)) break;
            {
                std::vector<int>& r = scratch;
                r.clear();
                { std::lock_guard<std::mutex> lock(mx); r.swap(returned); }
                for (int s : r) if (s >= 0 && s < kSlots) slotState[s] = Free;
            }
            const bool hasReceivers = PollReceivers(tick);
            const bool wantThumbs = thumbs && thumbs->load(std::memory_order_relaxed);
            cam.SetWanted(hasReceivers || wantThumbs);

            // follow the device's own frame period and keep the sampling instant off its edge
            const int64_t last = cam.LastFrameTime(), now = QpcNow();
            if (last && last != lastSeen) {
                if (lastSeen && last - lastSeen < freq) {
                    // a tick can see two (or more) new frames at once: that gap spans as many periods
                    const int64_t gap = last - lastSeen;
                    const int64_t n = std::max<int64_t>(1, (gap + period / 2) / std::max<int64_t>(1, period));
                    period += (gap / n - period) / 8;
                }
                lastSeen = last;
            }
            if (last) phase.feed(now - last, period, interval, freq);

            bool posted = false;
            if (cam.IsOpen() && hasReceivers) {
                int slot = -1;
                for (int i = 0; i < kSlots; i++)
                    if (slotState[i] == Free) { slot = i; break; }
                if (slot < 0) {
                    stats->framesRepeated++;
                } else {
                    CameraFrame f;
                    if (cam.Latest(cpuSlot[slot], f)) {
                        if (wantThumbs) Thumb(cpuSlot[slot].data(), f);
                        Msg m;
                        slotState[slot] = Busy;
                        m.type = MsgType::New; m.slot = slot;
                        m.data = cpuSlot[slot].data();
                        m.w = f.width; m.h = f.height; m.pitch = f.stride; m.fmt = f.fmt;
                        m.cs = f.colorSpace ? f.colorSpace : (f.height >= 720 ? 709 : 601);
                        m.ts = TimestampOf(tick);
                        stats->width = m.w; stats->height = m.h;
                        stats->captureOk = true;
                        Post(m);
                        haveFrame = true;
                        posted = true;
                    }
                }
            } else if (!hasReceivers) {
                haveFrame = false;
                // nobody receives, but the window shows what would be sent
                if (wantThumbs && cam.IsOpen() && now - lastThumb >= freq / 5) {
                    CameraFrame f;
                    if (cam.Latest(thumbScratch, f)) Thumb(thumbScratch.data(), f);
                }
            }
            if (!posted && hasReceivers && haveFrame) {
                Msg m;
                m.ts = TimestampOf(tick);
                Post(m);
            }
            tick++;
        }
        DrainEncoder();
        opener.join();      // stopEvent is set: the opener closes the device and leaves
    }

    // ---------------------------------------------------------------- sender

    // libomt does the VMX encoding itself: that is what lets it send a receiver in preview mode
    // (multiviewers) only the 1/8 layer at the start of each frame, and follow the quality the
    // receivers suggest. The picture stays in its capture slot until the next one replaces it,
    // so it can be sent again on every tick while nothing changes.
    static OMTCodec OmtCodec(PixFmt f) {
        switch (f) {
        case PixFmt::UYVY: return OMTCodec_UYVY;
        case PixFmt::YUY2: return OMTCodec_YUY2;
        case PixFmt::BGRX: return OMTCodec_BGRA;      // no alpha flag: encoded as BGRX
        case PixFmt::NV12: return OMTCodec_NV12;
        default:           return OMTCodec_YV12;      // I420 is reordered to YV12 first
        }
    }
    static size_t FrameBytes(PixFmt f, int pitch, int h) {
        const bool planar = f == PixFmt::NV12 || f == PixFmt::YV12 || f == PixFmt::I420;
        return planar ? (size_t)pitch * h * 3 / 2 : (size_t)pitch * h;
    }

    void EncodeThread() {
        SetThreadDescription(GetCurrentThread(), L"FluxOMT encoder");
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

        // the picture being sent: a capture slot, or our own copy (resized or repacked)
        int      held = -1;
        uint8_t* heldData = nullptr;
        int      heldPitch = 0, heldW = 0, heldH = 0, heldCs = 709;
        int64_t  heldLag = INT64_MIN, curLag = INT64_MIN;     // see Msg::shownLag; curLag: of the picture being transmitted
        PixFmt   heldFmt = PixFmt::UYVY;
        bool     havePicture = false;
        std::vector<uint8_t> own, scaled;
        // Picture delay ("Synchronisation" set to delay the image): copies of the raw frames wait
        // here, their timestamps moved by the same amount. Repeats of a picture share one copy.
        // The queue runs on the stream clock (the timestamps of the ticks), not on the wall clock:
        // exactly one frame leaves per tick, whatever the delay and however long an encode took.
        struct Delayed {
            std::shared_ptr<std::vector<uint8_t>> data;
            int64_t ts = 0;         // timestamp it is sent with = the tick it is sent on
            int w = 0, h = 0, pitch = 0, cs = 709;
            PixFmt fmt = PixFmt::UYVY;
            int64_t lag = INT64_MIN;
        };
        std::deque<Delayed> delayed;
        std::vector<std::shared_ptr<std::vector<uint8_t>>> pool;     // reused copies
        std::shared_ptr<std::vector<uint8_t>> heldCopy;               // copy of the held picture, if made
        std::vector<uint8_t> kept;                                    // the picture, after its slot was taken back
        constexpr size_t kMaxDelayedBytes = 768ull << 20;
        const int64_t halfTick = kTicksPerSecond * cfg.fpsD / cfg.fpsN / 2;
        int64_t lastSentTs = INT64_MIN;
        int statsEvery = 0;

        auto giveBack = [&](int slot) {
            std::lock_guard<std::mutex> lock(mx);
            returned.push_back(slot);
        };
        auto release = [&]() {
            if (held >= 0) giveBack(held);
            held = -1;
            havePicture = false;
            heldCopy.reset();
        };
        // Hands one raw frame to OMT, which encodes it. Timestamps only ever move forward: when the
        // picture delay is reduced, frames that would go back in time are skipped.
        auto transmit = [&](const uint8_t* data, int pitch, int w, int h, PixFmt fmt, int cs, int64_t ts) {
            if (ts <= lastSentTs) return;
            lastSentTs = ts;
            if (measuring.load(std::memory_order_relaxed)) {
                std::shared_ptr<SyncProbe> probe;
                { std::lock_guard<std::mutex> lock(probeMx); probe = this->probe; }
                if (probe) probe->Video(data, w, h, pitch, fmt, ts, curLag == INT64_MIN ? 0 : ts - curLag);
            }
            OMTMediaFrame f{};
            f.Type = OMTFrameType_Video;
            f.Timestamp = ts;
            f.Codec = OmtCodec(fmt);
            f.Width = w; f.Height = h;
            f.Stride = pitch;
            f.Flags = OMTVideoFlags_None;
            f.FrameRateN = cfg.fpsN; f.FrameRateD = cfg.fpsD;
            f.AspectRatio = (float)w / (float)h;
            f.ColorSpace = cs == 601 ? OMTColorSpace_BT601 : OMTColorSpace_BT709;
            f.Data = const_cast<uint8_t*>(data);
            f.DataLength = (int)FrameBytes(fmt, pitch, h);
            const int64_t t0 = QpcNow();
            const int rc = omt_send(sender, &f);
            const int us = (int)((QpcNow() - t0) * 1'000'000 / QpcFreq());
            const int prev = stats->encodeMicros.load(std::memory_order_relaxed);
            stats->encodeMicros = prev ? (prev * 7 + us) / 8 : us;
            stats->framesEncoded++;
            if (rc > 0) stats->framesSent++;
            if (++statsEvery >= 15) {       // the interface reads it twice a second
                statsEvery = 0;
                OMTStatistics vs{};
                omt_send_getvideostatistics(sender, &vs);
                stats->bytesSent = (uint64_t)vs.BytesSent;
            }
        };
        auto dropDelayed = [&]() {
            delayed.clear();
            heldCopy.reset();
            pool.clear();
        };
        // Sends what is due at stream time `now` (the timestamp of the tick being processed).
        auto flushDelayed = [&](int64_t now) {
            while (!delayed.empty() && delayed.front().ts <= now + halfTick) {
                const Delayed& d = delayed.front();
                // long overdue (the stream stood still meanwhile): old pictures are not sent late
                curLag = d.lag;
                if (d.ts >= now - kTicksPerSecond / 4) transmit(d.data->data(), d.pitch, d.w, d.h, d.fmt, d.cs, d.ts);
                delayed.pop_front();
            }
        };
        auto send = [&](int64_t ts) {
            if (!havePicture) return;
            const int64_t wait = delay ? std::clamp<int64_t>(delay->load(std::memory_order_relaxed), 0, kTicksPerSecond) : 0;
            if (wait == 0 && delayed.empty()) {
                if (!pool.empty()) { heldCopy.reset(); pool.clear(); }      // the delay was switched off
                curLag = heldLag;
                transmit(heldData, heldPitch, heldW, heldH, heldFmt, heldCs, ts);
                return;
            }
            if (!heldCopy) {
                const size_t bytes = FrameBytes(heldFmt, heldPitch, heldH);
                size_t inUse = 0;
                for (auto& b : pool) {
                    if (b.use_count() == 1) { if (!heldCopy) heldCopy = b; }
                    else inUse += b->size();
                }
                if (inUse + bytes > kMaxDelayedBytes) { heldCopy.reset(); stats->framesDropped++; flushDelayed(ts); return; }
                if (!heldCopy) { pool.push_back(std::make_shared<std::vector<uint8_t>>()); heldCopy = pool.back(); }
                heldCopy->assign(heldData, heldData + bytes);
            }
            delayed.push_back({ heldCopy, ts + wait, heldW, heldH, heldPitch, heldCs, heldFmt, heldLag });
            flushDelayed(ts);
        };

        for (;;) {
            Msg m;
            bool skip = false;
            {
                std::unique_lock<std::mutex> lock(mx);
                cv.wait(lock, [&] { return encQuit || !queue.empty(); });
                if (encQuit) break;
                m = queue.front();
                queue.pop_front();
                // Running behind: jump to the newest picture rather than building up latency.
                if (m.type == MsgType::New || m.type == MsgType::Repeat) {
                    for (const Msg& q : queue) {
                        if (q.type == MsgType::New || (q.type == MsgType::Repeat && m.type == MsgType::Repeat)) { skip = true; break; }
                    }
                }
                if (skip && m.type == MsgType::New) returned.push_back(m.slot);
            }
            if (skip) { stats->framesDropped++; continue; }
            const bool watching = receivers.load(std::memory_order_relaxed);

            if (m.type == MsgType::Idle) { dropDelayed(); continue; }
            if (m.type == MsgType::Reset) {
                // The capture device is going away (display lost, mode change, stop) and wants its
                // slot back. The picture stays on air from our own copy until a new one arrives.
                if (havePicture && held >= 0) {
                    const size_t bytes = FrameBytes(heldFmt, heldPitch, heldH);
                    kept.assign(heldData, heldData + bytes);
                    giveBack(held);
                    held = -1;
                    heldData = kept.data();
                }
                std::lock_guard<std::mutex> lock(mx);
                resetAck = true;
                cvAck.notify_all();
                continue;
            }
            if (!watching) dropDelayed();
            else flushDelayed(m.ts);

            if (m.type == MsgType::New) {
                release();
                held = m.slot; heldData = m.data; heldPitch = m.pitch; heldFmt = m.fmt; heldCs = m.cs;
                heldW = m.w; heldH = m.h;
                heldLag = m.shownLag;
                // A capture device delivers its own size: fit it into the chosen output size here
                // (displays are resized on the GPU before they get this far).
                if (!cfg.cameraId.empty() && cfg.outW > 0 && cfg.outH > 0 && (m.w != (cfg.outW & ~1) || m.h != (cfg.outH & ~1))) {
                    int stride = 0;
                    PixFmt fmt = m.fmt;
                    if (ScaleFrame(m.data, m.w, m.h, m.pitch, m.fmt, cfg.outW, cfg.outH, scaled, stride, fmt)) {
                        giveBack(held);
                        held = -1;
                        heldData = scaled.data(); heldPitch = stride; heldFmt = fmt;
                        heldW = cfg.outW & ~1; heldH = cfg.outH & ~1;
                    }
                }
                const bool planar = heldFmt == PixFmt::NV12 || heldFmt == PixFmt::YV12 || heldFmt == PixFmt::I420;
                const int bpp = heldFmt == PixFmt::BGRX ? 4 : planar ? 1 : 2;
                if (heldFmt == PixFmt::I420) {
                    // OMT takes YV12 (V before U): swap the chroma planes into our own copy
                    const size_t y = (size_t)heldPitch * heldH, c = (size_t)(heldPitch / 2) * (heldH / 2);
                    own.resize(y + 2 * c);
                    std::memcpy(own.data(), heldData, y);
                    std::memcpy(own.data() + y, heldData + y + c, c);
                    std::memcpy(own.data() + y + c, heldData + y, c);
                    heldData = own.data(); heldFmt = PixFmt::YV12;
                } else if (!planar && (heldW % 64) != 0 && heldPitch == ((heldW + 63) & ~63) * bpp) {
                    // libvmx mishandles one exact stride when the width is not a multiple of 64
                    // (it allocates a scratch buffer, then neither fills nor frees it): repack tightly
                    const size_t row = (size_t)heldW * bpp;
                    own.resize(row * heldH);
                    for (int r = 0; r < heldH; r++) std::memcpy(own.data() + row * r, heldData + (size_t)heldPitch * r, row);
                    heldData = own.data(); heldPitch = (int)row;
                }
                if (held >= 0 && heldData != m.data) { giveBack(held); held = -1; }   // copied: the slot is free
                // the VMX codec stops at 8K
                if (heldW > 7680 || heldH > 4320 || heldW < 16 || heldH < 16) {
                    SetError(L"format");
                    release();
                } else {
                    if (CaptureErrorIs(L"format")) SetError(L"");
                    havePicture = true;
                }
                stats->width = heldW; stats->height = heldH;
            }

            if (watching) send(m.ts);
        }
        release();
    }
};

bool VideoEngine::Thumbnail(std::vector<uint8_t>& bgra, int& w, int& h) {
    if (!d_) return false;
    std::lock_guard<std::mutex> lock(d_->thumbMx);
    if (!d_->thumbFresh) return false;
    std::swap(bgra, d_->thumbPix);
    w = d_->thumbW; h = d_->thumbH;
    d_->thumbFresh = false;
    return true;
}

std::wstring DisplayCardName(const std::wstring& displayName) {
    DISPLAY_DEVICEW dd{ sizeof(dd) };
    for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &dd, 0); i++, dd = DISPLAY_DEVICEW{ sizeof(dd) })
        if (displayName == dd.DeviceName) return dd.DeviceString;
    return {};
}

int CheckScreenCapture(const std::wstring& displayName) {
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return 1;
    ComPtr<IDXGIAdapter1> a;
    for (UINT ai = 0; factory->EnumAdapters1(ai, &a) != DXGI_ERROR_NOT_FOUND; ai++, a.Reset()) {
        ComPtr<IDXGIOutput> o;
        for (UINT oi = 0; a->EnumOutputs(oi, &o) != DXGI_ERROR_NOT_FOUND; oi++, o.Reset()) {
            DXGI_OUTPUT_DESC desc{};
            if (FAILED(o->GetDesc(&desc)) || !desc.AttachedToDesktop || displayName != desc.DeviceName) continue;
            ComPtr<ID3D11Device> dev;
            if (FAILED(D3D11CreateDevice(a.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, nullptr))) return 1;
            ComPtr<IDXGIOutputDuplication> dup;
            HRESULT hr = E_FAIL;
            ComPtr<IDXGIOutput5> o5;
            if (SUCCEEDED(o.As(&o5))) {
                const DXGI_FORMAT formats[] = { DXGI_FORMAT_B8G8R8A8_UNORM };
                hr = o5->DuplicateOutput1(dev.Get(), 0, ARRAYSIZE(formats), formats, &dup);
            }
            if (FAILED(hr)) {
                ComPtr<IDXGIOutput1> o1;
                if (SUCCEEDED(o.As(&o1))) hr = o1->DuplicateOutput(dev.Get(), &dup);
            }
            if (SUCCEEDED(hr)) return 0;
            if (hr == DXGI_ERROR_UNSUPPORTED) return FixGpuPreference(displayName) ? 2 : 1;
            return 1;           // the lock screen, a UAC prompt: nothing to conclude
        }
    }
    return 1;
}

bool FixGpuPreference(const std::wstring& displayName) {
    // the card that drives the screen, as Windows names it
    const std::wstring card = DisplayCardName(displayName);
    if (card.empty()) return false;
    // which of Windows' two choices is that card (these answers do not depend on the setting)
    ComPtr<IDXGIFactory1> f1;
    ComPtr<IDXGIFactory6> f6;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f1))) || FAILED(f1.As(&f6))) return false;
    int pref = 0;
    for (int p : { 1, 2 }) {        // DXGI_GPU_PREFERENCE_MINIMUM_POWER, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE
        ComPtr<IDXGIAdapter1> a;
        DXGI_ADAPTER_DESC1 ad{};
        if (SUCCEEDED(f6->EnumAdapterByGpuPreference(0, (DXGI_GPU_PREFERENCE)p, IID_PPV_ARGS(&a))) && SUCCEEDED(a->GetDesc1(&ad)) &&
            card == ad.Description) { pref = p; break; }
    }
    if (!pref) return false;
    // Windows' setting for this program: "GpuPreference=n;" among other "name=value;" pairs
    wchar_t exe[MAX_PATH];
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) return false;
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\DirectX\\UserGpuPreferences", 0, nullptr, 0,
                        KEY_QUERY_VALUE | KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) return false;
    wchar_t old[512] = {};
    DWORD size = sizeof(old) - sizeof(wchar_t), type = 0;
    std::wstring before;
    if (RegQueryValueExW(key, exe, nullptr, &type, (BYTE*)old, &size) == ERROR_SUCCESS && type == REG_SZ) before = old;
    std::wstring after = L"GpuPreference=" + std::to_wstring(pref) + L";";
    for (size_t at = 0; at < before.size();) {
        size_t end = before.find(L';', at);
        if (end == std::wstring::npos) end = before.size();
        const std::wstring pair = before.substr(at, end - at);
        if (!pair.empty() && pair.rfind(L"GpuPreference=", 0) != 0) after += pair + L";";
        at = end + 1;
    }
    const bool changed = after != before;
    if (changed) RegSetValueExW(key, exe, 0, REG_SZ, (const BYTE*)after.c_str(), (DWORD)((after.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(key);
    return changed;
}

std::wstring VideoEngine::CaptureError() const {
    if (!d_) return {};
    std::lock_guard<std::mutex> lock(d_->errMx);
    return d_->captureError;
}

VideoEngine::VideoEngine() = default;
VideoEngine::~VideoEngine() { Stop(); }

void VideoEngine::SetProbe(std::shared_ptr<SyncProbe> probe) {
    if (!d_) return;
    { std::lock_guard<std::mutex> lock(d_->probeMx); d_->probe = probe; }
    d_->measuring = probe != nullptr;
}

bool VideoEngine::Start(void* sender, const VideoConfig& cfg, int64_t originQpc, std::wstring& error) {
    Stop();
    auto d = new Impl();
    d->stats = &stats;
    stats.framesSent = 0; stats.framesEncoded = 0; stats.framesDropped = 0; stats.framesRepeated = 0; stats.ticksLate = 0; stats.bytesSent = 0;
    stats.encodeMicros = 0; stats.width = 0; stats.height = 0; stats.captureOk = false;
    d->sender = static_cast<omt_send_t*>(sender);
    d->delay = &delay_;
    d->thumbs = &thumbs_;
    d->cfg = cfg;
    if (d->cfg.fpsN <= 0 || d->cfg.fpsD <= 0) { d->cfg.fpsN = 60; d->cfg.fpsD = 1; }
    d->origin = originQpc;
    d->freq = QpcFreq();
    d->interval = d->freq * d->cfg.fpsD / d->cfg.fpsN;
    d->stampBack = d->interval * 2;
    d->stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    d->encThread = std::thread([d] { d->EncodeThread(); });
    d->capThread = std::thread([d] { d->CaptureThread(); });
    d_ = d;
    return true;
}

void VideoEngine::Stop() {
    Impl* d = d_;
    if (!d) return;
    d_ = nullptr;
    SetEvent(d->stopEvent);
    if (d->capThread.joinable()) d->capThread.join();
    {
        std::lock_guard<std::mutex> lock(d->mx);
        d->encQuit = true;
    }
    d->cv.notify_all();
    d->cvAck.notify_all();
    if (d->encThread.joinable()) d->encThread.join();
    // every slot is back now: unmap whatever is still mapped before releasing the device
    if (d->ctx) {
        for (int i = 0; i < kSlots; i++)
            if (d->slotState[i] == Impl::Busy && d->staging[i]) d->ctx->Unmap(d->staging[i].Get(), 0);
    }
    CloseHandle(d->stopEvent);
    delete d;
    stats.captureOk = false;
}
