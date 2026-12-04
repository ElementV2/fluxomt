// FluxOMT Multiviewer - shows several OMT sources of the network in one window, laid out in a grid.
//
// Every tile receives its source in preview mode (the 1/8 layer of each VMX frame: about ten times
// less data than the full stream, decoded at a fraction of the cost). A double-click shows one
// source alone, in full quality, without reconnecting.
//
// The interface uses the same kit as FluxOMT (ui.h: Direct2D, DirectWrite, Win32).
#include "common.h"
#include "receiver.h"
#include "ui.h"
#include "version.h"
#include "libomt.h"

#include <objbase.h>
#include <shlobj.h>
#include <algorithm>
#include <cmath>
#include <memory>

namespace {

using ui::Color;
using ui::Font;
using ui::Rect;
using ui::Weight;

constexpr UINT kMsgFrame = WM_APP + 10;      // a receiver has something new
constexpr UINT kMsgSources = WM_APP + 11;    // the list of sources changed
constexpr UINT_PTR kSaveTimer = 1, kCursorTimer = 2;
constexpr int kMaxTiles = 16;
constexpr float kStrip = 28.0f;              // name bar at the bottom of a tile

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
std::wstring Fr(double v, int decimals) {
    wchar_t buf[32];
    swprintf_s(buf, L"%.*f", decimals, v);
    for (wchar_t* p = buf; *p; p++) if (*p == L'.') *p = L',';
    return buf;
}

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
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            const wchar_t bom = 0xFEFF;
            DWORD put = 0;
            WriteFile(f, &bom, sizeof(bom), &put, nullptr);
            CloseHandle(f);
        }
    }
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
void IniSet(const std::wstring& key, const std::wstring& value) {
    // quoted: the reader strips one pair of quotes, so spaces at the ends survive
    WritePrivateProfileStringW(L"multiviewer", key.c_str(), (L"\"" + value + L"\"").c_str(), IniPath().c_str());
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

class MultiView;

// ------------------------------------------------------------------ tile

struct Tile : ui::Control {
    MultiView* owner = nullptr;
    int index = 0;
    std::string address;            // empty: no source
    bool cleared = false;           // emptied on purpose: not refilled automatically
    std::unique_ptr<Receiver> rx;
    ReceivedPicture pic;
    bool picNew = false;
    ReceiverInfo info;
    bool selected = false, dropTarget = false, dragging = false, solo = false;
    float pressX = 0, pressY = 0;

    ComPtr<ID2D1Bitmap> bmp;
    ComPtr<ID2D1RenderTarget> bmpTarget;    // held so that a new target can never reuse its address
    int bmpW = 0, bmpH = 0;

    Rect strip() const { return { r.x, r.bottom() - kStrip, r.w, kStrip }; }
    std::wstring name() const {
        if (address.empty()) return L"";
        std::wstring n, h;
        SplitAddress(address, n, h);
        return n;
    }

    bool interactive() const override { return true; }
    bool focusable() const override { return true; }
    float focusRadius() const override { return 8.0f; }
    void paint(ui::Canvas& c) override;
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
        layout_->activated = [this](int) { applyLayout(); scheduleSave(); };
        layout_->resized = [this] { placeBar(); };
        quality_ = add(new ui::PopUp);
        quality_->accName = L"Qualité des vignettes";
        quality_->maxText = 220;
        quality_->add(L"Aperçu (léger)");
        quality_->add(L"Auto (selon la taille)");
        quality_->add(L"Pleine qualité");
        quality_->activated = [this](int) { syncReceivers(); scheduleSave(); };
        quality_->resized = [this] { placeBar(); };
        full_ = add(new ui::Button);
        full_->text = L"Plein écran";
        full_->accName = L"Plein écran (F11)";
        full_->clicked = [this] { toggleFullScreen(); };

        load();
        setResizable(480, 320);
        discovery_ = std::make_unique<Discovery>([this] { PostMessageW(hwnd(), kMsgSources, 0, 0); });
        canClose = [this] { save(); return true; };
    }
    ~MultiView() override {
        discovery_.reset();
        for (Tile* t : tiles_) t->rx.reset();
    }

    void restorePlacement(int show) {
        const int x = IniInt(L"x", INT_MIN), y = IniInt(L"y", INT_MIN), w = IniInt(L"w", 0), h = IniInt(L"h", 0);
        if (x != INT_MIN && w > 200 && h > 150) {
            WINDOWPLACEMENT wp{ sizeof(wp) };
            GetWindowPlacement(hwnd(), &wp);
            wp.rcNormalPosition = { x, y, x + w, y + h };
            wp.showCmd = IniInt(L"maximized", 0) ? SW_SHOWMAXIMIZED : show;
            SetWindowPlacement(hwnd(), &wp);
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
        for (Tile* t : tiles_) if (t->selected != (t->index == index)) { t->selected = t->index == index; t->repaint(); }
    }
    void dragOver(int from, float x, float y) {
        Tile* over = tileAt(x, y);
        for (Tile* t : tiles_) {
            const bool target = t == over && t->index != from;
            if (t->dropTarget != target) { t->dropTarget = target; t->repaint(); }
        }
    }
    void dropOn(int from, float x, float y) {
        for (Tile* t : tiles_) if (t->dropTarget) { t->dropTarget = false; t->repaint(); }
        Tile* to = tileAt(x, y);
        if (!to || to->index == from) return;
        Tile* a = tiles_[from];
        // the sources (and their live connections) change places
        std::swap(a->address, to->address);
        std::swap(a->cleared, to->cleared);
        std::swap(a->rx, to->rx);
        std::swap(a->pic, to->pic);
        std::swap(a->info, to->info);
        std::swap(a->bmp, to->bmp);
        std::swap(a->bmpTarget, to->bmpTarget);
        std::swap(a->bmpW, to->bmpW);
        std::swap(a->bmpH, to->bmpH);
        a->picNew = to->picNew = true;
        select(to->index);
        syncReceivers();
        repaint();
        scheduleSave();
    }
    void toggleSolo(int index) {
        solo_ = solo_ == index ? -1 : index;
        applyLayout();
    }
    void chooseSource(int index) {
        Tile* t = tiles_[index];
        select(index);
        std::vector<std::string> list = discovery_->sources();
        if (!t->address.empty() && std::find(list.begin(), list.end(), t->address) == list.end())
            list.insert(list.begin(), t->address);      // the current source, even if it is not announced now
        menuAddresses_ = list;
        std::vector<std::wstring> items = { L"Aucune source" };
        int current = 0;
        for (size_t i = 0; i < list.size(); i++) {
            std::wstring n, h;
            SplitAddress(list[i], n, h);
            items.push_back(h.empty() ? n : n + L"  —  " + h);
            if (list[i] == t->address) current = (int)i + 1;
        }
        if (list.empty()) items.push_back(L"(aucune source OMT trouvée sur le réseau)");
        const Rect anchor = t->strip();
        ui::ShowMenu(this, anchor, items, current, [this, index](int i) {
            Tile* tile = tiles_[index];
            if (i == 0) { assign(tile, ""); tile->cleared = true; }
            else if (i - 1 < (int)menuAddresses_.size()) { assign(tile, menuAddresses_[i - 1]); tile->cleared = false; }
            scheduleSave();
        }, nullptr);
    }
    bool inSolo() const { return solo_ >= 0; }

    // a receiver woke us up: coalesced into one message
    void wake() {
        if (!framePending_.exchange(true)) PostMessageW(hwnd(), kMsgFrame, 0, 0);
    }

protected:
    void onResize() override { placeBar(); applyLayout(); }

    bool onCommand(UINT msg, WPARAM, LPARAM) override {
        if (msg == kMsgFrame) {
            framePending_ = false;
            for (Tile* t : tiles_) {
                if (!t->rx || !t->visible) continue;
                bool dirty = false;
                if (t->rx->latest(t->pic)) { t->picNew = true; dirty = true; }
                const ReceiverInfo i = t->rx->info();
                const bool sizeKnown = i.sourceWidth != t->info.sourceWidth;
                if (i.state != t->info.state || i.peak[0] != t->info.peak[0] || i.peak[1] != t->info.peak[1] ||
                    (t->hovered && (i.fps != t->info.fps || i.mbps != t->info.mbps))) dirty = true;
                t->info = i;
                if (sizeKnown && quality_->current == kQualityAuto) t->rx->setPreview(!wantsFull(t));
                if (dirty) t->repaint();
            }
            return true;
        }
        if (msg == kMsgSources) {
            autoFill();
            return true;
        }
        return false;
    }

    bool onKey(WPARAM vk, bool, bool) override {
        if (vk == VK_F11) { toggleFullScreen(); return true; }
        if (vk == VK_ESCAPE) {
            if (solo_ >= 0) { solo_ = -1; applyLayout(); return true; }
            if (fullScreen()) { toggleFullScreen(); return true; }
        }
        return false;
    }

    void onTimer(UINT_PTR id) override {
        if (id == kSaveTimer) { KillTimer(hwnd(), kSaveTimer); save(); }
        else if (id == kCursorTimer) {
            // full screen: the pointer disappears after a few still seconds
            POINT p;
            GetCursorPos(&p);
            if (p.x != lastCursor_.x || p.y != lastCursor_.y) { lastCursor_ = p; stillTicks_ = 0; if (cursorHidden_) { ShowCursor(TRUE); cursorHidden_ = false; } }
            else if (fullScreen() && ++stillTicks_ >= 6 && !cursorHidden_ && GetForegroundWindow() == hwnd()) { ShowCursor(FALSE); cursorHidden_ = true; }
        }
    }

    void onClosing() override {
        save();
        if (cursorHidden_) ShowCursor(TRUE);
    }

private:
    Tile* tileAt(float x, float y) {
        for (Tile* t : tiles_) if (t->visible && t->r.contains(x, y)) return t;
        return nullptr;
    }

    void toggleFullScreen() {
        setFullScreen(!fullScreen());
        full_->visible = !fullScreen();
        layout_->visible = !fullScreen();
        quality_->visible = !fullScreen();
        if (fullScreen()) setTimer(kCursorTimer, 500);
        else { KillTimer(hwnd(), kCursorTimer); if (cursorHidden_) { ShowCursor(TRUE); cursorHidden_ = false; } }
        onResize();
    }

    void placeBar() {
        const float bw = std::max(full_->naturalWidth(), 96.0f);
        full_->r = { width() - 12 - bw, 8, bw, 24 };
        layout_->right = full_->r.x - 10;
        layout_->r.y = 8;
        layout_->fit();
        quality_->right = layout_->r.x - 6;
        quality_->r.y = 8;
        quality_->fit();
    }

    // Lays the tiles out for the chosen layout (or one tile alone), and starts/stops receivers.
    void applyLayout() {
        const Layout& l = kLayouts[std::clamp(layout_->current, 0, (int)kLayouts.size() - 1)];
        const bool fs = fullScreen();
        const float top = fs ? 0.0f : kBar, margin = fs ? 0.0f : 10.0f, gap = fs ? 2.0f : 6.0f;
        const Rect area = { margin, top, width() - 2 * margin, height() - top - margin };
        if (solo_ >= (int)l.cells.size()) solo_ = -1;
        for (int i = 0; i < kMaxTiles; i++) {
            Tile* t = tiles_[i];
            t->solo = i == solo_;
            if (solo_ >= 0) {
                t->visible = i == solo_;
                if (t->visible) t->r = area;
                continue;
            }
            t->visible = i < (int)l.cells.size();
            if (!t->visible) continue;
            const Cell& c = l.cells[i];
            const float cw = (area.w - gap * (l.cols - 1)) / l.cols, ch = (area.h - gap * (l.rows - 1)) / l.rows;
            t->r = { area.x + c.x * (cw + gap), area.y + c.y * (ch + gap), cw * c.w + gap * (c.w - 1), ch * c.h + gap * (c.h - 1) };
        }
        if (focused() && !focused()->visible) setFocus(nullptr);
        syncReceivers();
        repaint();
    }

    // Full quality for the tile shown alone, for every tile when asked, and in "Auto" for a tile
    // that would stretch the 1/8 preview more than 2.5 times.
    static constexpr int kQualityPreview = 0, kQualityAuto = 1, kQualityFull = 2;
    bool wantsFull(const Tile* t) const {
        if (t->solo || quality_->current == kQualityFull) return true;
        if (quality_->current != kQualityAuto || t->info.sourceWidth <= 0) return false;   // preview until the size is known
        const float previewW = t->info.sourceWidth / 8.0f;
        return t->r.w * scale() > previewW * 2.5f;
    }

    // A tile on screen with a source has a receiver; the others do not (no bandwidth spent).
    // Only the tile shown alone receives the full stream.
    void syncReceivers() {
        for (Tile* t : tiles_) {
            const bool want = t->visible && !t->address.empty();
            if (!want) { if (t->rx) { t->rx.reset(); t->info = {}; } continue; }
            if (t->rx && t->rx->address() != t->address) t->rx.reset();
            if (!t->rx) {
                t->rx = std::make_unique<Receiver>(t->address, !wantsFull(t), [this] { wake(); });
                t->info = {};
                t->pic = {};
                t->bmp.Reset();
                t->bmpTarget.Reset();
            } else {
                t->rx->setPreview(!wantsFull(t));
            }
        }
    }

    void assign(Tile* t, const std::string& address) {
        if (t->address == address) return;
        t->address = address;
        t->rx.reset();
        t->pic = {};
        t->info = {};
        t->bmp.Reset();
        t->bmpTarget.Reset();
        syncReceivers();
        t->repaint();
    }

    // New sources go to the first free tiles of the layout (not to tiles emptied on purpose).
    void autoFill() {
        const std::vector<std::string> list = discovery_->sources();
        const Layout& l = kLayouts[std::clamp(layout_->current, 0, (int)kLayouts.size() - 1)];
        bool changed = false;
        for (const std::string& a : list) {
            bool shown = false;
            for (Tile* t : tiles_) if (t->address == a) { shown = true; break; }
            if (shown) continue;
            for (int i = 0; i < (int)l.cells.size(); i++) {
                Tile* t = tiles_[i];
                if (t->address.empty() && !t->cleared) { assign(t, a); changed = true; break; }
            }
        }
        if (changed) scheduleSave();
        repaint();
    }

    void scheduleSave() { setTimer(kSaveTimer, 800); }

    void load() {
        layout_->select(std::clamp(IniInt(L"layout", 2), 0, (int)kLayouts.size() - 1));
        quality_->select(std::clamp(IniInt(L"quality", kQualityAuto), 0, kQualityFull));
        for (int i = 0; i < kMaxTiles; i++) {
            tiles_[i]->address = Utf8(IniGet(L"tile" + std::to_wstring(i + 1)));
            tiles_[i]->cleared = IniInt(L"cleared" + std::to_wstring(i + 1), 0) != 0;
        }
    }
    void save() {
        IniSet(L"layout", std::to_wstring(layout_->current));
        IniSet(L"quality", std::to_wstring(quality_->current));
        for (int i = 0; i < kMaxTiles; i++) {
            IniSet(L"tile" + std::to_wstring(i + 1), Wide(tiles_[i]->address));
            IniSet(L"cleared" + std::to_wstring(i + 1), tiles_[i]->cleared ? L"1" : L"0");
        }
        if (!fullScreen() && hwnd()) {
            WINDOWPLACEMENT wp{ sizeof(wp) };
            if (GetWindowPlacement(hwnd(), &wp)) {
                const RECT& n = wp.rcNormalPosition;
                IniSet(L"x", std::to_wstring(n.left)); IniSet(L"y", std::to_wstring(n.top));
                IniSet(L"w", std::to_wstring(n.right - n.left)); IniSet(L"h", std::to_wstring(n.bottom - n.top));
                IniSet(L"maximized", wp.showCmd == SW_SHOWMAXIMIZED || IsZoomed(hwnd()) ? L"1" : L"0");
            }
        }
    }

    Tile* tiles_[kMaxTiles] = {};
    ui::PopUp* layout_ = nullptr;
    ui::PopUp* quality_ = nullptr;
    ui::Button* full_ = nullptr;
    std::unique_ptr<Discovery> discovery_;
    std::vector<std::string> menuAddresses_;
    std::atomic<bool> framePending_{ false };
    int solo_ = -1;
    POINT lastCursor_{};
    int stillTicks_ = 0;
    bool cursorHidden_ = false;
};

// ------------------------------------------------------------------ tile drawing and input

void Tile::paint(ui::Canvas& c) {
    using ui::T;
    const Color black = ui::Rgb(0, 0, 0);
    const float radius = owner->fullScreen() ? 0.0f : 8.0f;
    c.fillRound(r, radius, black);

    // the picture, fitted with its proportions kept
    if (picNew && !pic.bgra.empty()) {
        if (!bmp || bmpTarget.Get() != c.rt || bmpW != pic.width || bmpH != pic.height) {
            bmp.Reset();
            const D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
            if (SUCCEEDED(c.rt->CreateBitmap(D2D1::SizeU(pic.width, pic.height), props, &bmp))) {
                bmpTarget = c.rt;
                bmpW = pic.width; bmpH = pic.height;
            }
        }
        if (bmp) bmp->CopyFromMemory(nullptr, pic.bgra.data(), pic.stride);
        picNew = false;
    } else if (bmp && bmpTarget.Get() != c.rt) {
        // the window got a new drawing surface (resize, monitor change): upload the picture again
        bmp.Reset();
        if (!pic.bgra.empty()) { picNew = true; paint(c); return; }
    }
    const bool live = info.state == ReceiverInfo::Live && bmp;
    if (live) {
        // aspect of the stream (the preview has the same proportions)
        const float aspect = info.sourceWidth > 0 && info.sourceHeight > 0 ? (float)info.sourceWidth / info.sourceHeight
                                                                           : (float)bmpW / std::max(1, bmpH);
        float w = r.w, h = w / aspect;
        if (h > r.h) { h = r.h; w = h * aspect; }
        const D2D1_RECT_F dst = { r.cx() - w / 2, r.cy() - h / 2, r.cx() + w / 2, r.cy() + h / 2 };
        c.clip(r);
        c.rt->DrawBitmap(bmp.Get(), dst, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        c.unclip();
    }

    // state in the middle when there is no picture
    const Color dim = ui::Rgb(255, 255, 255, 140);
    if (address.empty()) {
        c.text(L"Aucune source", { r.x, r.cy() - 22, r.w, 22 }, Font{ 15.0f, Weight::Medium }, ui::Rgb(255, 255, 255, 190), ui::Align::Center);
        c.text(L"Clic droit pour en choisir une", { r.x, r.cy() + 2, r.w, 20 }, Font{ 12.0f }, dim, ui::Align::Center);
    } else if (!live) {
        const wchar_t* state = info.state == ReceiverInfo::NoSignal ? L"Pas de signal" : L"Connexion…";
        c.text(state, { r.x, r.cy() - 11, r.w, 22 }, Font{ 15.0f, Weight::Medium }, ui::Rgb(255, 255, 255, 190), ui::Align::Center);
    }

    // name bar: name, host, sound meter
    if (!address.empty()) {
        const Rect s = strip();
        c.clip(r);
        c.fill(s, ui::Rgb(0, 0, 0, 150));
        std::wstring n, h;
        SplitAddress(address, n, h);
        const float meterW = info.audio ? 46.0f : 0.0f;
        const Color dot = info.state == ReceiverInfo::Live ? T.green : info.state == ReceiverInfo::Connecting ? T.yellow : T.red;
        c.circle(s.x + 14, s.cy(), 3.5f, dot);
        const float nameW = std::min(ui::TextWidth(n, Font{ 13.0f, Weight::Semibold }), s.w - 40 - meterW);
        c.text(n, { s.x + 24, s.y, nameW, s.h }, Font{ 13.0f, Weight::Semibold }, ui::Rgb(255, 255, 255));
        if (!h.empty() && s.w > 260)
            c.text(h, { s.x + 32 + nameW, s.y, s.w - 52 - nameW - meterW, s.h }, Font{ 12.0f }, dim);
        if (info.audio) {
            // two horizontal bars, -60..0 dBFS, green / yellow above -12 / red above -3
            for (int ch = 0; ch < 2; ch++) {
                const float db = info.peak[ch] > 0 ? 20.0f * std::log10(info.peak[ch]) : -100.0f;
                const float t = std::clamp((db + 60.0f) / 60.0f, 0.0f, 1.0f);
                const Rect bar = { s.right() - 12 - 40, s.cy() - 4.5f + ch * 6.0f, 40, 3 };
                c.fill(bar, ui::Rgb(255, 255, 255, 40));
                const Color ink = db > -3 ? T.red : db > -12 ? T.yellow : T.green;
                if (t > 0) c.fill({ bar.x, bar.y, bar.w * t, bar.h }, ink);
            }
        }
        c.unclip();
    }

    // details on hover: size, rate, data
    if (hovered && !address.empty() && info.state == ReceiverInfo::Live) {
        std::wstring d = std::to_wstring(info.sourceWidth) + L" × " + std::to_wstring(info.sourceHeight);
        if (info.frameRate > 0) d += L"  ·  " + Fr(info.fps, 0) + L"/" + Fr(info.frameRate, info.frameRate == std::floor(info.frameRate) ? 0 : 2) + L" i/s";
        d += L"  ·  " + Fr(info.mbps, info.mbps < 10 ? 1 : 0) + L" Mb/s";
        d += rx && !rx->preview() ? L"  ·  pleine qualité" : L"  ·  aperçu";
        const float tw = ui::TextWidth(d, Font{ 12.0f, Weight::Regular, true }) + 16;
        const Rect box = { r.x + 8, r.y + 8, std::min(tw, r.w - 16), 22 };
        c.fillRound(box, 6, ui::Rgb(0, 0, 0, 160));
        c.text(d, { box.x + 8, box.y, box.w - 16, box.h }, Font{ 12.0f, Weight::Regular, true }, ui::Rgb(255, 255, 255, 220));
    }

    if (dropTarget) c.strokeRound(r.inset(1.5f), radius, T.accent, 3.0f);
    else if (selected && !owner->fullScreen()) c.strokeRound(r.inset(1.0f), radius, ui::Fade(T.accent, 0.9f), 2.0f);
}

void Tile::press(float x, float y) {
    pressX = x; pressY = y;
    dragging = false;
    owner->select(index);
}
void Tile::drag(float x, float y) {
    if (!dragging && (std::fabs(x - pressX) > 6 || std::fabs(y - pressY) > 6) && !address.empty() && !owner->inSolo()) dragging = true;
    if (dragging) owner->dragOver(index, x, y);
}
void Tile::release(float x, float y, bool inside) {
    if (dragging) { dragging = false; owner->dropOn(index, x, y); return; }
    // a click on the name bar, or anywhere on an empty tile, chooses the source
    if (inside && (address.empty() || strip().contains(x, y))) owner->chooseSource(index);
}
void Tile::doubleClick(float, float) {
    if (!address.empty() || solo) owner->toggleSolo(index);
}
void Tile::contextMenu(float, float) { owner->chooseSource(index); }
void Tile::activate() { if (!address.empty() || solo) owner->toggleSolo(index); else owner->chooseSource(index); }
bool Tile::key(WPARAM vk, bool, bool) {
    if (vk == VK_APPS || vk == VK_DOWN) { owner->chooseSource(index); return true; }
    return false;
}

// ------------------------------------------------------------------ start-up

std::wstring AppDir() {
    std::wstring path(1024, L'\0');
    const DWORD n = GetModuleFileNameW(nullptr, path.data(), (DWORD)path.size());
    path.resize(n);
    return path.substr(0, path.find_last_of(L"\\/"));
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
        }
        return 0;
    }
    if (!LoadOmtLibraries()) {
        MessageBoxW(nullptr, L"libomt.dll et libvmx.dll doivent se trouver à côté de FluxOMT Multiviewer.", L"FluxOMT Multiviewer", MB_ICONERROR);
        return 1;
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
    omt_shutdown();
    if (single) CloseHandle(single);
    CoUninitialize();
    return code;
}
