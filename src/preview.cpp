#include "preview.h"
#include "camera.h"
#include "scale.h"
#include "video.h"

#include <algorithm>
#include <cmath>
#include <mutex>
#include <thread>

namespace {

constexpr UINT kMsgPicture = WM_APP + 1;        // the capture thread has something new
constexpr int kBoxW = 320, kBoxH = 180;         // largest picture, in pixels

struct MonitorRect { const wchar_t* name; RECT rect; bool found; };
BOOL CALLBACK FindMonitor(HMONITOR mon, HDC, LPRECT, LPARAM data) {
    auto* m = reinterpret_cast<MonitorRect*>(data);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(mon, &mi) && _wcsicmp(mi.szDevice, m->name) == 0) { m->rect = mi.rcMonitor; m->found = true; return FALSE; }
    return TRUE;
}

// The box of the picture: the output's proportions, as large as fits in kBoxW x kBoxH.
void BoxFor(double aspect, int& w, int& h) {
    w = kBoxW; h = (int)std::lround(kBoxW / aspect);
    if (h > kBoxH) { h = kBoxH; w = (int)std::lround(kBoxH * aspect); }
    w = std::max(w, 2); h = std::max(h, 2);
}

} // namespace

// ------------------------------------------------------------------ capture thread

struct PreviewWindow::Capture {
    HWND notify;
    PreviewSettings settings;
    HANDLE quit = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::thread thread;

    std::mutex mx;
    std::vector<uint8_t> pixels;        // BGRX
    int w = 0, h = 0;
    std::wstring status;                // shown instead of the picture when not empty
    bool fresh = false;

    Capture(HWND window, const PreviewSettings& s) : notify(window), settings(s) {
        thread = std::thread([this] { Run(); });
    }
    ~Capture() {
        SetEvent(quit);
        if (thread.joinable()) thread.join();
        CloseHandle(quit);
    }

    void Deliver(std::vector<uint8_t>& px, int pw, int ph, const std::wstring& why) {
        {
            std::lock_guard<std::mutex> lock(mx);
            if (pw) { std::swap(pixels, px); w = pw; h = ph; }
            status = why;
            fresh = true;
        }
        PostMessageW(notify, kMsgPicture, 0, 0);
    }
    bool Wait(DWORD ms) { return WaitForSingleObject(quit, ms) != WAIT_OBJECT_0; }

    void Run() {
        SetThreadDescription(GetCurrentThread(), L"FluxOMT preview");
        if (!settings.camera) Screen();
        else if (settings.live) Engine();
        else Camera();
    }

    // A display, through GDI: what Windows shows on it, scaled down by the graphics driver.
    void Screen() {
        std::vector<uint8_t> px;
        HDC screen = GetDC(nullptr);
        HDC mem = CreateCompatibleDC(screen);
        HBITMAP dib = nullptr;
        void* bits = nullptr;
        int bw = 0, bh = 0;
        do {
            MonitorRect m{ settings.id.c_str(), {}, false };
            EnumDisplayMonitors(nullptr, nullptr, FindMonitor, reinterpret_cast<LPARAM>(&m));
            if (!m.found) { Deliver(px, 0, 0, L"Écran introuvable"); continue; }
            const RECT& r = m.rect;
            const int sw = r.right - r.left, sh = r.bottom - r.top;
            if (sw < 2 || sh < 2) continue;
            int tw, th;
            BoxFor(settings.outW > 0 && settings.outH > 0 ? (double)settings.outW / settings.outH : (double)sw / sh, tw, th);
            if (!dib || tw != bw || th != bh) {
                if (dib) DeleteObject(dib);
                BITMAPINFO bi{};
                bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
                bi.bmiHeader.biWidth = tw; bi.bmiHeader.biHeight = -th;     // top-down
                bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
                dib = CreateDIBSection(mem, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
                if (!dib) break;
                SelectObject(mem, dib);
                bw = tw; bh = th;
            }
            // the screen fitted in the box, as the stream does it
            const double k = std::min((double)tw / sw, (double)th / sh);
            const int pw = std::max(1, (int)std::lround(sw * k)), ph = std::max(1, (int)std::lround(sh * k));
            const int ox = (tw - pw) / 2, oy = (th - ph) / 2;
            PatBlt(mem, 0, 0, tw, th, BLACKNESS);
            SetStretchBltMode(mem, COLORONCOLOR);
            StretchBlt(mem, ox, oy, pw, ph, screen, r.left, r.top, sw, sh, SRCCOPY);
            if (settings.cursor) {
                CURSORINFO ci{ sizeof(ci) };
                if (GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) && ci.hCursor && PtInRect(&r, ci.ptScreenPos)) {
                    ICONINFO ii{};
                    if (GetIconInfo(ci.hCursor, &ii)) {
                        // at least a few pixels, or it would vanish in a small picture
                        const int size = std::max(10, (int)std::lround(GetSystemMetrics(SM_CXCURSOR) * k));
                        const double ck = (double)size / GetSystemMetrics(SM_CXCURSOR);
                        DrawIconEx(mem, ox + (int)std::lround((ci.ptScreenPos.x - r.left) * k - ii.xHotspot * ck),
                                   oy + (int)std::lround((ci.ptScreenPos.y - r.top) * k - ii.yHotspot * ck), ci.hCursor, size, size, 0, nullptr, DI_NORMAL);
                        if (ii.hbmMask) DeleteObject(ii.hbmMask);
                        if (ii.hbmColor) DeleteObject(ii.hbmColor);
                    }
                }
            }
            GdiFlush();
            px.assign(static_cast<uint8_t*>(bits), static_cast<uint8_t*>(bits) + (size_t)tw * th * 4);
            Deliver(px, tw, th, L"");
        } while (Wait(250));
        if (dib) DeleteObject(dib);
        DeleteDC(mem);
        ReleaseDC(nullptr, screen);
    }

