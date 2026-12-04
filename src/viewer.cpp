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

#include <objbase.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <algorithm>
#include <cmath>
#include <memory>

namespace {

using ui::Color;
using ui::Font;
using ui::Rect;
using ui::Weight;

constexpr UINT kMsgSources = WM_APP + 11;    // the list of sources changed
constexpr UINT kMsgUpdate = WM_APP + 12;     // the check for a newer version finished
constexpr UINT_PTR kSaveTimer = 1, kCursorTimer = 2, kInfoTimer = 3;
constexpr int kMaxTiles = 16;
constexpr int kMaxAutoFull = 4;              // "Auto" never puts more tiles than this in full quality
constexpr float kStrip = 28.0f;              // name bar at the bottom of a tile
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
    bool listening = false;         // its sound is played
    bool pinInfo = false;           // size, rate and data stay on screen
    int  quality = 0;               // 0: as the window's setting, 1: always the preview, 2: always full
    bool selected = false, dropTarget = false, dragging = false, solo = false;
    bool skipRelease = false;       // the release that ends a double-click
    float pressX = 0, pressY = 0;

    Rect strip() const { return { r.x, r.bottom() - kStrip, r.w, kStrip }; }
    Rect meterZone() const { return { r.right() - 76, r.bottom() - kStrip, 76, kStrip }; }     // meter and speaker
    std::wstring name() const {
        if (address.empty()) return L"";
        std::wstring n, h;
        SplitAddress(address, n, h);
        return n;
    }

    bool interactive() const override { return true; }
    bool focusable() const override { return true; }
    float focusRadius() const override { return 8.0f; }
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
        mute_->accName = L"Couper l'écoute";
        mute_->toggled = [this](bool) { applyVolume(); scheduleSave(); };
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
        full_->clicked = [this] { toggleFullScreen(); };

        WNDCLASSEXW wc{ sizeof(wc) };
        wc.lpfnWndProc = CanvasProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kCanvasClass;
        RegisterClassExW(&wc);
        canvas_ = CreateWindowExW(0, kCanvasClass, L"", WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS, 0, 0, 16, 16, hwnd(), nullptr, wc.hInstance, nullptr);
        renderer_ = std::make_unique<Renderer>(canvas_);

