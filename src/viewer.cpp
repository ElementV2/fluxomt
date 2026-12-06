// FluxOMT Multiviewer - shows several OMT sources of the network in one window, laid out in a grid.
//
// Every tile receives its source in preview mode (the 1/8 layer of each VMX frame: about ten times
// less data than the full stream, decoded at a fraction of the cost). A double-click shows one
// source alone, in full quality, without reconnecting.
//
// The window, its title bar and its menus use the same kit as FluxOMT (ui.h). The mosaic itself is
// drawn by the renderer (mvrender.h) on its own thread, in a child window laid over the tiles:
// the tiles here are only what the mouse, the keyboard and screen readers talk to.
#include "common.h"
#include "mvaudio.h"
#include "mvrender.h"
#include "receiver.h"
#include "ui.h"
#include "update.h"
#include "version.h"
#include "libomt.h"

#include <dxgi1_2.h>
#include <windowsx.h>
#include <objbase.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <algorithm>
#include <map>
#include <cmath>
#include <functional>
#include <memory>
#include <mutex>

namespace {

using ui::Color;
using ui::Font;
using ui::Rect;
using ui::Weight;

constexpr UINT kMsgSources = WM_APP + 11;    // the list of sources changed
constexpr UINT kMsgUpdate = WM_APP + 12;     // the check for a newer version finished
constexpr UINT kMsgCloseOutput = WM_APP + 13; // the output on another screen asks to be closed
constexpr UINT_PTR kSaveTimer = 1, kCursorTimer = 2, kInfoTimer = 3;
constexpr int kMaxTiles = 16;
constexpr int kMaxAutoFull = 4;              // "Auto" never puts more tiles than this in full quality
const wchar_t* const kCanvasClass = L"FluxOMTMultiviewerCanvas";

// ------------------------------------------------------------------ helpers

std::wstring Wide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}
std::string Utf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}
D2D1_COLOR_F ToD2D(const Color& c) { return D2D1::ColorF(c.r, c.g, c.b, c.a); }

// "HOST (Name)" -> name and host
void SplitAddress(const std::string& address, std::wstring& name, std::wstring& host) {
    const std::wstring a = Wide(address);
    const size_t open = a.find(L" ("), close = a.rfind(L')');
    if (open != std::wstring::npos && close != std::wstring::npos && close > open) {
        host = a.substr(0, open);
        name = a.substr(open + 2, close - open - 2);
    } else {
        name = a;
        host.clear();
    }
}
// "Test 2" before "Test 10", as people count
void SortNaturally(std::vector<std::string>& list) {
    std::sort(list.begin(), list.end(), [](const std::string& a, const std::string& b) {
        return StrCmpLogicalW(Wide(a).c_str(), Wide(b).c_str()) < 0;
    });
}

// Settings: %APPDATA%\FluxOMT\multiviewer.ini, in UTF-16 so that any source name survives.
std::wstring IniPath() {
    static std::wstring path;
    if (!path.empty()) return path;
    wchar_t* appdata = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &appdata))) {
        path = std::wstring(appdata) + L"\\FluxOMT";
        CreateDirectoryW(path.c_str(), nullptr);
        path += L"\\multiviewer.ini";
    }
    CoTaskMemFree(appdata);
    return path;
}
std::wstring IniGet(const std::wstring& key, const wchar_t* fallback = L"") {
    std::wstring buf(4096, L'\0');
    const DWORD n = GetPrivateProfileStringW(L"multiviewer", key.c_str(), fallback, buf.data(), (DWORD)buf.size(), IniPath().c_str());
    buf.resize(n);
    return buf;
}
int IniInt(const std::wstring& key, int fallback) {
    const std::wstring s = IniGet(key);
    if (s.empty()) return fallback;
    wchar_t* end = nullptr;
    const long v = wcstol(s.c_str(), &end, 10);
    return end && end != s.c_str() ? (int)v : fallback;
}
// The whole file in one go (a temporary file, then a rename): no half-written settings, and one
// disk write instead of one per value.
void IniWrite(const std::vector<std::pair<std::wstring, std::wstring>>& values) {
    std::wstring text = L"\xFEFF[multiviewer]\r\n";
    for (const auto& v : values) text += v.first + L"=\"" + v.second + L"\"\r\n";   // quoted: spaces at the ends survive
    const std::wstring path = IniPath(), temp = path + L".tmp";
    HANDLE f = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD put = 0;
    const DWORD bytes = (DWORD)(text.size() * sizeof(wchar_t));
    const bool ok = WriteFile(f, text.data(), bytes, &put, nullptr) != FALSE && put == bytes;
    CloseHandle(f);
    if (ok && MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        WritePrivateProfileStringW(nullptr, nullptr, nullptr, path.c_str());   // drop Windows' cached copy
        return;
    }
    DeleteFileW(temp.c_str());
    // Renaming over the file fails while another program has it open (an editor, a backup or
    // sync tool): then it is written in place, which those programs allow.
    if (!ok) return;
    HANDLE direct = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (direct == INVALID_HANDLE_VALUE) return;
    put = 0;
    if (WriteFile(direct, text.data(), bytes, &put, nullptr)) SetEndOfFile(direct);
    CloseHandle(direct);
    WritePrivateProfileStringW(nullptr, nullptr, nullptr, path.c_str());
}

// ------------------------------------------------------------------ layouts

struct Cell { int x, y, w, h; };
struct Layout { const wchar_t* name; int cols, rows; std::vector<Cell> cells; };

std::vector<Layout> MakeLayouts() {
    auto grid = [](const wchar_t* name, int cols, int rows) {
        Layout l{ name, cols, rows, {} };
        for (int y = 0; y < rows; y++)
            for (int x = 0; x < cols; x++) l.cells.push_back({ x, y, 1, 1 });
        return l;
    };
    std::vector<Layout> v;
    v.push_back(grid(L"1 source", 1, 1));
    v.push_back(grid(L"2 côte à côte", 2, 1));
    v.push_back(grid(L"2 × 2", 2, 2));
    v.push_back(grid(L"3 × 3", 3, 3));
    v.push_back(grid(L"4 × 4", 4, 4));
    v.push_back({ L"1 grande + 5", 3, 3, { { 0, 0, 2, 2 }, { 2, 0, 1, 1 }, { 2, 1, 1, 1 }, { 0, 2, 1, 1 }, { 1, 2, 1, 1 }, { 2, 2, 1, 1 } } });
    v.push_back({ L"1 grande + 7", 4, 4, { { 0, 0, 3, 3 }, { 3, 0, 1, 1 }, { 3, 1, 1, 1 }, { 3, 2, 1, 1 },
                                           { 0, 3, 1, 1 }, { 1, 3, 1, 1 }, { 2, 3, 1, 1 }, { 3, 3, 1, 1 } } });
    v.push_back({ L"2 grandes + 4", 4, 3, { { 0, 0, 2, 2 }, { 2, 0, 2, 2 }, { 0, 2, 1, 1 }, { 1, 2, 1, 1 }, { 2, 2, 1, 1 }, { 3, 2, 1, 1 } } });
    return v;
}
const std::vector<Layout> kLayouts = MakeLayouts();

