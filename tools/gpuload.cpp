// Development tool - stands in for a game in the foreground: a window that keeps the graphics card
// busy with a heavy pixel shader, presented as fast as it can, plus some busy CPU threads. Used
// to check that the Multiviewer stays smooth behind it.
// Usage: gpuload [seconds] [x y width height] [cpu threads] [shader loops]
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "user32.lib")

using Microsoft::WRL::ComPtr;

static const char* kShader = R"(
cbuffer P : register(b0) { float t; uint loops; float2 pad; };
float4 VS(uint id : SV_VertexID) : SV_Position {
    float2 p = float2((id << 1) & 2, id & 2);
    return float4(p * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 PS(float4 pos : SV_Position) : SV_Target {
    float2 uv = pos.xy * 0.001;
    float a = 0;
    [loop] for (uint i = 0; i < loops; i++) { uv = float2(sin(uv.y * 1.7 + t), cos(uv.x * 1.3 - t)); a += uv.x * uv.y; }
    return float4(frac(a), frac(a * 0.5), frac(a * 0.25), 1);
}
)";

static LRESULT CALLBACK Proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcW(h, m, w, l);
}

int main(int argc, char** argv) {
    const double seconds = argc > 1 ? atof(argv[1]) : 30;
    const int x = argc > 5 ? atoi(argv[2]) : 0, y = argc > 5 ? atoi(argv[3]) : 0;
    const int w = argc > 5 ? atoi(argv[4]) : 1920, h = argc > 5 ? atoi(argv[5]) : 1080;
    const int cpu = argc > 6 ? atoi(argv[6]) : 0;
    const UINT loops = argc > 7 ? (UINT)atoi(argv[7]) : 400;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    WNDCLASSW wc{};
    wc.lpfnWndProc = Proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"FluxGpuLoad";
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"Charge GPU (test)", WS_POPUP | WS_VISIBLE, x, y, w, h, nullptr, nullptr, wc.hInstance, nullptr);
    SetForegroundWindow(hwnd);

    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx))) return 1;
    ComPtr<IDXGIDevice> dxgiDev; dev.As(&dxgiDev);
    ComPtr<IDXGIAdapter> adapter; dxgiDev->GetAdapter(&adapter);
    ComPtr<IDXGIFactory2> factory; adapter->GetParent(IID_PPV_ARGS(&factory));
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = w; sd.Height = h; sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1; sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.BufferCount = 3;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    ComPtr<IDXGISwapChain1> swap;
    if (FAILED(factory->CreateSwapChainForHwnd(dev.Get(), hwnd, &sd, nullptr, nullptr, &swap))) {
        sd.Flags = 0;
        if (FAILED(factory->CreateSwapChainForHwnd(dev.Get(), hwnd, &sd, nullptr, nullptr, &swap))) return 1;
    }
    const bool tearing = sd.Flags != 0;
    ComPtr<ID3DBlob> vsb, psb, err;
    if (FAILED(D3DCompile(kShader, strlen(kShader), nullptr, nullptr, nullptr, "VS", "vs_5_0", 0, 0, &vsb, &err)) ||
        FAILED(D3DCompile(kShader, strlen(kShader), nullptr, nullptr, nullptr, "PS", "ps_5_0", 0, 0, &psb, &err))) {
        printf("shader: %s\n", err ? (const char*)err->GetBufferPointer() : "?");
        return 1;
    }
    ComPtr<ID3D11VertexShader> vs; ComPtr<ID3D11PixelShader> ps;
    dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs);
    dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps);
    struct { float t; UINT loops; float pad[2]; } params{ 0, loops, {} };
    D3D11_BUFFER_DESC bd{ sizeof(params), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER };
    ComPtr<ID3D11Buffer> cb; dev->CreateBuffer(&bd, nullptr, &cb);
    ComPtr<ID3D11Texture2D> back; swap->GetBuffer(0, IID_PPV_ARGS(&back));
    ComPtr<ID3D11RenderTargetView> rtv; dev->CreateRenderTargetView(back.Get(), nullptr, &rtv);

    std::atomic<bool> stop{ false };
    std::vector<std::thread> burners;
    for (int i = 0; i < cpu; i++) burners.emplace_back([&] { volatile double v = 1; while (!stop) for (int k = 0; k < 100000; k++) v = v * 1.0000001 + 0.5; });

    LARGE_INTEGER f, t0, t; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t0);
    int frames = 0;
    for (;;) {
        MSG msg;
        bool quit = false;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { if (msg.message == WM_QUIT) quit = true; DispatchMessageW(&msg); }
        QueryPerformanceCounter(&t);
        const double el = (double)(t.QuadPart - t0.QuadPart) / f.QuadPart;
        if (quit || el >= seconds) { printf("charge : %d images en %.0f s (%.0f/s)\n", frames, el, frames / el); break; }
        params.t = (float)el;
        ctx->UpdateSubresource(cb.Get(), 0, nullptr, &params, 0, 0);
        D3D11_VIEWPORT vp{ 0, 0, (float)w, (float)h, 0, 1 };
        ctx->RSSetViewports(1, &vp);
        ctx->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        ctx->VSSetShader(vs.Get(), nullptr, 0);
        ctx->PSSetShader(ps.Get(), nullptr, 0);
        ctx->PSSetConstantBuffers(0, 1, cb.GetAddressOf());
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->Draw(3, 0);
        swap->Present(0, tearing ? DXGI_PRESENT_ALLOW_TEARING : 0);
        frames++;
    }
    stop = true;
    for (auto& b : burners) b.join();
    DestroyWindow(hwnd);
    return 0;
}
