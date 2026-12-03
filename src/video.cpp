// FluxOMT - video engine implementation.
//
// Two threads:
//   * capture thread: paces the stream on an exact rational clock, pulls the newest desktop image
//     from DXGI Desktop Duplication, converts it to UYVY on the GPU and maps the result.
//   * encoder thread: VMX-encodes straight from the mapped GPU memory (zero copy) and hands the
//     compressed frame to OMT. A slow encode or a network hiccup can therefore never disturb pacing.
//
// When nothing changed on screen no GPU work and no encoding happens at all: the last compressed
// frame is simply sent again, after the encoder has been given a few passes to converge to the
// best quality the bitrate target allows.
#include "video.h"
#include "vmx.h"
#include "libomt.h"

#include <d3d11.h>
#include <dxgi1_5.h>
#include <avrt.h>
#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

#include "convert_vs.h"
#include "convert_ps.h"

namespace {

constexpr int kSlots = 4;

enum class MsgType { New, Repeat, Reset };

struct Msg {
    MsgType  type = MsgType::Repeat;
    int      slot = -1;
    uint8_t* data = nullptr;
    int      pitch = 0;
    int      w = 0, h = 0;
    int64_t  ts = 0;
};

struct ShaderParams {
    float uvXform[4];
    float rot[4];
    float rotOfs[2];
    float deskSize[2];
    float cursorRect[4];
    int   taps;
    float pad[3];
};
static_assert(sizeof(ShaderParams) == 80, "constant buffer layout");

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

} // namespace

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
    return out;
}

struct VideoEngine::Impl {
    VideoStats* stats = nullptr;
    omt_send_t* sender = nullptr;
    VideoConfig cfg;
    int64_t     origin = 0;
    VmxApi      vmx;

    HANDLE      stopEvent = nullptr;
    std::thread capThread, encThread;

    // capture -> encoder queue, and slots handed back by the encoder
    std::mutex              mx;
    std::condition_variable cv, cvAck;
    std::deque<Msg>         queue;
    std::vector<int>        returned;
    bool                    encQuit = false;
    bool                    resetAck = false;

    // Direct3D (capture thread only)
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
    bool freshDup = false;
    int  dupFailures = 0;
    int64_t lastInitAttempt = 0;

    ComPtr<ID3D11Texture2D>        rt;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11Texture2D>        staging[kSlots];
    enum SlotState { Free, Pending, Busy } slotState[kSlots] = {};
    int outW = 0, outH = 0;

