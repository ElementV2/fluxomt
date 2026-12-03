// motion - shows a small window that changes every display frame, to load the capture/encode
// path with a picture that is never static. Usage: motion [seconds]
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdlib>
#include <cstdint>
#include <vector>

int WINAPI WinMain(HINSTANCE inst, HINSTANCE, LPSTR cmd, int) {
    const int seconds = cmd && *cmd ? atoi(cmd) : 15;
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = inst;
    wc.lpszClassName = L"FluxMotionTest";
    RegisterClassW(&wc);
    const int w = 960, h = 540;
    HWND hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, wc.lpszClassName, L"FluxOMT motion test",
                                WS_POPUP | WS_VISIBLE, 40, 40, w, h, nullptr, nullptr, inst, nullptr);
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = w; bi.bmiHeader.biHeight = -h; bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
    std::vector<uint32_t> px((size_t)w * h);
    const DWORD end = GetTickCount() + seconds * 1000;
    uint32_t frame = 0, seed = 12345;
    HDC dc = GetDC(hwnd);
    while (GetTickCount() < end) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
        // moving colour bars plus a band of noise: a hard picture for an intra codec
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                uint32_t c;
                if (y > h * 2 / 3) { seed = seed * 1664525u + 1013904223u; c = seed >> 8; }
                else { const int v = (x + frame * 6) & 255; c = (uint32_t)(v << 16 | ((x * y / 512 + frame * 3) & 255) << 8 | (255 - v)); }
                px[(size_t)y * w + x] = c;
            }
        }
        SetDIBitsToDevice(dc, 0, 0, w, h, 0, 0, 0, h, px.data(), &bi, DIB_RGB_COLORS);
        frame++;
        Sleep(2);
    }
    ReleaseDC(hwnd, dc);
    DestroyWindow(hwnd);
    return 0;
}