        load();
        setResizable(480, 320);
        discovery_ = std::make_unique<Discovery>([this] { PostMessageW(hwnd(), kMsgSources, 0, 0); });
        setTimer(kInfoTimer, 250);
        if (Updater::DueForAutomaticCheck()) updater_.check(hwnd(), kMsgUpdate, false, 4000);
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
        if (changed) pushScene();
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
            std::swap(a->listening, to->listening);
            std::swap(a->pinInfo, to->pinInfo);
            std::swap(a->quality, to->quality);
            for (Tile* t : tiles_) t->selected = t == to;
            syncReceivers();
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
    // The list of sources, at (x, y): for an empty tile, or a click on the name of a tile.
    void chooseSource(int index, float x, float y) {
        Tile* t = tiles_[index];
        select(index);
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
        select(index);
        if (t->address.empty()) { chooseSource(index, x, y); return; }
        std::vector<ui::MenuEntry> m;
        m.push_back({ L"Écouter le son", t->listening });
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
            case 0: toggleListen(index); break;
            case 1: toggleSolo(index); break;
            case 3: case 4: case 5: tile->quality = i - 3; refreshQuality(); scheduleSave(); break;
            case 6: tile->pinInfo = !tile->pinInfo; pushScene(); scheduleSave(); break;
            case 9: assign(tile, ""); tile->cleared = true; scheduleSave(); break;
            default: sourceChosen(index, i); break;      // an entry of the "Changer de source" submenu
            }
        });
    }

    // One source is listened to at a time; asking for the one already playing stops it.
    void toggleListen(int index) {
        Tile* t = tiles_[index];
        if (t->address.empty()) return;
        const bool on = !t->listening;
        for (Tile* o : tiles_) {
            if (o->listening && o->rx) o->rx->setMonitor(nullptr);
            o->listening = false;
        }
        monitor_->clear();
        if (on) {
            t->listening = true;
            if (t->rx) t->rx->setMonitor(monitor_);
        }
        pushScene();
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
        for (Tile* t : tiles_) {
            if (!t->visible) continue;
            TileView v;
            v.rect = { (LONG)std::lround((t->r.x - area_.x) * s), (LONG)std::lround((t->r.y - area_.y) * s),
                       (LONG)std::lround((t->r.right() - area_.x) * s), (LONG)std::lround((t->r.bottom() - area_.y) * s) };
            v.rx = t->rx;
            if (!t->address.empty()) SplitAddress(t->address, v.name, v.host);
            v.selected = t->selected; v.dropTarget = t->dropTarget; v.hovered = t->hovered;
            v.listening = t->listening; v.pinInfo = t->pinInfo;
            v.focusRing = t->focused && focusRingShown();
            scene.tiles.push_back(std::move(v));
        }
        shown_ = signature();
        renderer_->setScene(std::move(scene));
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
        if (msg == kMsgUpdate) {
            if ((UpdateResult)wp == UpdateResult::Available && updater_.info().version != Updater::Skipped()) updatePending_ = true;
            return true;
        }
        return false;
    }

    bool onKey(WPARAM vk, bool, bool) override {
        if (vk == VK_F11) { toggleFullScreen(); return true; }
        if (vk == 'M') {
            for (Tile* t : tiles_) if (t->selected && t->visible) { toggleListen(t->index); return true; }
        }
        if (vk == VK_ESCAPE) {
            if (solo_ >= 0) { solo_ = -1; applyLayout(); return true; }
            if (fullScreen()) { toggleFullScreen(); return true; }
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
    void shutDown() {
        discovery_.reset();
        renderer_.reset();
        for (Tile* t : tiles_) {
            if (t->rx) t->rx->setMonitor(nullptr);
            Receiver::Retire(std::move(t->rx));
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

    void placeBar() {
        const float bw = std::max(full_->naturalWidth(), 96.0f);
        full_->r = { width() - 12 - bw, 8, bw, 24 };
        layout_->right = full_->r.x - 10;
        layout_->r.y = 8;
        layout_->fit();
        quality_->right = layout_->r.x - 6;
        quality_->r.y = 8;
        quality_->fit();
        volume_->r = { quality_->r.x - 14 - 84, 9, 84, 22 };
        mute_->r = { volume_->r.x - 6 - 28, 8, 28, 24 };
    }

    const Layout& layout() const { return kLayouts[std::clamp(layout_->current, 0, (int)kLayouts.size() - 1)]; }

    // Lays the tiles out for the chosen layout (or one tile alone) and moves the render window.
    void applyLayout() {
        const Layout& l = layout();
        const bool fs = fullScreen();
        const float top = fs ? 0.0f : kBar, margin = fs ? 0.0f : 10.0f, gap = fs ? 2.0f : 6.0f;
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
        const float s = scale();
        SetWindowPos(canvas_, nullptr, (int)std::lround(area_.x * s), (int)std::lround(area_.y * s),
                     std::max(1, (int)std::lround(area_.w * s)), std::max(1, (int)std::lround(area_.h * s)), SWP_NOZORDER | SWP_NOACTIVATE);
        if (renderer_) renderer_->resized();
        syncReceivers();
        repaint();
    }

    // Every tile of the layout that has a source has a receiver - also while one tile is shown
    // alone, so that coming back to the mosaic is instant. The tiles outside the layout have none.
    void syncReceivers() {
        if (!renderer_) return;
        const int inLayout = (int)layout().cells.size();
        for (Tile* t : tiles_) {
            const bool want = t->index < inLayout && !t->address.empty();
            if (t->rx && (!want || t->rx->address() != t->address)) {
                t->rx->setMonitor(nullptr);
                Receiver::Retire(std::move(t->rx));
                t->info = {};
                t->full = false;
                if (t->listening) monitor_->clear();
                if (t->address.empty()) t->listening = false;      // the source was removed
            }
            if (want && !t->rx) {
                t->full = t->solo || t->quality == 2 || (t->quality == 0 && quality_->current == kQualityFull);
                t->rx = std::make_shared<Receiver>(t->address, !t->full, renderer_->waker());
                t->info = {};
                if (t->listening) t->rx->setMonitor(monitor_);     // still the source being listened to
            }
        }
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
            if (paused_ || !t->visible) full = false;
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
    }
    void setFull(Tile* t, bool full) {
        t->full = full;
        t->rx->setPreview(!full);
    }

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
        quality_->select(std::clamp(IniInt(L"quality", kQualityAuto), 0, kQualityFull));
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
    std::unique_ptr<Discovery> discovery_;
    std::vector<std::string> menuAddresses_;
    Rect area_{ 0, 0, 1, 1 };      // where the mosaic is, in the window (DIPs)
    uint64_t shown_ = 0;
    int solo_ = -1;
    bool paused_ = false;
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
    owner->select(index);
}
void Tile::drag(float x, float y) {
    if (!dragging && (std::fabs(x - pressX) > 6 || std::fabs(y - pressY) > 6) && !address.empty() && !owner->inSolo()) dragging = true;
    if (dragging) owner->dragOver(index, x, y);
}
void Tile::release(float x, float y, bool inside) {
    if (dragging) { dragging = false; owner->dropOn(index, x, y); return; }
    // the tile was just laid out again by the double-click: this release is not a click on it
    if (skipRelease) { skipRelease = false; return; }
    if (!inside) return;
    // a click on the meter listens to the source (or stops); on the rest of the name bar, or
    // anywhere on an empty tile, it chooses the source
    if (!address.empty() && meterZone().contains(x, y)) owner->toggleListen(index);
    else if (address.empty() || strip().contains(x, y)) owner->chooseSource(index, x, y);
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
    if (vk == 'M') { owner->toggleListen(index); return true; }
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
            return 0;
        }
        // no window: the other instance is finishing (closing its connections): take over after it
        const DWORD waited = WaitForSingleObject(single, 8000);
        if (waited != WAIT_OBJECT_0 && waited != WAIT_ABANDONED) return 0;
    }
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