// ------------------------------------------------------------------ screens

// The name Windows shows in its display settings ("DELL U2720Q"), from the GDI device name.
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
        if (DisplayConfigGetDeviceInfo(&src.header) != ERROR_SUCCESS || wcscmp(src.viewGdiDeviceName, gdiName) != 0) continue;
        DISPLAYCONFIG_TARGET_DEVICE_NAME tgt{};
        tgt.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
        tgt.header.size = sizeof(tgt);
        tgt.header.adapterId = paths[i].targetInfo.adapterId;
        tgt.header.id = paths[i].targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&tgt.header) == ERROR_SUCCESS) return tgt.monitorFriendlyDeviceName;
    }
    return {};
}

struct Screen {
    HMONITOR monitor = nullptr;
    std::wstring device;            // "\\.\DISPLAY2": what is saved
    std::wstring name;              // what the menu says
    RECT rect{};
    bool primary = false;
};

// The screens, left to right, each with its name and size.
std::vector<Screen> EnumerateScreens() {
    std::vector<Screen> out;
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR m, HDC, LPRECT, LPARAM p) -> BOOL {
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        if (!GetMonitorInfoW(m, &mi)) return TRUE;
        Screen s;
        s.monitor = m;
        s.device = mi.szDevice;
        s.rect = mi.rcMonitor;
        s.primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
        s.name = MonitorFriendlyName(mi.szDevice);
        reinterpret_cast<std::vector<Screen>*>(p)->push_back(std::move(s));
        return TRUE;
    }, reinterpret_cast<LPARAM>(&out));
    std::sort(out.begin(), out.end(), [](const Screen& a, const Screen& b) {
        return a.rect.left != b.rect.left ? a.rect.left < b.rect.left : a.rect.top < b.rect.top;
    });
    for (size_t i = 0; i < out.size(); i++) {
        Screen& s = out[i];
        if (s.name.empty()) s.name = L"Écran " + std::to_wstring(i + 1);
        s.name += L"  —  " + std::to_wstring(s.rect.right - s.rect.left) + L" × " + std::to_wstring(s.rect.bottom - s.rect.top);
    }
    return out;
}

// What a receiver calls when it has a new picture: it wakes every display that shows it (the
// mosaic, and the output on another screen).
struct WakeHub {
    std::mutex lock;
    std::vector<std::function<void()>> wakers;
    void wake() {
        std::lock_guard<std::mutex> g(lock);
        for (auto& w : wakers) w();
    }
    void set(std::vector<std::function<void()>> list) {
        std::lock_guard<std::mutex> g(lock);
        wakers = std::move(list);
    }
};

// ------------------------------------------------------------------ output

const wchar_t* const kOutputClass = L"FluxOMTMultiviewerOutput";

// The selected source alone, over a whole screen: for a second screen in front of the director,
// a projector, a confidence monitor. Nothing is drawn over the picture; the pointer disappears
// when still. It opens without taking the focus from the mosaic, and a double-click or Escape
// closes it.
class OutputWindow {
public:
    std::function<void()> closeAsked;
    std::function<void(WPARAM)> keyPressed;     // other keys: handled by the mosaic (1 to 9...)

    explicit OutputWindow(const Screen& screen) : device_(screen.device) {
        static bool registered = false;
        HINSTANCE inst = GetModuleHandleW(nullptr);
        if (!registered) {
            WNDCLASSEXW wc{ sizeof(wc) };
            wc.style = CS_DBLCLKS;
            wc.lpfnWndProc = Proc;
            wc.hInstance = inst;
            wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            wc.lpszClassName = kOutputClass;
            registered = RegisterClassExW(&wc) != 0;
        }
        const RECT& r = screen.rect;
        hwnd_ = CreateWindowExW(WS_EX_TOOLWINDOW, kOutputClass, L"FluxOMT Multiviewer - sortie", WS_POPUP,
                                r.left, r.top, r.right - r.left, r.bottom - r.top, nullptr, nullptr, inst, this);
        renderer_ = std::make_unique<Renderer>(hwnd_);
        ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
        lastMove_ = GetTickCount64();
        SetTimer(hwnd_, 1, 500, nullptr);
    }
    ~OutputWindow() {
        renderer_.reset();
        if (hwnd_) DestroyWindow(hwnd_);
    }
    OutputWindow(const OutputWindow&) = delete;
    OutputWindow& operator=(const OutputWindow&) = delete;

    const std::wstring& device() const { return device_; }
    std::function<void()> waker() const { return renderer_->waker(); }
    float scale() const { return GetDpiForWindow(hwnd_) / 96.0f; }

    // The scene, with one tile: placed here over the whole window.
    void show(Scene scene) {
        scene_ = std::move(scene);
        present();
    }

private:
    void present() {
        RECT c{};
        GetClientRect(hwnd_, &c);
        for (TileView& t : scene_.tiles) t.rect = c;
        renderer_->setScene(scene_);
    }
    void cursor(bool shown) {
        hidden_ = !shown;
        POINT p;
        GetCursorPos(&p);
        if (WindowFromPoint(p) == hwnd_) SetCursor(shown ? LoadCursorW(nullptr, IDC_ARROW) : nullptr);
    }