    // A camera that is not on air: opened at a small size, just for the picture.
    void Camera() {
        const bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
        std::vector<uint8_t> px, frame;
        {
            CameraCapture cam;
            cam.SetAbort(quit);
            Deliver(px, 0, 0, L"Ouverture de la caméra…");
            if (!cam.Open(settings.id, 30, 1, 640, 360)) {
                const std::wstring why = cam.Error();
                Deliver(px, 0, 0, why.find(L"800705AA") != std::wstring::npos || why.find(L"80070005") != std::wstring::npos
                                      ? L"Caméra utilisée par une autre application" : L"Caméra indisponible");
            } else {
                int64_t lastFrame = QpcNow();
                do {
                    CameraFrame f;
                    if (cam.Latest(frame, f)) {
                        lastFrame = QpcNow();
                        int tw = 0, th = 0;
                        const int cs = f.colorSpace ? f.colorSpace : (f.height >= 720 ? 709 : 601);
                        MakeThumbnail(frame.data(), f.width, f.height, f.stride, f.fmt, cs, settings.outW, settings.outH, kBoxW, kBoxH, px, tw, th);
                        if (tw) Deliver(px, tw, th, L"");
                    } else if (QpcNow() - lastFrame > QpcFreq() * 3) {
                        Deliver(px, 0, 0, L"La caméra n'envoie pas d'image");
                        lastFrame = QpcNow();
                    }
                } while (Wait(125));
                cam.Close();
            }
        }
        if (com) CoUninitialize();
    }

    // On air with a camera: the engine has the device and makes the thumbnails.
    void Engine() {
        std::vector<uint8_t> px;
        do {
            int tw = 0, th = 0;
            if (settings.live->Thumbnail(px, tw, th)) Deliver(px, tw, th, L"");
        } while (Wait(125));
    }
};

// ------------------------------------------------------------------ the picture

struct PreviewWindow::Picture : ui::Control {
    std::vector<uint8_t> pixels;
    int w = 0, h = 0;
    std::wstring status;
    bool fresh = false;
    ComPtr<ID2D1Bitmap> bitmap;
    ComPtr<ID2D1RenderTarget> owner;        // held: a new target can never reuse its address