    // pointer
    ComPtr<ID3D11ShaderResourceView> curColor, curXor;
    int   curW = 0, curH = 0;
    POINT curPos{};
    bool  curVisible = false;
    std::vector<uint8_t> shapeBuf;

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
        blankSrv.Reset(); raster.Reset(); sampler.Reset(); cb.Reset(); ps.Reset(); vs.Reset();
        dup.Reset(); output.Reset();
        if (ctx) { ctx->ClearState(); ctx->Flush(); }
        ctx.Reset(); dev.Reset();
        outW = outH = texW = texH = 0;
        curVisible = false;
        stats->captureOk = false;
    }

    bool InitDevice() {
        ComPtr<IDXGIFactory1> factory;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return false;

        ComPtr<IDXGIAdapter1> adapter, firstAdapter;
        ComPtr<IDXGIOutput> found, firstOutput;
        ComPtr<IDXGIAdapter1> a;
        for (UINT ai = 0; !found && factory->EnumAdapters1(ai, &a) != DXGI_ERROR_NOT_FOUND; ai++) {
            ComPtr<IDXGIOutput> o;
            for (UINT oi = 0; a->EnumOutputs(oi, &o) != DXGI_ERROR_NOT_FOUND; oi++) {
                DXGI_OUTPUT_DESC desc{};
                if (SUCCEEDED(o->GetDesc(&desc)) && desc.AttachedToDesktop) {
                    if (!firstOutput) { firstOutput = o; firstAdapter = a; }
                    if (cfg.displayName == desc.DeviceName) { found = o; adapter = a; break; }
                }
                o.Reset();
            }
            a.Reset();
        }
        if (!found) { found = firstOutput; adapter = firstAdapter; }
        if (!found) return false;

        // The duplication must live on the adapter that drives the display (matters on laptops).
        static const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
                                                    D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };
        D3D_FEATURE_LEVEL got{};
        HRESULT hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, levels, ARRAYSIZE(levels),
                                       D3D11_SDK_VERSION, &dev, &got, &ctx);
        if (hr == E_INVALIDARG)   // pre-11.1 runtime
            hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, levels + 1, ARRAYSIZE(levels) - 1,
                                   D3D11_SDK_VERSION, &dev, &got, &ctx);
        if (FAILED(hr)) return false;

        // Keep our (tiny) GPU workload ahead of a game that is saturating the GPU.
        ComPtr<IDXGIDevice> dxgiDev;
        if (SUCCEEDED(dev.As(&dxgiDev))) dxgiDev->SetGPUThreadPriority(7);

        if (FAILED(dev->CreateVertexShader(g_convertVS, sizeof(g_convertVS), nullptr, &vs))) { ReleaseDevice(); return false; }
        if (FAILED(dev->CreatePixelShader(g_convertPS, sizeof(g_convertPS), nullptr, &ps))) { ReleaseDevice(); return false; }

        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = sizeof(ShaderParams);
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        if (FAILED(dev->CreateBuffer(&bd, nullptr, &cb))) { ReleaseDevice(); return false; }

        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(dev->CreateSamplerState(&sd, &sampler))) { ReleaseDevice(); return false; }

        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = TRUE;
        if (FAILED(dev->CreateRasterizerState(&rd, &raster))) { ReleaseDevice(); return false; }

        const uint32_t zero = 0;
        blankSrv = MakeTexture(1, 1, &zero);
        if (!blankSrv) { ReleaseDevice(); return false; }

        output = found;
        dupFailures = 0;
        CreateDup();   // may fail on the secure desktop; Sample() retries
        return true;
    }

    bool CreateDup() {
        dup.Reset();
        HRESULT hr = E_FAIL;
        ComPtr<IDXGIOutput5> o5;
        if (SUCCEEDED(output.As(&o5))) {
            // Asking for BGRA8 only makes Windows hand us an SDR image even on an HDR desktop.
            const DXGI_FORMAT formats[] = { DXGI_FORMAT_B8G8R8A8_UNORM };
            hr = o5->DuplicateOutput1(dev.Get(), 0, ARRAYSIZE(formats), formats, &dup);
        }
        if (FAILED(hr)) {
            ComPtr<IDXGIOutput1> o1;
            if (SUCCEEDED(output.As(&o1))) hr = o1->DuplicateOutput(dev.Get(), &dup);
        }
        if (FAILED(hr)) { dup.Reset(); dupFailures++; return false; }
        DXGI_OUTDUPL_DESC dd{};
        dup->GetDesc(&dd);
        rotation = dd.Rotation;
        freshDup = true;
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
    bool Sample(bool& deviceLost) {
        if (!dup) {
            const int64_t now = QpcNow();
            if (now - lastInitAttempt < QpcFreq() / 4) return false;
            lastInitAttempt = now;
            if (!CreateDup()) {
                if (dupFailures >= 8) deviceLost = true;   // display topology changed: start over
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
        if (info.LastPresentTime.QuadPart != 0 || freshDup || !desk) {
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
                    freshDup = false;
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
                                             showCursor ? curXor.Get() : blankSrv.Get() };
        ctx->PSSetShaderResources(0, 3, srvs);
        ID3D11SamplerState* smps[] = { sampler.Get() };
        ctx->PSSetSamplers(0, 1, smps);
        ctx->Draw(3, 0);
        ctx->CopyResource(staging[slot].Get(), rt.Get());
        ctx->Flush();   // start the GPU work now so the readback is ready by the next tick
        slotState[slot] = Pending;
        return slot;
    }

    void CollectReturned() {
        std::vector<int> r;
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

    // Asks the encoder to let go of every mapped slot and waits until it did.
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

    int64_t TimestampOf(int64_t tick) const {
        return kTimestampBase + tick * cfg.fpsD * kTicksPerSecond / cfg.fpsN;
    }

    void CaptureThread() {
        SetThreadDescription(GetCurrentThread(), L"FluxOMT capture");
        DWORD taskIndex = 0;
        HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Capture", &taskIndex);
        if (mmcss) AvSetMmThreadPriority(mmcss, AVRT_PRIORITY_HIGH);
        else SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

        PreciseTimer timer;
        const int64_t freq = QpcFreq();
        const int64_t interval = freq * cfg.fpsD / cfg.fpsN;
        int64_t tick = 0;
        int     pending = -1;
        int64_t pendingTs = 0;
        bool    dirty = true;     // the desktop changed since the last frame we rendered
        bool    haveFrame = false; // the encoder holds something it can repeat

        for (;;) {
            const int64_t target = origin + tick * cfg.fpsD * freq / cfg.fpsN;
            if (!timer.WaitUntil(target, stopEvent)) break;
            const int64_t late = QpcNow() - target;
            if (late > interval * 2) {      // the system stalled: resynchronise instead of bursting
                const int64_t skip = late / interval;
                tick += skip;
                stats->ticksLate += (uint64_t)skip;
            }

            CollectReturned();

            const bool hasReceivers = omt_send_connections(sender) > 0;

            // 1. deliver what was rendered one tick ago (the GPU has had a full frame to finish it)
            if (pending >= 0) {
                D3D11_MAPPED_SUBRESOURCE map{};
                if (SUCCEEDED(ctx->Map(staging[pending].Get(), 0, D3D11_MAP_READ, 0, &map))) {
                    slotState[pending] = Busy;
                    Msg m;
                    m.type = MsgType::New; m.slot = pending;
                    m.data = static_cast<uint8_t*>(map.pData); m.pitch = (int)map.RowPitch;
                    m.w = outW; m.h = outH; m.ts = pendingTs;
                    Post(m);
                    haveFrame = true;
                } else {
                    slotState[pending] = Free;
                    dirty = true;
                }
                pending = -1;
            } else if (hasReceivers && haveFrame && tick > 0) {
                Msg m;
                m.type = MsgType::Repeat; m.ts = TimestampOf(tick - 1);
                Post(m);
            }

            // 2. sample the desktop
            if (!dev) {
                const int64_t now = QpcNow();
                if (now - lastInitAttempt > freq / 2) {
                    lastInitAttempt = now;
                    InitDevice();
                }
            }
            if (dev) {
                bool deviceLost = false;
                if (Sample(deviceLost)) dirty = true;
                if (deviceLost) {
                    ReleaseDevice();
                    dirty = true;
                } else if (dirty && hasReceivers && desk) {
                    // With nobody connected we keep tracking the desktop but spend nothing on rendering.
                    const int slot = Render();
                    if (slot >= 0) {
                        pending = slot;
                        pendingTs = TimestampOf(tick);
                        dirty = false;
                    } else if (dev) {
                        stats->framesDropped++;
                    }
                }
            }
            tick++;
        }
        if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    }

    // ---------------------------------------------------------------- encoder

    void EncodeThread() {
        SetThreadDescription(GetCurrentThread(), L"FluxOMT encoder");
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

        void* codec = nullptr;
        int   cw = 0, ch = 0;
        std::vector<uint8_t> out;
        int   outLen = 0;
        int   held = -1;
        uint8_t* heldData = nullptr;
        int   heldPitch = 0;
        bool  needEncode = false;   // the held picture has never been encoded
        bool  refine = false;       // still converging on a static picture
        bool  wentDown = false;

        auto giveBack = [&](int slot) {
            std::lock_guard<std::mutex> lock(mx);
            returned.push_back(slot);
        };
        auto encode = [&]() {
            const int q0 = vmx.GetQuality(codec);
            const int64_t t0 = QpcNow();
            int len = 0;
            if (vmx.EncodeUYVY(codec, heldData, heldPitch, 0) == 0)
                len = vmx.SaveTo(codec, out.data(), (int)out.size());
            const int us = (int)((QpcNow() - t0) * 1'000'000 / QpcFreq());
            if (len <= 0) { needEncode = false; refine = false; return; }
            outLen = len;
            const int prev = stats->encodeMicros.load(std::memory_order_relaxed);
            stats->encodeMicros = prev ? (prev * 7 + us) / 8 : us;
            stats->quality = q0;
            stats->framesEncoded++;
            // SaveTo() retargets the quality for the next frame. On a static picture we keep
            // re-encoding until it settles, so a still desktop ends up as sharp as the bitrate allows.
            const int q1 = vmx.GetQuality(codec);
            if (needEncode) { refine = true; wentDown = false; needEncode = false; }
            if (q1 == q0 || wentDown) refine = false;
            else if (q1 < q0) wentDown = true;
        };
        auto send = [&](int64_t ts) {
            if (outLen <= 0) return;
            OMTMediaFrame f{};
            f.Type = OMTFrameType_Video;
            f.Timestamp = ts;
            f.Codec = OMTCodec_VMX1;
            f.Width = cw; f.Height = ch;
            f.Stride = cw * 2;
            f.Flags = OMTVideoFlags_None;
            f.FrameRateN = cfg.fpsN; f.FrameRateD = cfg.fpsD;
            f.AspectRatio = (float)cw / (float)ch;
            f.ColorSpace = OMTColorSpace_BT709;
            f.Data = out.data();
            f.DataLength = outLen;
            omt_send(sender, &f);
            stats->framesSent++;
            stats->bytesSent += (uint64_t)outLen;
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
                if (m.type != MsgType::Reset) {
                    for (const Msg& q : queue) {
                        if (q.type == MsgType::New || (q.type == MsgType::Repeat && m.type == MsgType::Repeat)) { skip = true; break; }
                    }
                }
                if (skip && m.type == MsgType::New) returned.push_back(m.slot);
            }
            if (skip) { stats->framesDropped++; continue; }

            if (m.type == MsgType::Reset) {
                if (held >= 0) { giveBack(held); held = -1; }
                needEncode = false; refine = false;
                std::lock_guard<std::mutex> lock(mx);
                resetAck = true;
                cvAck.notify_all();
                continue;
            }

            if (m.type == MsgType::New) {
                if (held >= 0) giveBack(held);
                held = m.slot; heldData = m.data; heldPitch = m.pitch;
                if (!codec || m.w != cw || m.h != ch) {
                    if (codec) vmx.Destroy(codec);
                    cw = m.w; ch = m.h;
                    codec = vmx.Create(VmxSize{ cw, ch }, kVmxProfileOmtHq, kVmxColorSpaceBt709);
                    const double fps = (double)cfg.fpsN / cfg.fpsD;
                    const double bytesPerFrame = cfg.mbps * 1'000'000.0 / 8.0 / fps;
                    vmx.SetEncodingParameters(codec, (int)(bytesPerFrame * 0.95), (int)(bytesPerFrame * 1.05),
                                              cfg.minQuality, cfg.dcShift);
                    out.assign((size_t)cw * ch * 3 + 65536, 0);
                    outLen = 0;
                }
                needEncode = true;
            }

            if (codec && omt_send_connections(sender) > 0) {
                if (held >= 0 && (needEncode || refine)) encode();
                send(m.ts);
            }
            if (held >= 0 && !needEncode && !refine) { giveBack(held); held = -1; }
        }
        if (held >= 0) giveBack(held);
        if (codec) vmx.Destroy(codec);
    }
};

VideoEngine::VideoEngine() = default;
VideoEngine::~VideoEngine() { Stop(); }

bool VideoEngine::Start(void* sender, const VideoConfig& cfg, int64_t originQpc, std::wstring& error) {
    Stop();
    auto d = new Impl();
    d->stats = &stats;
    if (!d->vmx.Load()) {
        delete d;
        error = L"libvmx.dll est introuvable ou incompatible.";
        return false;
    }
    stats.framesSent = 0; stats.framesEncoded = 0; stats.framesDropped = 0; stats.ticksLate = 0; stats.bytesSent = 0;
    stats.encodeMicros = 0; stats.quality = 0; stats.width = 0; stats.height = 0; stats.captureOk = false;
    d->sender = static_cast<omt_send_t*>(sender);
    d->cfg = cfg;
    if (d->cfg.fpsN <= 0 || d->cfg.fpsD <= 0) { d->cfg.fpsN = 60; d->cfg.fpsD = 1; }
    d->origin = originQpc;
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
    {
        // every slot is back now: unmap whatever is still mapped before releasing the device
        std::lock_guard<std::mutex> lock(d->mx);
        d->returned.clear();
    }
    if (d->ctx) {
        for (int i = 0; i < kSlots; i++)
            if (d->slotState[i] == Impl::Busy && d->staging[i]) d->ctx->Unmap(d->staging[i].Get(), 0);
    }
    CloseHandle(d->stopEvent);
    delete d;
    stats.captureOk = false;
}