    static LRESULT CALLBACK Proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE) SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        auto* self = reinterpret_cast<OutputWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!self) return DefWindowProcW(hwnd, msg, wp, lp);
        switch (msg) {
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: ValidateRect(hwnd, nullptr); return 0;
        case WM_SIZE:
            if (self->renderer_) { self->renderer_->resized(); self->present(); }
            return 0;
        case WM_DISPLAYCHANGE: case WM_DPICHANGED: {
            // the screen changed size, or went away
            if (WM_DPICHANGED == msg) self->scene_.scale = HIWORD(wp) / 96.0f;
            for (const Screen& s : EnumerateScreens()) {
                if (s.device != self->device_) continue;
                SetWindowPos(hwnd, nullptr, s.rect.left, s.rect.top, s.rect.right - s.rect.left, s.rect.bottom - s.rect.top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
                return 0;
            }
            if (self->closeAsked) PostMessageW(hwnd, WM_CLOSE, 0, 0);
            return 0;
        }
        case WM_CLOSE:
            if (self->closeAsked) self->closeAsked();       // destroys this window
            return 0;
        case WM_LBUTTONDBLCLK: PostMessageW(hwnd, WM_CLOSE, 0, 0); return 0;
        case WM_KEYDOWN:
            if (wp == VK_ESCAPE) PostMessageW(hwnd, WM_CLOSE, 0, 0);
            else if (self->keyPressed) self->keyPressed(wp);
            return 0;
        case WM_MOUSEMOVE: {
            const POINT p{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            if (p.x != self->lastPoint_.x || p.y != self->lastPoint_.y) {
                self->lastPoint_ = p;
                self->lastMove_ = GetTickCount64();
                if (self->hidden_) self->cursor(true);
            }
            return 0;
        }
        case WM_SETCURSOR:
            if (LOWORD(lp) == HTCLIENT) { SetCursor(self->hidden_ ? nullptr : LoadCursorW(nullptr, IDC_ARROW)); return TRUE; }
            break;
        case WM_TIMER:
            if (!self->hidden_ && GetTickCount64() - self->lastMove_ > 2500) self->cursor(false);
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    HWND hwnd_ = nullptr;
    std::wstring device_;
    std::unique_ptr<Renderer> renderer_;
    Scene scene_;
    ULONGLONG lastMove_ = 0;
    POINT lastPoint_{ -1, -1 };
    bool hidden_ = false;
};

class MultiView;

// ------------------------------------------------------------------ tile

// What the mouse, the keyboard and screen readers act on. The picture is drawn by the renderer.
struct Tile : ui::Control {
    MultiView* owner = nullptr;
    int index = 0;
    std::string address;            // empty: no source
    bool cleared = false;           // emptied on purpose: not refilled automatically
    std::shared_ptr<Receiver> rx;
    ReceiverInfo info;              // refreshed a few times a second
    bool full = false;              // receiving in full quality
    bool listening = false;         // its sound is played (it is the selected tile, and the sound is on)
    bool pinInfo = false;           // size, rate and data stay on screen
    int  quality = 0;               // 0: as the window's setting, 1: always the preview, 2: always full
    bool selected = false, dropTarget = false, dragging = false, solo = false;
    bool skipRelease = false;       // the release that ends a double-click
    float pressX = 0, pressY = 0;

    std::wstring name() const {
        if (address.empty()) return L"";
        std::wstring n, h;
        SplitAddress(address, n, h);
        return n;
    }

    bool interactive() const override { return true; }
    bool focusable() const override { return true; }
    float focusRadius() const override { return 0.0f; }
    void press(float x, float y) override;
    void drag(float x, float y) override;
    void release(float x, float y, bool inside) override;
    void doubleClick(float x, float y) override;
    void contextMenu(float x, float y) override;
    void activate() override;
    bool key(WPARAM vk, bool, bool) override;
    DWORD accRole() const override { return ROLE_SYSTEM_GRAPHIC; }
    std::wstring accValue() const override {
        if (address.empty()) return L"aucune source";
        const wchar_t* state = info.state == ReceiverInfo::Live ? L"en direct" : info.state == ReceiverInfo::Connecting ? L"connexion" : L"pas de signal";
        return name() + L", " + state;
    }
    std::wstring accAction() const override { return solo ? L"Revenir à la mosaïque" : L"Afficher seule"; }
};

LRESULT CALLBACK CanvasProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_NCHITTEST: return HTTRANSPARENT;        // the mouse belongs to the tiles underneath
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: ValidateRect(hwnd, nullptr); return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ------------------------------------------------------------------ window

class MultiView : public ui::View {
public:
    MultiView() : ui::View(nullptr, L"Multiviewer", 1280, 760, true) {
        for (int i = 0; i < kMaxTiles; i++) {
            auto* t = add(new Tile);
            t->owner = this;
            t->index = i;
            t->accName = L"Vignette " + std::to_wstring(i + 1);
            tiles_[i] = t;
        }
        layout_ = add(new ui::PopUp);
        layout_->accName = L"Disposition";
        layout_->maxText = 160;
        for (const Layout& l : kLayouts) layout_->add(l.name);
        layout_->activated = [this](int) { solo_ = -1; applyLayout(); scheduleSave(); };
        layout_->resized = [this] { placeBar(); };
        quality_ = add(new ui::PopUp);
        quality_->accName = L"Qualité des vignettes";
        quality_->maxText = 220;
        quality_->add(L"Aperçu (léger)");
        quality_->add(L"Auto (selon la taille)");
        quality_->add(L"Pleine qualité");
        quality_->activated = [this](int) { refreshQuality(); scheduleSave(); };
        quality_->resized = [this] { placeBar(); };
        mute_ = add(new ui::MuteButton);
        mute_->accName = L"Couper le son (M)";
        mute_->toggled = [this](bool) { applyVolume(); hear(); pushScene(); scheduleSave(); };
        volume_ = add(new ui::Slider);
        volume_->accName = L"Volume d'écoute";
        volume_->max = 100;
        volume_->snap = 80;
        volume_->valueText = [](int v) { return std::to_wstring(v) + L" %"; };
        volume_->changed = [this](int) { applyVolume(); };
        volume_->released = [this] { scheduleSave(); };
        full_ = add(new ui::Button);
        full_->text = L"Plein écran";
        full_->accName = L"Plein écran (F11)";
        full_->clicked = [this] { fullMenu(); };

        WNDCLASSEXW wc{ sizeof(wc) };
        wc.lpfnWndProc = CanvasProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kCanvasClass;
        RegisterClassExW(&wc);
        canvas_ = CreateWindowExW(0, kCanvasClass, L"", WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS, 0, 0, 16, 16, hwnd(), nullptr, wc.hInstance, nullptr);
        renderer_ = std::make_unique<Renderer>(canvas_);
        wakers_->set({ renderer_->waker() });

        load();
        setResizable(794, 509);             // the size of FluxOMT's window (main.cpp)
        discovery_ = std::make_unique<Discovery>([this] { PostMessageW(hwnd(), kMsgSources, 0, 0); });
        setTimer(kInfoTimer, 250);
        if (Updater::DueForAutomaticCheck()) updater_.check(hwnd(), kMsgUpdate, false, 4000);
        // the output comes back on its screen, if that screen is still there
        const std::wstring screen = IniGet(L"output");
        if (!screen.empty()) openOutput(screen);
    }
    ~MultiView() override { shutDown(); }

    void restorePlacement(int show) {
        const int x = IniInt(L"x", INT_MIN), y = IniInt(L"y", INT_MIN), w = IniInt(L"w", 0), h = IniInt(L"h", 0);
        if (x != INT_MIN && w > 200 && h > 150) {
            const bool maximised = IniInt(L"maximized", 0) != 0;
            WINDOWPLACEMENT wp{ sizeof(wp) };
            GetWindowPlacement(hwnd(), &wp);
            wp.rcNormalPosition = { x, y, x + w, y + h };
            wp.showCmd = maximised ? SW_SHOWMAXIMIZED : show;
            SetWindowPlacement(hwnd(), &wp);
            // landing on a monitor with another scale makes Windows suggest a rescaled size: the
            // size that was saved is the one that was on that monitor
            if (!maximised) SetWindowPos(hwnd(), nullptr, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
        } else {
            // first launch: centred, 1280 x 760 DIPs or what the monitor allows
            MONITORINFO mi{ sizeof(mi) };
            GetMonitorInfoW(MonitorFromWindow(hwnd(), MONITOR_DEFAULTTOPRIMARY), &mi);
            const RECT& wa = mi.rcWork;
            const int pw = std::min((int)(1280 * scale()), (int)(wa.right - wa.left) - 40);
            const int ph = std::min((int)(760 * scale()), (int)(wa.bottom - wa.top) - 40);
            SetWindowPos(hwnd(), nullptr, wa.left + (wa.right - wa.left - pw) / 2, wa.top + (wa.bottom - wa.top - ph) / 2, pw, ph,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            ShowWindow(hwnd(), show);
        }
        UpdateWindow(hwnd());
    }

    // ---- called by the tiles

    void select(int index) {
        bool changed = false;
        for (Tile* t : tiles_) if (t->selected != (t->index == index)) { t->selected = t->index == index; changed = true; }
        if (!changed) return;
        hear();                             // what is heard is the selected source
        if (output_) refreshQuality();      // the output shows the selected source in full quality
        pushScene();
        scheduleSave();
    }
    void dragOver(int from, float x, float y) {
        Tile* over = tileAt(x, y);
        bool changed = false;
        for (Tile* t : tiles_) {
            const bool target = t == over && t->index != from;
            if (t->dropTarget != target) { t->dropTarget = target; changed = true; }
        }
        if (changed) pushScene();
    }
    void dropOn(int from, float x, float y) {
        for (Tile* t : tiles_) t->dropTarget = false;
        Tile* to = tileAt(x, y);
        if (to && to->index != from) {
            Tile* a = tiles_[from];
            // the sources (and their live connections) change places
            std::swap(a->address, to->address);
            std::swap(a->cleared, to->cleared);
            std::swap(a->rx, to->rx);
            std::swap(a->info, to->info);
            std::swap(a->full, to->full);
            std::swap(a->pinInfo, to->pinInfo);
            std::swap(a->quality, to->quality);
            for (Tile* t : tiles_) t->selected = t == to;
            syncReceivers();                // and the selected source is heard
            scheduleSave();
        }
        pushScene();
    }
    void toggleSolo(int index) {
        solo_ = solo_ == index ? -1 : index;
        applyLayout();
    }
    // The sources of the network as menu entries (ids kSourceId + n), the tile's own ticked.
    static constexpr int kSourceId = 1000, kRemoveId = 999;
    std::vector<ui::MenuEntry> sourceEntries(const Tile* t) {
        std::vector<std::string> list = discovery_->sources();
        SortNaturally(list);
        if (!t->address.empty() && std::find(list.begin(), list.end(), t->address) == list.end())
            list.insert(list.begin(), t->address);      // the current source, even if it is not announced now
        menuAddresses_ = list;
        std::vector<ui::MenuEntry> entries;
        for (size_t i = 0; i < list.size(); i++) {
            std::wstring n, h;
            SplitAddress(list[i], n, h);
            ui::MenuEntry e{ h.empty() ? n : n + L"  —  " + h, list[i] == t->address };
            e.id = kSourceId + (int)i;
            entries.push_back(std::move(e));
        }
        if (list.empty()) entries.push_back({ L"Aucune source OMT sur le réseau", false, false });
        return entries;
    }
    // What a source entry of a menu does to the tile.
    void sourceChosen(int index, int id) {
        Tile* tile = tiles_[index];
        if (id == kRemoveId) { assign(tile, ""); tile->cleared = true; }
        else if (id >= kSourceId && id - kSourceId < (int)menuAddresses_.size()) { assign(tile, menuAddresses_[id - kSourceId]); tile->cleared = false; }
        else return;
        scheduleSave();
    }
    // The list of sources, at (x, y): the right click on an empty tile. Neither this nor the menu
    // of a tile selects it: changing something on a tile must not change what is shown and heard.
    void chooseSource(int index, float x, float y) {
        Tile* t = tiles_[index];
        std::vector<ui::MenuEntry> entries = sourceEntries(t);
        if (!t->address.empty()) {
            entries.push_back({ L"", false, true, true });
            ui::MenuEntry remove{ L"Retirer la source" };
            remove.id = kRemoveId;
            entries.push_back(remove);
        }
        ui::ShowMenuAt(this, x, y, entries, [this, index](int id) { sourceChosen(index, id); });
    }
    bool inSolo() const { return solo_ >= 0; }

    // Right click on a tile: what can be done with its source.
    void tileMenu(int index, float x, float y) {
        Tile* t = tiles_[index];
        if (t->address.empty()) { chooseSource(index, x, y); return; }
        std::vector<ui::MenuEntry> m;
        m.push_back({ t->solo ? L"Revenir à la mosaïque" : L"Afficher seule" });
        m.push_back({ L"", false, true, true });
        m.push_back({ L"Qualité : automatique", t->quality == 0 });
        m.push_back({ L"Qualité : aperçu", t->quality == 1 });
        m.push_back({ L"Qualité : pleine", t->quality == 2 });
        m.push_back({ L"Afficher les infos", t->pinInfo });
        m.push_back({ L"", false, true, true });
        ui::MenuEntry change{ L"Changer de source" };
        change.children = sourceEntries(t);
        m.push_back(std::move(change));
        m.push_back({ L"Retirer la source" });
        ui::ShowMenuAt(this, x, y, m, [this, index](int i) {
            Tile* tile = tiles_[index];
            switch (i) {
            case 0: toggleSolo(index); break;
            case 2: case 3: case 4: tile->quality = i - 2; refreshQuality(); scheduleSave(); break;
            case 5: tile->pinInfo = !tile->pinInfo; pushScene(); scheduleSave(); break;
            case 8: assign(tile, ""); tile->cleared = true; scheduleSave(); break;
            default: sourceChosen(index, i); break;      // an entry of the "Changer de source" submenu
            }
        });
    }

    // The sound heard is the selected source's, unless the sound is cut (the button in the bar,
    // or M): one switch for the whole window, and the selection says what to listen to.
    void hear() {
        Tile* want = nullptr;
        if (!mute_->on) for (Tile* t : tiles_) if (t->selected && t->rx) { want = t; break; }
        for (Tile* t : tiles_) t->listening = t == want;
        Receiver* rx = want ? want->rx.get() : nullptr;
        if (rx == heard_) return;
        for (Tile* t : tiles_) if (t->rx && t->rx.get() == heard_) t->rx->setMonitor(nullptr);
        monitor_->clear();
        if (want) want->rx->setMonitor(monitor_);
        heard_ = rx;
    }

    // Tells the renderer what to draw: the tiles on screen, where, and how they look.
    void pushScene() {
        if (!renderer_) return;
        Scene scene;
        scene.scale = scale();
        scene.square = fullScreen();
        scene.paused = paused_;
        scene.background = ToD2D(fullScreen() ? ui::Rgb(0, 0, 0) : ui::T.window);
        scene.accent = ToD2D(ui::T.accent); scene.green = ToD2D(ui::T.green);
        scene.yellow = ToD2D(ui::T.yellow); scene.red = ToD2D(ui::T.red);
        const float s = scale();
        const float ox = area_.x - framePad(), oy = area_.y - framePad();      // where the render window starts
        for (Tile* t : tiles_) {
            if (!t->visible) continue;
            TileView v;
            v.rect = { (LONG)std::lround((t->r.x - ox) * s), (LONG)std::lround((t->r.y - oy) * s),
                       (LONG)std::lround((t->r.right() - ox) * s), (LONG)std::lround((t->r.bottom() - oy) * s) };
            v.rx = t->rx;
            if (!t->address.empty()) SplitAddress(t->address, v.name, v.host);
            // a source alone over the whole screen needs no frame to say it is the one heard
            v.selected = t->selected && !(fullScreen() && solo_ >= 0);
            v.dropTarget = t->dropTarget; v.hovered = t->hovered;
            v.listening = t->listening; v.pinInfo = t->pinInfo;
            v.focusRing = t->focused && focusRingShown();
            scene.tiles.push_back(std::move(v));
        }
        shown_ = signature();
        renderer_->setScene(std::move(scene));
        pushOutput();
    }

    // ---- the output on another screen

    Tile* selectedTile() const {
        for (Tile* t : tiles_) if (t->selected) return t;
        return nullptr;
    }
    // The selected source, alone and without anything over it.
    void pushOutput() {
        if (!output_) return;
        Scene scene;
        scene.scale = output_->scale();
        scene.square = true;
        scene.output = true;
        scene.background = D2D1::ColorF(0, 0, 0, 1);
        scene.accent = ToD2D(ui::T.accent); scene.green = ToD2D(ui::T.green);
        scene.yellow = ToD2D(ui::T.yellow); scene.red = ToD2D(ui::T.red);
        TileView v;
        if (Tile* t = selectedTile(); t && t->rx) {
            v.rx = t->rx;
            SplitAddress(t->address, v.name, v.host);
        }
        scene.tiles.push_back(std::move(v));
        output_->show(std::move(scene));
    }
    void openOutput(const std::wstring& device) {
        for (const Screen& s : EnumerateScreens()) {
            if (s.device != device) continue;
            output_.reset();
            output_ = std::make_unique<OutputWindow>(s);
            output_->closeAsked = [this] { PostMessageW(hwnd(), kMsgCloseOutput, 0, 0); };   // not from inside its own window procedure
            output_->keyPressed = [this](WPARAM vk) { onKey(vk, false, false); };
            wakers_->set({ renderer_->waker(), output_->waker() });
            refreshQuality();
            pushOutput();
            scheduleSave();
            return;
        }
    }
    void closeOutput() {
        if (!output_) return;
        wakers_->set({ renderer_->waker() });
        output_.reset();
        refreshQuality();
        scheduleSave();
    }
    // The "Plein écran" button: the Multiviewer itself over its whole screen (the same tiles and
    // selection, without the bar), or the selected source alone over a screen.
    void fullMenu() {
        const HMONITOR mine = MonitorFromWindow(hwnd(), MONITOR_DEFAULTTONEAREST);
        const std::vector<Screen> screens = EnumerateScreens();
        constexpr int kMosaic = 1, kClose = 2, kScreen = 100;
        std::vector<ui::MenuEntry> m;
        ui::MenuEntry mosaic{ L"Multiviewer en plein écran (F11)" };
        mosaic.id = kMosaic;
        m.push_back(mosaic);
        ui::MenuEntry on{ L"Source sélectionnée en plein écran sur" };
        for (size_t i = 0; i < screens.size(); i++) {
            std::wstring tags;
            if (screens[i].primary) tags = L"principal";
            if (screens[i].monitor == mine) tags += (tags.empty() ? L"" : L", ") + std::wstring(L"celui du Multiviewer");
            ui::MenuEntry e{ screens[i].name + (tags.empty() ? L"" : L"  (" + tags + L")"),
                             output_ && output_->device() == screens[i].device };
            e.id = kScreen + (int)i;
            on.children.push_back(std::move(e));
        }
        m.push_back(std::move(on));
        m.push_back({ L"", false, true, true });
        ui::MenuEntry close{ L"Fermer la source en plein écran", false, output_ != nullptr };
        close.id = kClose;
        m.push_back(close);
        ui::ShowMenuAt(this, full_->r.x, full_->r.bottom() + 4, m, [this, screens](int id) {
            if (id == kMosaic) toggleFullScreen();
            else if (id == kClose) closeOutput();
            else if (id >= kScreen && id - kScreen < (int)screens.size()) {
                const std::wstring& device = screens[id - kScreen].device;
                if (output_ && output_->device() == device) closeOutput();     // ticked: unticking closes it
                else openOutput(device);
            }
        });
    }

protected:
    void onResize() override { paused_ = false; placeBar(); applyLayout(); }
    bool onMinimize() override {
        // nothing to show: no drawing, and nobody needs full quality meanwhile
        paused_ = true;
        refreshQuality();
        pushScene();
        return false;
    }
    // hover and keyboard focus are tracked by the kit: pass them on when they change
    void onVisualChange() override { if (renderer_ && signature() != shown_) pushScene(); }

    bool onCommand(UINT msg, WPARAM wp, LPARAM) override {
        if (msg == kMsgSources) { autoFill(); return true; }
        if (msg == kMsgCloseOutput) { closeOutput(); return true; }
        if (msg == kMsgUpdate) {
            if ((UpdateResult)wp == UpdateResult::Available && updater_.info().version != Updater::Skipped()) updatePending_ = true;
            return true;
        }
        return false;
    }

    bool onKey(WPARAM vk, bool, bool) override {
        if (vk == VK_F11) { toggleFullScreen(); return true; }
        // 1 to 9: selects that tile (and so what the output shows and what is heard)
        const int digit = vk >= '1' && vk <= '9' ? (int)(vk - '1') : vk >= VK_NUMPAD1 && vk <= VK_NUMPAD9 ? (int)(vk - VK_NUMPAD1) : -1;
        if (digit >= 0 && !(GetKeyState(VK_CONTROL) & 0x8000) && !(GetKeyState(VK_MENU) & 0x8000)) {
            if (digit < (int)layout().cells.size()) {
                if (solo_ >= 0 && solo_ != digit) { solo_ = digit; applyLayout(); }
                select(digit);
            }
            return true;
        }
        if (vk == 'M') { mute_->activate(); return true; }     // cuts the sound, or brings it back
        // Escape closes, one at a time: a source alone, the Multiviewer in full screen, the
        // selected source in full screen (which opens without taking the focus: its own Escape
        // works only once it is clicked).
        if (vk == VK_ESCAPE) {
            if (solo_ >= 0) { solo_ = -1; applyLayout(); return true; }
            if (fullScreen()) { toggleFullScreen(); return true; }
            if (output_) { closeOutput(); return true; }
        }
        return false;
    }

    void onTimer(UINT_PTR id) override {
        if (id == kSaveTimer) { KillTimer(hwnd(), kSaveTimer); save(); }
        else if (id == kInfoTimer) {
            // state for screen readers, and the stream sizes "Auto" decides on
            bool sized = false;
            for (Tile* t : tiles_) {
                if (!t->rx) continue;
                const ReceiverInfo i = t->rx->info();
                if (i.sourceWidth != t->info.sourceWidth) sized = true;
                t->info = i;
            }
            if (sized) refreshQuality();
            // a newer version: said when it disturbs nothing (not over a wall in full screen)
            if (updatePending_ && !fullScreen() && !paused_ && ui::ModalDepth() == 0 && !ui::MenuOpen()) {
                updatePending_ = false;
                if (OfferUpdate(this, updater_.info(), L"FluxOMTMultiviewer.exe")) close();
            }
        } else if (id == kCursorTimer) {
            // full screen: the pointer disappears after a few still seconds
            POINT p;
            GetCursorPos(&p);
            if (p.x != lastCursor_.x || p.y != lastCursor_.y) { lastCursor_ = p; stillTicks_ = 0; showCursor(true); }
            else if (fullScreen() && ++stillTicks_ >= 6 && GetForegroundWindow() == hwnd()) showCursor(false);
        }
    }

    void onClosing() override {
        save();
        showCursor(true);
        shutDown();
    }

private:
    // Stops the renderer and lets go of the receivers (closed in the background). Twice is fine.
    // A receiver shared by several tiles is retired once.
    void shutDown() {
        output_.reset();
        discovery_.reset();
        renderer_.reset();
        std::vector<std::shared_ptr<Receiver>> receivers;
        for (Tile* t : tiles_) {
            if (t->rx && std::find(receivers.begin(), receivers.end(), t->rx) == receivers.end()) receivers.push_back(t->rx);
            t->rx.reset();
        }
        for (auto& rx : receivers) {
            rx->setMonitor(nullptr);
            Receiver::Retire(std::move(rx));
        }
    }

    // hover / focus state of the tiles, to tell when the renderer must be told
    uint64_t signature() const {
        uint64_t sig = focusRingShown() ? 1 : 0;
        for (const Tile* t : tiles_) sig = sig * 4 + (t->hovered ? 1 : 0) + (t->focused ? 2 : 0);
        return sig;
    }

    Tile* tileAt(float x, float y) {
        for (Tile* t : tiles_) if (t->visible && t->r.contains(x, y)) return t;
        return nullptr;
    }

    void showCursor(bool show) {
        if (show == !cursorHidden_) return;
        ShowCursor(show ? TRUE : FALSE);
        cursorHidden_ = !show;
    }

    void toggleFullScreen() {
        setFullScreen(!fullScreen());
        full_->visible = !fullScreen();
        layout_->visible = !fullScreen();
        quality_->visible = !fullScreen();
        volume_->visible = !fullScreen();
        mute_->visible = !fullScreen();
        if (fullScreen()) setTimer(kCursorTimer, 500);
        else { KillTimer(hwnd(), kCursorTimer); showCursor(true); }
        onResize();
    }

    // The controls of the title bar, from the right. When the window narrows, they make room in
    // this order: the title goes, the quality says it in one word, the volume slider goes (the
    // mute button and M remain). Nothing ever runs over the window buttons.
    void placeBar() {
        if (placing_) return;               // fit() below may call back here
        placing_ = true;
        constexpr float kLights = 86.0f;    // the three window buttons and a gap
        auto lay = [&](bool shortQuality, bool withVolume) {
            static const wchar_t* const kLong[] = { L"Aperçu (léger)", L"Auto (selon la taille)", L"Pleine qualité" };
            static const wchar_t* const kShort[] = { L"Aperçu", L"Auto", L"Pleine" };
            for (int i = 0; i < 3; i++) quality_->items[i] = shortQuality ? kShort[i] : kLong[i];
            const float bw = std::max(full_->naturalWidth(), 96.0f);
            full_->r = { width() - 12 - bw, 8, bw, 24 };
            layout_->right = full_->r.x - 10;
            layout_->r.y = 8;
            layout_->fit();
            quality_->right = layout_->r.x - 6;
            quality_->r.y = 8;
            quality_->fit();
            float left = quality_->r.x;
            if (withVolume) {
                volume_->r = { left - 14 - 84, 9, 84, 22 };
                left = volume_->r.x - 6;
            } else {
                left -= 14;
            }
            mute_->r = { left - 28, 8, 28, 24 };
            return mute_->r.x;
        };
        bool withVolume = true;
        float left = lay(false, true);
        if (left < kLights) left = lay(true, true);
        if (left < kLights) { left = lay(true, false); withVolume = false; }
        volume_->visible = withVolume && !fullScreen();
        // the title is centred on the window: shown only when it clears the controls
        const float titleW = ui::TextWidth(L"Multiviewer", Font{ 13.0f, Weight::Semibold });
        showTitle = left >= width() / 2 + titleW / 2 + 12;
        placing_ = false;
        repaint();
    }

    // room around the mosaic for the frames drawn outside the tiles (none in full screen)
    float framePad() const { return fullScreen() ? 0.0f : 5.0f; }

    const Layout& layout() const { return kLayouts[std::clamp(layout_->current, 0, (int)kLayouts.size() - 1)]; }

    // Lays the tiles out for the chosen layout (or one tile alone) and moves the render window.
    void applyLayout() {
        const Layout& l = layout();
        const bool fs = fullScreen();
        const float top = fs ? 0.0f : kBar, margin = fs ? 0.0f : 10.0f, gap = fs ? 2.0f : 8.0f;
        area_ = { margin, top, std::max(1.0f, width() - 2 * margin), std::max(1.0f, height() - top - margin) };
        if (solo_ >= (int)l.cells.size()) solo_ = -1;
        for (int i = 0; i < kMaxTiles; i++) {
            Tile* t = tiles_[i];
            t->solo = i == solo_;
            if (solo_ >= 0) {
                t->visible = i == solo_;
                if (t->visible) t->r = area_;
                continue;
            }
            t->visible = i < (int)l.cells.size();
            if (!t->visible) continue;
            const Cell& c = l.cells[i];
            const float cw = (area_.w - gap * (l.cols - 1)) / l.cols, ch = (area_.h - gap * (l.rows - 1)) / l.rows;
            t->r = { area_.x + c.x * (cw + gap), area_.y + c.y * (ch + gap), cw * c.w + gap * (c.w - 1), ch * c.h + gap * (c.h - 1) };
        }
        if (focused() && !focused()->visible) setFocus(nullptr);
        // the render window reaches a little past the tiles: the selection frame is drawn around them
        const float s = scale(), pad = framePad();
        SetWindowPos(canvas_, nullptr, (int)std::lround((area_.x - pad) * s), (int)std::lround((area_.y - pad) * s),
                     std::max(1, (int)std::lround((area_.w + 2 * pad) * s)), std::max(1, (int)std::lround((area_.h + 2 * pad) * s)),
                     SWP_NOZORDER | SWP_NOACTIVATE);
        if (renderer_) renderer_->resized();
        syncReceivers();
        repaint();
    }

    // Every tile of the layout that has a source has a receiver - also while one tile is shown
    // alone, so that coming back to the mosaic is instant. The tiles outside the layout have none.
    // One receiver per source: tiles showing the same source share it (one connection, one copy
    // sent by the source, in full quality when one of them needs it).
    void syncReceivers() {
        if (!renderer_) return;
        const int inLayout = (int)layout().cells.size();
        std::vector<std::shared_ptr<Receiver>> before;
        for (Tile* t : tiles_)
            if (t->rx && std::find(before.begin(), before.end(), t->rx) == before.end()) before.push_back(t->rx);
        std::map<std::string, std::shared_ptr<Receiver>> bySource;
        for (Tile* t : tiles_) {
            const bool want = t->index < inLayout && !t->address.empty();
            std::shared_ptr<Receiver> rx;
            if (want) {
                auto it = bySource.find(t->address);
                if (it != bySource.end()) rx = it->second;
                else {
                    // kept from before (this tile's, or another tile's for the same source)
                    for (const auto& b : before) if (b->address() == t->address) { rx = b; break; }
                    if (!rx) {
                        const bool full = t->solo || t->quality == 2 || (t->quality == 0 && quality_->current == kQualityFull);
                        rx = std::make_shared<Receiver>(t->address, !full, [hub = wakers_] { hub->wake(); });
                    }
                    bySource[t->address] = rx;
                }
            }
            if (rx != t->rx) {
                if (!rx || !t->rx || rx->address() != t->rx->address()) { t->info = {}; t->full = false; }
                t->rx = rx;
            }
        }
        // the receivers no tile shows any more stop, each once
        for (auto& b : before) {
            bool used = false;
            for (const auto& s : bySource) if (s.second == b) { used = true; break; }
            if (used) continue;
            if (b.get() == heard_) { monitor_->clear(); heard_ = nullptr; }
            b->setMonitor(nullptr);
            Receiver::Retire(std::move(b));
        }
        hear();
        refreshQuality();
        pushScene();
    }

    // Who receives the full stream: the tile shown alone; every tile on screen in "Pleine
    // qualité"; in "Auto", the few largest tiles that would stretch the 1/8 preview too far.
    static constexpr int kQualityPreview = 0, kQualityAuto = 1, kQualityFull = 2;
    void refreshQuality() {
        std::vector<Tile*> wide;
        for (Tile* t : tiles_) {
            if (!t->rx) continue;
            bool full = false;
            const int mode = t->quality == 1 ? kQualityPreview : t->quality == 2 ? kQualityFull : quality_->current;
            if (output_ && t->selected) full = true;      // shown over a whole screen
            else if (paused_ || !t->visible) full = false;
            else if (t->solo || mode == kQualityFull) full = true;
            else if (mode == kQualityAuto && t->info.sourceWidth > 0) {
                // stays in full quality until the preview would be good enough again (no flip-flop)
                const float previewW = t->info.sourceWidth / 8.0f;
                if (t->r.w * scale() > previewW * (t->full ? 2.0f : 2.5f)) { wide.push_back(t); continue; }
            }
            setFull(t, full);
        }
        std::stable_sort(wide.begin(), wide.end(), [](const Tile* a, const Tile* b) { return a->r.w * a->r.h > b->r.w * b->r.h; });
        for (size_t i = 0; i < wide.size(); i++) setFull(wide[i], (int)i < kMaxAutoFull);
        // a receiver shared by several tiles takes the full stream when one of them needs it
        for (Tile* t : tiles_) {
            if (!t->rx) continue;
            bool full = false;
            for (const Tile* o : tiles_) if (o->rx == t->rx && o->full) { full = true; break; }
            t->rx->setPreview(!full);
        }
    }
    void setFull(Tile* t, bool full) { t->full = full; }

    void assign(Tile* t, const std::string& address) {
        if (t->address == address) return;
        t->address = address;
        syncReceivers();
    }

    // New sources go to the first free tiles of the layout (not to tiles emptied on purpose).
    void autoFill() {
        std::vector<std::string> list = discovery_ ? discovery_->sources() : std::vector<std::string>();
        SortNaturally(list);
        const int inLayout = (int)layout().cells.size();
        bool changed = false;
        for (const std::string& a : list) {
            bool shown = false;
            for (Tile* t : tiles_) if (t->address == a) { shown = true; break; }
            if (shown) continue;
            for (int i = 0; i < inLayout; i++) {
                Tile* t = tiles_[i];
                if (t->address.empty() && !t->cleared) { t->address = a; changed = true; break; }
            }
        }
        if (changed) { syncReceivers(); scheduleSave(); }
    }

    void scheduleSave() { setTimer(kSaveTimer, 800); }

    void load() {
        layout_->select(std::clamp(IniInt(L"layout", 2), 0, (int)kLayouts.size() - 1));
        // light by default: a Multiviewer costs the senders next to nothing until asked otherwise
        quality_->select(std::clamp(IniInt(L"quality", kQualityPreview), 0, kQualityFull));
        volume_->set(std::clamp(IniInt(L"volume", 80), 0, 100));
        mute_->on = IniInt(L"muted", 0) != 0;
        applyVolume();
        for (int i = 0; i < kMaxTiles; i++) {
            const std::wstring n = std::to_wstring(i + 1);
            tiles_[i]->address = Utf8(IniGet(L"tile" + n));
            tiles_[i]->cleared = IniInt(L"cleared" + n, 0) != 0;
            tiles_[i]->quality = std::clamp(IniInt(L"quality" + n, 0), 0, 2);
            tiles_[i]->pinInfo = IniInt(L"info" + n, 0) != 0;
        }
        const int selected = IniInt(L"selected", -1);
        if (selected >= 0 && selected < kMaxTiles) tiles_[selected]->selected = true;
    }
    // a slider is heard as even steps when the gain follows its square
    void applyVolume() {
        const float v = volume_->value / 100.0f;
        monitor_->setVolume(mute_->on ? 0.0f : v * v);
    }
    void save() {
        std::vector<std::pair<std::wstring, std::wstring>> v;
        v.emplace_back(L"layout", std::to_wstring(layout_->current));
        v.emplace_back(L"quality", std::to_wstring(quality_->current));
        v.emplace_back(L"volume", std::to_wstring(volume_->value));
        v.emplace_back(L"muted", mute_->on ? L"1" : L"0");
        const Tile* selected = selectedTile();
        v.emplace_back(L"selected", std::to_wstring(selected ? selected->index : -1));
        v.emplace_back(L"output", output_ ? output_->device() : std::wstring());
        for (int i = 0; i < kMaxTiles; i++) {
            const std::wstring n = std::to_wstring(i + 1);
            v.emplace_back(L"tile" + n, Wide(tiles_[i]->address));
            v.emplace_back(L"cleared" + n, tiles_[i]->cleared ? L"1" : L"0");
            v.emplace_back(L"quality" + n, std::to_wstring(tiles_[i]->quality));
            v.emplace_back(L"info" + n, tiles_[i]->pinInfo ? L"1" : L"0");
        }
        RECT n{};
        bool maximised = false;
        if (normalPlacement(n, maximised)) {
            v.emplace_back(L"x", std::to_wstring(n.left)); v.emplace_back(L"y", std::to_wstring(n.top));
            v.emplace_back(L"w", std::to_wstring(n.right - n.left)); v.emplace_back(L"h", std::to_wstring(n.bottom - n.top));
            v.emplace_back(L"maximized", maximised ? L"1" : L"0");
        }
        IniWrite(v);
    }

    Tile* tiles_[kMaxTiles] = {};
    ui::PopUp* layout_ = nullptr;
    ui::PopUp* quality_ = nullptr;
    ui::Button* full_ = nullptr;
    ui::Slider* volume_ = nullptr;
    ui::MuteButton* mute_ = nullptr;
    std::shared_ptr<AudioMonitor> monitor_ = std::make_shared<AudioMonitor>();
    HWND canvas_ = nullptr;
    std::unique_ptr<Renderer> renderer_;
    Receiver* heard_ = nullptr;                     // the receiver feeding the speakers (for comparison only)
    std::unique_ptr<OutputWindow> output_;          // the selected source over another screen
    std::shared_ptr<WakeHub> wakers_ = std::make_shared<WakeHub>();
    std::unique_ptr<Discovery> discovery_;
    std::vector<std::string> menuAddresses_;
    Rect area_{ 0, 0, 1, 1 };      // where the mosaic is, in the window (DIPs)
    uint64_t shown_ = 0;
    int solo_ = -1;
    bool paused_ = false;
    bool placing_ = false;
    Updater updater_;
    bool updatePending_ = false;
    POINT lastCursor_{};
    int stillTicks_ = 0;
    bool cursorHidden_ = false;
};

// ------------------------------------------------------------------ tile input

void Tile::press(float x, float y) {
    pressX = x; pressY = y;
    dragging = false;
    skipRelease = false;
    if (!address.empty()) owner->select(index);      // an empty tile has nothing to show or to hear
}
void Tile::drag(float x, float y) {
    if (!dragging && (std::fabs(x - pressX) > 6 || std::fabs(y - pressY) > 6) && !address.empty() && !owner->inSolo()) dragging = true;
    if (dragging) owner->dragOver(index, x, y);
}
void Tile::release(float x, float y, bool) {
    if (dragging) { dragging = false; owner->dropOn(index, x, y); return; }
    // the tile was just laid out again by the double-click: this release is not a click on it
    if (skipRelease) { skipRelease = false; return; }
    // a click only selects: the source is chosen with a right click (or the keyboard)
}
void Tile::doubleClick(float, float) {
    skipRelease = true;
    if (!address.empty() || solo) owner->toggleSolo(index);
}
void Tile::contextMenu(float x, float y) { owner->tileMenu(index, x, y); }
void Tile::activate() { if (!address.empty() || solo) owner->toggleSolo(index); else owner->chooseSource(index, r.x + 24, r.y + 24); }
bool Tile::key(WPARAM vk, bool, bool) {
    if (vk == VK_APPS) { owner->tileMenu(index, r.x + 24, r.y + 24); return true; }
    if (vk == VK_DOWN) { owner->chooseSource(index, r.x + 24, r.y + 24); return true; }
    return false;
}

// ------------------------------------------------------------------ start-up

std::wstring AppDir() {
    std::wstring path(1024, L'\0');
    const DWORD n = GetModuleFileNameW(nullptr, path.data(), (DWORD)path.size());
    path.resize(n);
    return path.substr(0, path.find_last_of(L"\\/"));
}

// A game in the foreground must not starve the Multiviewer, still on screen beside it:
// - our draws (0.5 ms of graphics card a frame) waited their turn behind a game's frames, 60 ms
//   and more, down to 14 frames a second; the "high" class did not change it, the real-time
//   one did (85 frames a second, 0.5 ms again). Windows grants real time to programs run as
//   administrator only (OBS does the same); otherwise high, then above normal. Tiny work: the
//   game hardly loses anything;
// - Windows 11 slows programs that are not in front (slower cores, coarser timers): opted out.
void TuneProcess() {
    using Fn = LONG (WINAPI*)(HANDLE, int);
    // not on Intel's graphics, as OBS does: raising it there is known to do more harm than good
    ComPtr<IDXGIFactory1> factory;
    ComPtr<IDXGIAdapter1> adapter;
    DXGI_ADAPTER_DESC1 desc{};
    const bool intel = SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) && SUCCEEDED(factory->EnumAdapters1(0, &adapter)) &&
                       SUCCEEDED(adapter->GetDesc1(&desc)) && desc.VendorId == 0x8086;
    if (HMODULE gdi = intel ? nullptr : LoadLibraryExW(L"gdi32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32))
        if (auto fn = reinterpret_cast<Fn>(GetProcAddress(gdi, "D3DKMTSetProcessSchedulingPriorityClass")))
            if (fn(GetCurrentProcess(), 5 /* REALTIME: administrators only */) != 0 &&
                fn(GetCurrentProcess(), 4 /* HIGH */) != 0) fn(GetCurrentProcess(), 3 /* ABOVE_NORMAL */);
    PROCESS_POWER_THROTTLING_STATE throttle{};
    throttle.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    throttle.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | 0x4 /* PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION */;
    throttle.StateMask = 0;
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &throttle, sizeof(throttle));
}

// The OMT libraries are loaded by full path from the application's folder, never searched for.
bool LoadOmtLibraries() {
    const std::wstring dir = AppDir();
    if (!LoadLibraryExW((dir + L"\\libvmx.dll").c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32)) return false;
    return LoadLibraryExW((dir + L"\\libomt.dll").c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32) != nullptr;
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int show) {
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    HANDLE single = CreateMutexW(nullptr, TRUE, L"FluxOMT.Multiviewer.SingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (HWND other = FindWindowW(L"FluxOMTMultiviewer", nullptr)) {
            ShowWindow(other, IsIconic(other) ? SW_RESTORE : SW_SHOW);
            SetForegroundWindow(other);
            return 0;
        }
        // no window: the other instance is finishing (closing its connections): take over after it
        const DWORD waited = WaitForSingleObject(single, 8000);
        if (waited != WAIT_OBJECT_0 && waited != WAIT_ABANDONED) return 0;
    }
    TuneProcess();
    if (!LoadOmtLibraries()) {
        MessageBoxW(nullptr, L"libomt.dll et libvmx.dll doivent se trouver à côté de FluxOMT Multiviewer.", L"FluxOMT Multiviewer", MB_ICONERROR);
        return 1;
    }
    // The network card chosen in FluxOMT's Options: discovery and connections go through it only.
    // Read before anything of OMT starts (discovery begins with the window).
    {
        std::wstring settings = IniPath();
        settings = settings.substr(0, settings.find_last_of(L"\\") + 1) + L"settings.ini";
        wchar_t nic[128] = {};
        GetPrivateProfileStringW(L"network", L"interface", L"", nic, ARRAYSIZE(nic), settings.c_str());
        omt_settings_set_string("NetworkInterface", Utf8(nic).c_str());
    }
    if (!ui::Init(L"FluxOMTMultiviewer")) {
        MessageBoxW(nullptr, L"Direct2D est indisponible sur ce système.", L"FluxOMT Multiviewer", MB_ICONERROR);
        return 1;
    }
    int code = 0;
    {
        MultiView window;
        window.restorePlacement(show);
        code = ui::Run();
    }
    Receiver::WaitRetired();        // every connection closed before the library goes
    omt_shutdown();
    if (single) { ReleaseMutex(single); CloseHandle(single); }
    CoUninitialize();
    return code;
}