    void paint(ui::Canvas& c) override {
        c.fillRound(r, 6, ui::Rgb(0, 0, 0));
        if (status.empty() && w > 0) {
            if (!bitmap || owner.Get() != c.rt || fresh) {
                D2D1_SIZE_U size = bitmap ? bitmap->GetPixelSize() : D2D1_SIZE_U{};
                if (!bitmap || owner.Get() != c.rt || size.width != (UINT32)w || size.height != (UINT32)h) {
                    bitmap.Reset();
                    const D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
                    if (SUCCEEDED(c.rt->CreateBitmap(D2D1::SizeU(w, h), props, &bitmap))) owner = c.rt;
                }
                if (bitmap) bitmap->CopyFromMemory(nullptr, pixels.data(), w * 4);
                fresh = false;
            }
            if (bitmap) {
                // the box keeps the output's proportions; it is fitted in the control
                const float k = std::min(r.w / w, r.h / h), dw = w * k, dh = h * k;
                const D2D1_RECT_F dst = { r.cx() - dw / 2, r.cy() - dh / 2, r.cx() + dw / 2, r.cy() + dh / 2 };
                c.clip(r);
                c.rt->DrawBitmap(bitmap.Get(), dst, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                c.unclip();
            }
        } else if (!status.empty()) {
            c.text(status, r.inset(12), ui::Font{ 13.0f }, ui::Rgb(255, 255, 255, 170), ui::Align::Center, true);
        }
    }
    DWORD accRole() const override { return ROLE_SYSTEM_GRAPHIC; }
    std::wstring accValue() const override { return status.empty() ? L"aperçu de l'image envoyée" : status; }
};

// ------------------------------------------------------------------ window

PreviewWindow::PreviewWindow(ui::View* owner, std::function<void()> closed)
    : ui::View(owner, L"Aperçu", kBoxW + 24, kBar + kBoxH + 12 + 28, false), closed_(std::move(closed)), owner_(owner) {
    picture_ = add(new Picture);
    picture_->r = { 12, kBar, (float)kBoxW, (float)kBoxH };
    picture_->accName = L"Aperçu";
    caption_ = label(L"", { 12, kBar + kBoxH + 4, (float)kBoxW, 24 }, ui::Font{ 12.0f, ui::Weight::Regular, true }, true, ui::Align::Center);
    canClose = [this] { if (closed_) closed_(); return false; };      // the owner destroys the window
}

PreviewWindow::~PreviewWindow() { capture_.reset(); }

void PreviewWindow::configure(const PreviewSettings& s) {
    caption_->text = s.caption;
    caption_->repaint();
    if (running_ && capture_ && s == current_) return;
    capture_.reset();           // the previous source is released first (a camera may be needed next)
    current_ = s;
    capture_ = std::make_unique<Capture>(hwnd(), s);
    running_ = true;
}

void PreviewWindow::pause() {
    capture_.reset();
    running_ = false;
}

void PreviewWindow::fitTo(int w, int h) {
    if (w <= 0 || h <= 0 || (w == shownW_ && h == shownH_)) return;
    shownW_ = w; shownH_ = h;
    // as wide as the box, as tall as the proportions want (a very tall picture gets narrower)
    float pw = (float)kBoxW, ph = std::round(kBoxW * (float)h / w);
    if (ph > kBoxH) { ph = (float)kBoxH; pw = std::round(kBoxH * (float)w / h); }
    ph = std::max(ph, 40.0f);
    picture_->r = { 12 + (kBoxW - pw) / 2, kBar, pw, ph };
    caption_->r = { 12, kBar + ph + 4, (float)kBoxW, 24 };
    resize(kBoxW + 24, kBar + ph + 12 + 28);
    if (owner_) placeBeside(owner_);
}

void PreviewWindow::placeBeside(ui::View* owner) {
    RECT o, me;
    GetWindowRect(owner->hwnd(), &o);
    GetWindowRect(hwnd(), &me);
    const int w = me.right - me.left, h = me.bottom - me.top, gap = (int)std::lround(12 * scale());
    MONITORINFO mi{ sizeof(mi) };
    GetMonitorInfoW(MonitorFromRect(&o, MONITOR_DEFAULTTONEAREST), &mi);
    const RECT& work = mi.rcWork;
    // beside the window, level with its content; on the side with room, else over its right edge
    int x = o.right + gap;
    if (x + w > work.right) x = o.left - gap - w;
    if (x < work.left) x = std::max<int>(work.left, o.right - w - gap);
    const int y = std::clamp<int>(o.top + (int)std::lround(kBar * owner->scale()), work.top, std::max<int>(work.top, work.bottom - h));
    SetWindowPos(hwnd(), nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

bool PreviewWindow::onCommand(UINT msg, WPARAM, LPARAM) {
    if (msg != kMsgPicture) return false;
    if (!capture_) return true;
    {
        std::lock_guard<std::mutex> lock(capture_->mx);
        if (!capture_->fresh) return true;
        capture_->fresh = false;
        if (capture_->w) {
            std::swap(picture_->pixels, capture_->pixels);
            picture_->w = capture_->w; picture_->h = capture_->h;
            picture_->fresh = true;
        }
        picture_->status = capture_->status;
    }
    if (picture_->w && picture_->status.empty()) fitTo(picture_->w, picture_->h);
    picture_->repaint();
    return true;
}

bool PreviewWindow::onKey(WPARAM vk, bool, bool) {
    if (vk == VK_ESCAPE) { if (closed_) closed_(); return true; }
    return false;
}
