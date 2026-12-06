#include "ui.h"

#include <dwmapi.h>
#include <imm.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <map>

namespace ui {

Theme T;

namespace {

constexpr UINT_PTR kBlinkTimer = 0xF001, kAnimTimer = 0xF002;
constexpr float kMenuItem = 24.0f, kMenuPad = 5.0f, kMenuRule = 9.0f;      // row, padding, separator row
constexpr DWORD kWdaExclude = 0x11, kWdaMonitor = 0x01;

ID2D1Factory*    g_d2d = nullptr;
IDWriteFactory*  g_dw = nullptr;
ComPtr<IDWriteFontCollection> g_fonts;      // null = system collection
std::wstring     g_family = L"Segoe UI";
IDWriteRenderingParams* g_params = nullptr;
IDWriteTypography*      g_tnum = nullptr;
ID2D1StrokeStyle*       g_round = nullptr;
std::map<int, IDWriteTextFormat*>   g_formats;
std::map<int, IDWriteInlineObject*> g_ellipsis;
std::vector<View*> g_views;
int   g_modalDepth = 0;
DWORD g_affinity = 0;                       // WDA_ value applied to every window
float g_textScale = 1.0f;
bool  g_windows11 = true;
std::wstring g_mainClass = L"FluxOMTMain";

D2D1_COLOR_F D(Color c) { return { c.r, c.g, c.b, c.a }; }
D2D1_RECT_F  D(const Rect& r) { return { r.x, r.y, r.x + r.w, r.y + r.h }; }

Color Sys(int index) {
    const COLORREF c = GetSysColor(index);
    return Rgb(GetRValue(c), GetGValue(c), GetBValue(c));
}

void LoadTheme() {
    HIGHCONTRASTW hc{ sizeof(hc) };
    T.highContrast = SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(hc), &hc, 0) && (hc.dwFlags & HCF_HIGHCONTRASTON);
    if (T.highContrast) {
        // high-contrast themes: only the system's colours, no transparency, no dimming
        T.window = Sys(COLOR_WINDOW);           T.text = Sys(COLOR_WINDOWTEXT);
        T.dark = (T.window.r * 0.3f + T.window.g * 0.59f + T.window.b * 0.11f) < 0.5f;
        T.group = T.window;                     T.groupBorder = T.text;    T.separator = T.text;
        T.secondary = T.text;                   T.tertiary = Sys(COLOR_GRAYTEXT);
        T.accent = Sys(COLOR_HIGHLIGHT);        T.onAccent = Sys(COLOR_HIGHLIGHTTEXT);
        T.control = Sys(COLOR_BTNFACE);         T.controlBorder = Sys(COLOR_BTNTEXT);
        T.hover = Fade(Sys(COLOR_HIGHLIGHT), 0.35f);
        T.field = T.window;                     T.fieldBorder = T.text;
        T.track = Sys(COLOR_GRAYTEXT);          T.knob = Sys(COLOR_BTNFACE);
        T.menu = Sys(COLOR_MENU);               T.menuBorder = T.text;
        T.red = Rgb(255, 69, 58);               T.green = Rgb(48, 209, 88);  T.yellow = Rgb(255, 214, 10);
        T.windowBorder = GetSysColor(COLOR_WINDOWTEXT);
        return;
    }
    DWORD light = 0, size = sizeof(light);
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                 L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &size);
    T.dark = light == 0;
    T.onAccent = Rgb(255, 255, 255);
    if (T.dark) {
        T.window = Rgb(30, 30, 30);             T.group = Rgb(255, 255, 255, 13);
        T.groupBorder = Rgb(255, 255, 255, 18); T.separator = Rgb(255, 255, 255, 23);
        T.text = Rgb(255, 255, 255, 217);       T.secondary = Rgb(235, 235, 245, 140);
        T.tertiary = Rgb(235, 235, 245, 70);
        T.accent = Rgb(10, 132, 255);           T.red = Rgb(255, 69, 58);
        T.green = Rgb(48, 209, 88);             T.yellow = Rgb(255, 214, 10);
        T.control = Rgb(255, 255, 255, 36);     T.controlBorder = Rgb(255, 255, 255, 10);
        T.hover = Rgb(255, 255, 255, 20);
        T.field = Rgb(255, 255, 255, 15);       T.fieldBorder = Rgb(255, 255, 255, 28);
        T.track = Rgb(255, 255, 255, 38);       T.knob = Rgb(210, 210, 210);
        T.menu = Rgb(40, 40, 40);               T.menuBorder = Rgb(255, 255, 255, 38);
        T.windowBorder = RGB(64, 64, 64);
    } else {
        T.window = Rgb(236, 236, 236);          T.group = Rgb(255, 255, 255, 150);
        T.groupBorder = Rgb(0, 0, 0, 16);       T.separator = Rgb(0, 0, 0, 24);
        T.text = Rgb(0, 0, 0, 217);             T.secondary = Rgb(60, 60, 67, 153);
        T.tertiary = Rgb(60, 60, 67, 76);
        T.accent = Rgb(0, 122, 255);            T.red = Rgb(255, 59, 48);
        T.green = Rgb(52, 199, 89);             T.yellow = Rgb(255, 204, 0);
        T.control = Rgb(255, 255, 255);         T.controlBorder = Rgb(0, 0, 0, 38);
        T.hover = Rgb(0, 0, 0, 14);
        T.field = Rgb(255, 255, 255);           T.fieldBorder = Rgb(0, 0, 0, 40);
        T.track = Rgb(0, 0, 0, 30);             T.knob = Rgb(255, 255, 255);
        T.menu = Rgb(246, 246, 246);            T.menuBorder = Rgb(0, 0, 0, 40);
        T.windowBorder = RGB(190, 190, 190);
    }
}

// Windows' "Text size" accessibility setting (100 to 225 %).
void LoadTextScale() {
    DWORD value = 100, size = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Accessibility", L"TextScaleFactor",
                     RRF_RT_REG_DWORD, nullptr, &value, &size) != ERROR_SUCCESS) value = 100;
    g_textScale = std::clamp((float)value / 100.0f, 1.0f, 2.25f);
}

bool DetectWindows11() {
    using RtlGetVersionFn = LONG (WINAPI*)(OSVERSIONINFOW*);
    auto fn = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion"));
    OSVERSIONINFOW v{ sizeof(v) };
    return !fn || fn(&v) != 0 || v.dwBuildNumber >= 22000;
}

// SF Pro if the machine has it; otherwise the Inter font embedded as resource 2.
void LoadTypeface() {
    ComPtr<IDWriteFontCollection> system;
    if (SUCCEEDED(g_dw->GetSystemFontCollection(&system))) {
        UINT32 index = 0;
        BOOL exists = FALSE;
        if (SUCCEEDED(system->FindFamilyName(L"SF Pro Text", &index, &exists)) && exists) { g_family = L"SF Pro Text"; return; }
    }
    HRSRC res = FindResourceW(nullptr, MAKEINTRESOURCEW(2), RT_RCDATA);
    HGLOBAL handle = res ? LoadResource(nullptr, res) : nullptr;
    const void* data = handle ? LockResource(handle) : nullptr;
    const DWORD size = res ? SizeofResource(nullptr, res) : 0;
    ComPtr<IDWriteFactory5> f5;
    if (!data || !size || FAILED(g_dw->QueryInterface(IID_PPV_ARGS(&f5)))) return;     // before Windows 10 1703: Segoe UI
    ComPtr<IDWriteInMemoryFontFileLoader> loader;
    if (FAILED(f5->CreateInMemoryFontFileLoader(&loader)) || FAILED(f5->RegisterFontFileLoader(loader.Get()))) return;
    ComPtr<IDWriteFontFile> file;
    if (FAILED(loader->CreateInMemoryFontFileReference(f5.Get(), data, size, nullptr, &file))) return;
    ComPtr<IDWriteFontSetBuilder1> builder;
    if (FAILED(f5->CreateFontSetBuilder(&builder)) || FAILED(builder->AddFontFile(file.Get()))) return;
    ComPtr<IDWriteFontSet> set;
    ComPtr<IDWriteFontCollection1> collection;
    if (FAILED(builder->CreateFontSet(&set)) || FAILED(f5->CreateFontCollectionFromFontSet(set.Get(), &collection))) return;
    ComPtr<IDWriteFontFamily> family;
    ComPtr<IDWriteLocalizedStrings> names;
    wchar_t name[128] = L"";
    if (collection->GetFontFamilyCount() == 0 || FAILED(collection->GetFontFamily(0, &family)) ||
        FAILED(family->GetFamilyNames(&names)) || FAILED(names->GetString(0, name, ARRAYSIZE(name)))) return;
    g_family = name;
    g_fonts = collection;
}

} // namespace

IDWriteFactory* DWrite() { return g_dw; }
IDWriteRenderingParams* TextParams() { return g_params; }
IDWriteTextFormat* NewTextFormat(float size, Weight weight) {
    IDWriteTextFormat* fmt = nullptr;
    g_dw->CreateTextFormat(g_family.c_str(), g_fonts.Get(), (DWRITE_FONT_WEIGHT)(int)weight, DWRITE_FONT_STYLE_NORMAL,
                           DWRITE_FONT_STRETCH_NORMAL, size, L"fr-fr", &fmt);
    return fmt;
}

namespace {

IDWriteTextFormat* Format(const Font& f) {
    const int key = (int)std::lround(f.size * 10.0f) | ((int)f.weight << 16);
    auto it = g_formats.find(key);
    if (it != g_formats.end()) return it->second;
    IDWriteTextFormat* fmt = nullptr;
    g_dw->CreateTextFormat(g_family.c_str(), g_fonts.Get(), (DWRITE_FONT_WEIGHT)(int)f.weight, DWRITE_FONT_STYLE_NORMAL,
                           DWRITE_FONT_STRETCH_NORMAL, f.size, L"fr-fr", &fmt);
    g_formats[key] = fmt;
    if (fmt) {
        IDWriteInlineObject* sign = nullptr;
        g_dw->CreateEllipsisTrimmingSign(fmt, &sign);
        g_ellipsis[key] = sign;
    }
    return fmt;
}

// Text layouts are cached: the window is redrawn many times a second while the meters move, and
// shaping the same strings again each time would be most of the cost of a frame.
ComPtr<IDWriteTextLayout> Layout(const std::wstring& s, const Font& f, float w, float h, bool wrap) {
    static std::map<std::wstring, ComPtr<IDWriteTextLayout>> cache;
    wchar_t tag[64];
    swprintf_s(tag, L"|%d|%d|%d|%d|%d|%d", (int)std::lround(f.size * 10.0f), (int)f.weight, f.tabular ? 1 : 0,
               (int)std::lround(w * 4.0f), (int)std::lround(h * 4.0f), wrap ? 1 : 0);
    const std::wstring key = s + tag;
    auto it = cache.find(key);
    if (it != cache.end()) return it->second;

    ComPtr<IDWriteTextLayout> layout;
    IDWriteTextFormat* fmt = Format(f);
    if (!fmt) return layout;
    g_dw->CreateTextLayout(s.c_str(), (UINT32)s.size(), fmt, std::max(0.0f, w), std::max(0.0f, h), &layout);
    if (!layout) return layout;
    layout->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
    if (f.tabular && g_tnum) layout->SetTypography(g_tnum, { 0, (UINT32)s.size() });
    if (cache.size() > 400) cache.clear();      // changing texts (clock, statistics) accumulate
    cache[key] = layout;
    return layout;
}

// Literal '<' inside markup is carried as this private-use character.
constexpr wchar_t kLiteralLt = 0xE000;

// Turns "<b>bold</b> and <i>italic</i>" into plain text plus formatted ranges.
ComPtr<IDWriteTextLayout> RichLayout(const std::wstring& markup, const Font& f, float w) {
    std::wstring plain;
    struct Run { UINT32 start, length; bool bold; };
    std::vector<Run> runs;
    UINT32 open = 0;
    bool bold = false, inRun = false;
    for (size_t i = 0; i < markup.size();) {
        auto tag = [&](const wchar_t* t) { const size_t n = wcslen(t); return markup.compare(i, n, t) == 0 ? n : 0; };
        size_t n;
        if ((n = tag(L"<b>")) || (n = tag(L"<i>"))) { inRun = true; bold = markup[i + 1] == L'b'; open = (UINT32)plain.size(); i += n; continue; }
        if ((n = tag(L"</b>")) || (n = tag(L"</i>"))) {
            if (inRun) runs.push_back({ open, (UINT32)plain.size() - open, bold });
            inRun = false; i += n; continue;
        }
        plain += markup[i] == kLiteralLt ? L'<' : markup[i];
        i++;
    }
    ComPtr<IDWriteTextLayout> layout = Layout(plain, f, w, 4000.0f, true);
    if (layout) {
        for (const Run& r : runs) {
            if (r.bold) layout->SetFontWeight(DWRITE_FONT_WEIGHT_SEMI_BOLD, { r.start, r.length });
            else layout->SetFontStyle(DWRITE_FONT_STYLE_ITALIC, { r.start, r.length });
        }
    }
    return layout;
}

void ApplyChrome(HWND hwnd, int corner) {
    DwmSetWindowAttribute(hwnd, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &corner, sizeof(corner));
    const BOOL dark = T.dark;
    DwmSetWindowAttribute(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
    DwmSetWindowAttribute(hwnd, 34 /* DWMWA_BORDER_COLOR */, &T.windowBorder, sizeof(T.windowBorder));
    if (!g_windows11) {
        // Windows 10 has no rounded corners nor coloured border: extend the frame by one pixel so
        // the compositor at least draws the window's shadow (we paint over the extension).
        const MARGINS m = { 0, 0, 0, 1 };
        DwmExtendFrameIntoClientArea(hwnd, &m);
    }
    if (g_affinity && !SetWindowDisplayAffinity(hwnd, g_affinity)) SetWindowDisplayAffinity(hwnd, kWdaMonitor);
}

ID2D1HwndRenderTarget* MakeTarget(HWND hwnd, float scale, ID2D1SolidColorBrush** brush) {
    RECT rc;
    GetClientRect(hwnd, &rc);
    const float dpi = 96.0f * scale;
    ID2D1HwndRenderTarget* rt = nullptr;
    const auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), dpi, dpi);
    // RETAIN_CONTENTS: the picture survives a present, so a moving meter only redraws its own area
    if (FAILED(g_d2d->CreateHwndRenderTarget(props, D2D1::HwndRenderTargetProperties(hwnd,
            D2D1::SizeU(std::max<LONG>(1, rc.right), std::max<LONG>(1, rc.bottom)), D2D1_PRESENT_OPTIONS_RETAIN_CONTENTS), &rt))) return nullptr;
    rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1), brush);
    rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    if (g_params) rt->SetTextRenderingParams(g_params);
    return rt;
}

RECT WorkAreaOf(HWND hwnd, const RECT* around = nullptr) {
    MONITORINFO mi{ sizeof(mi) };
    HMONITOR mon = around ? MonitorFromRect(around, MONITOR_DEFAULTTONEAREST) : MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    if (!GetMonitorInfoW(mon, &mi)) SystemParametersInfoW(SPI_GETWORKAREA, 0, &mi.rcWork, 0);
    return mi.rcWork;
}

// ---------------------------------------------------------------- pop-up menu window

// One menu window: the menu itself, or the submenu of one of its entries.
struct MenuLevel {
    HWND  hwnd = nullptr;
    std::vector<std::wstring> items;
    std::vector<unsigned char> flags;       // per item, when not empty: kMenuChecked | kMenuDisabled | kMenuSeparator | kMenuSub
    std::vector<int> ids;                   // what `chosen` receives for each item (its index when empty)
    int   current = -1, hover = -1, first = 0, visible = 0;
    ID2D1HwndRenderTarget* rt = nullptr;
    ID2D1SolidColorBrush*  brush = nullptr;

    void releaseTarget() {
        if (brush) { brush->Release(); brush = nullptr; }
        if (rt) { rt->Release(); rt = nullptr; }
    }
};

struct MenuState {
    MenuLevel top, sub;
    int   subOf = -1;                       // entry of `top` whose submenu is open
    bool  keysInSub = false;                // the keyboard moves in the submenu
    std::vector<std::vector<MenuEntry>> children;   // per entry of `top`: its submenu (usually empty)
    View* owner = nullptr;
    float scale = 1.0f;
    bool  closing = false;
    std::function<void(int)> chosen;
    std::function<void()> closed;
} g_menu;

enum : unsigned char { kMenuChecked = 1, kMenuDisabled = 2, kMenuSeparator = 4, kMenuSub = 8 };
bool MenuFlag(const MenuLevel& l, int i, unsigned char flag) { return i >= 0 && i < (int)l.flags.size() && (l.flags[i] & flag); }
bool MenuSelectable(const MenuLevel& l, int i) { return i >= 0 && i < (int)l.items.size() && !MenuFlag(l, i, kMenuDisabled | kMenuSeparator); }
float MenuRowHeight(const MenuLevel& l, int i) { return MenuFlag(l, i, kMenuSeparator) ? kMenuRule : kMenuItem; }

MenuLevel* MenuLevelOf(HWND hwnd) {
    if (!hwnd) return nullptr;
    if (g_menu.top.hwnd == hwnd) return &g_menu.top;
    if (g_menu.sub.hwnd == hwnd) return &g_menu.sub;
    return nullptr;
}

void CloseSubmenu() {
    MenuState& m = g_menu;
    m.keysInSub = false;
    if (m.subOf >= 0 && m.top.hwnd) InvalidateRect(m.top.hwnd, nullptr, FALSE);
    m.subOf = -1;
    if (!m.sub.hwnd) return;
    const HWND h = m.sub.hwnd;
    m.sub.hwnd = nullptr;
    m.sub.releaseTarget();
    DestroyWindow(h);
}

void CloseMenu() {
    MenuState& m = g_menu;
    if (!m.top.hwnd) return;
    m.closing = true;
    CloseSubmenu();
    const HWND h = m.top.hwnd;
    m.top.hwnd = nullptr;
    if (GetCapture() == h) ReleaseCapture();
    m.top.releaseTarget();
    DestroyWindow(h);
    m.closing = false;
    m.owner = nullptr;
    m.children.clear();
    auto closed = std::move(m.closed);
    m.closed = nullptr;
    m.chosen = nullptr;
    if (closed) closed();
}

// The row under a point of the level's window (client pixels). -1: none, or not selectable.
int MenuHit(const MenuLevel& l, int xPx, int yPx) {
    RECT rc;
    GetClientRect(l.hwnd, &rc);
    if (xPx < 0 || yPx < 0 || xPx >= rc.right || yPx >= rc.bottom) return -1;
    const float y = yPx / g_menu.scale - kMenuPad;
    if (y < 0) return -1;
    float top = 0;
    for (int row = 0; row < l.visible; row++) {
        const int i = l.first + row;
        if (i >= (int)l.items.size()) break;
        const float h = MenuRowHeight(l, i);
        if (y < top + h) return MenuSelectable(l, i) ? i : -1;
        top += h;
    }
    return -1;
}

// Top of row `i` in the level's window, in DIPs (the row must be visible).
float MenuRowTop(const MenuLevel& l, int i) {
    float top = kMenuPad;
    for (int k = l.first; k < i && k < (int)l.items.size(); k++) top += MenuRowHeight(l, k);
    return top;
}

void MenuChoose(const MenuLevel& l, int index) {
    if (index < 0 || index >= (int)l.items.size()) return;
    const int id = index < (int)l.ids.size() && l.ids[index] >= 0 ? l.ids[index] : index;
    auto chosen = g_menu.chosen;
    CloseMenu();
    if (chosen) chosen(id);
}

// Fills a level from entries; `visibleMax` rows at most (a longer list scrolls).
void FillLevel(MenuLevel& l, const std::vector<MenuEntry>& entries, int visibleMax) {
    l.items.clear(); l.flags.clear(); l.ids.clear();
    for (const MenuEntry& e : entries) {
        l.items.push_back(e.text);
        l.flags.push_back((unsigned char)((e.checked ? kMenuChecked : 0) | (e.enabled ? 0 : kMenuDisabled) |
                                          (e.separator ? kMenuSeparator : 0) | (e.children.empty() ? 0 : kMenuSub)));
        l.ids.push_back(e.id);
    }
    l.current = -1;
    l.hover = -1;
    l.first = 0;
    l.visible = std::min((int)l.items.size(), visibleMax);
}

// Size of a level's window, in DIPs.
void LevelSize(const MenuLevel& l, float minWidth, float& w, float& h) {
    float widest = 0;
    for (const auto& s : l.items) widest = std::max(widest, TextWidth(s, Font{}));
    w = std::clamp(widest + 54.0f, std::max(minWidth, 160.0f), 620.0f);
    h = 2 * kMenuPad;
    for (int row = 0; row < l.visible; row++) h += MenuRowHeight(l, l.first + row);
}

HWND MakeMenuWindow(int x, int y, int w, int h) {
    HWND hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE, L"FluxOMTMenu", L"", WS_POPUP,
                                x, y, w, h, g_menu.owner ? g_menu.owner->hwnd() : nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!hwnd) return nullptr;
    ApplyChrome(hwnd, 2);
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    return hwnd;
}

// Opens the submenu of entry `i` of the menu, beside that entry.
void OpenSubmenu(int i) {
    MenuState& m = g_menu;
    if (i == m.subOf && m.sub.hwnd) return;
    CloseSubmenu();
    if (i < 0 || i >= (int)m.children.size() || m.children[i].empty()) return;
    FillLevel(m.sub, m.children[i], 18);
    for (int k = 0; k < (int)m.sub.items.size(); k++) if (MenuFlag(m.sub, k, kMenuChecked)) m.sub.current = k;
    if (m.sub.current >= 0) m.sub.first = std::clamp(m.sub.current - m.sub.visible / 2, 0, std::max(0, (int)m.sub.items.size() - m.sub.visible));
    float w, h;
    LevelSize(m.sub, 0, w, h);
    const int pw = (int)std::lround(w * m.scale), ph = (int)std::lround(h * m.scale);
    RECT parent;
    GetWindowRect(m.top.hwnd, &parent);
    const RECT work = WorkAreaOf(m.top.hwnd, &parent);
    // to the right of the menu, its first row level with the entry; on the left when there is no room
    int x = parent.right - (int)std::lround(4 * m.scale);
    if (x + pw > work.right) x = parent.left - pw + (int)std::lround(4 * m.scale);
    int y = parent.top + (int)std::lround((MenuRowTop(m.top, i) - kMenuPad) * m.scale);
    y = std::clamp<int>(y, work.top + 4, std::max<int>(work.top + 4, work.bottom - ph - 4));
    m.sub.hwnd = MakeMenuWindow(x, y, pw, ph);
    if (!m.sub.hwnd) return;
    m.subOf = i;
    InvalidateRect(m.top.hwnd, nullptr, FALSE);
}

// Which level, and which row of it, a screen point is over.
MenuLevel* MenuAt(POINT screen, int& index) {
    index = -1;
    for (MenuLevel* l : { &g_menu.sub, &g_menu.top }) {
        if (!l->hwnd) continue;
        RECT r;
        GetWindowRect(l->hwnd, &r);
        if (!PtInRect(&r, screen)) continue;
        POINT p = screen;
        ScreenToClient(l->hwnd, &p);
        index = MenuHit(*l, p.x, p.y);
        return l;
    }
    return nullptr;
}

// Moves the keyboard selection of a level by `step` (or to `to`), over separators and greyed entries.
void MenuStep(MenuLevel& l, int to, int step) {
    const int count = (int)l.items.size();
    if (!count) return;
    int next = std::clamp(to, 0, count - 1);
    for (int tries = 0; tries < count && !MenuSelectable(l, next); tries++) next = std::clamp(next + step, 0, count - 1);
    if (!MenuSelectable(l, next)) return;
    l.hover = next;
    l.first = std::clamp(l.first, std::max(0, l.hover - l.visible + 1), l.hover);
    InvalidateRect(l.hwnd, nullptr, FALSE);
}

void MenuKey(WPARAM vk) {
    MenuState& m = g_menu;
    const bool inSub = m.keysInSub && m.sub.hwnd;
    MenuLevel& l = inSub ? m.sub : m.top;
    if (vk == VK_ESCAPE || vk == VK_LEFT) {
        if (inSub) { CloseSubmenu(); return; }
        if (vk == VK_ESCAPE) CloseMenu();
        return;
    }
    if (vk == VK_TAB) { CloseMenu(); return; }
    if (vk == VK_RIGHT || vk == VK_RETURN || vk == VK_SPACE) {
        if (!inSub && MenuFlag(m.top, m.top.hover, kMenuSub)) {
            OpenSubmenu(m.top.hover);
            if (m.sub.hwnd) {
                m.keysInSub = true;
                MenuStep(m.sub, m.sub.current >= 0 ? m.sub.current : 0, 1);
            }
            return;
        }
        if (vk != VK_RIGHT && MenuSelectable(l, l.hover)) MenuChoose(l, l.hover);
        return;
    }
    if (vk == VK_UP) MenuStep(l, l.hover - 1, -1);
    else if (vk == VK_DOWN) MenuStep(l, l.hover + 1, 1);
    else if (vk == VK_HOME) MenuStep(l, 0, 1);
    else if (vk == VK_END) MenuStep(l, (int)l.items.size() - 1, -1);
    else if (vk == VK_PRIOR) MenuStep(l, l.hover - l.visible, -1);
    else if (vk == VK_NEXT) MenuStep(l, l.hover + l.visible, 1);
    // the keyboard left an entry with a submenu: that submenu goes
    if (!inSub && m.subOf >= 0 && m.top.hover != m.subOf) CloseSubmenu();
}

void PaintMenu(MenuLevel& l) {
    if (!l.rt) l.rt = MakeTarget(l.hwnd, g_menu.scale, &l.brush);
    if (!l.rt) return;
    RECT rc;
    GetClientRect(l.hwnd, &rc);
    const float w = rc.right / g_menu.scale, h = rc.bottom / g_menu.scale;
    Canvas c{ l.rt, l.brush };
    l.rt->BeginDraw();
    l.rt->Clear(D(T.menu));
    c.strokeRound({ 0, 0, w, h }, 8, T.menuBorder);
    const Font font;
    const bool isTop = &l == &g_menu.top;
    float top = kMenuPad;
    for (int row = 0; row < l.visible; row++) {
        const int i = l.first + row;
        if (i >= (int)l.items.size()) break;
        const Rect r = { kMenuPad, top, w - 2 * kMenuPad, MenuRowHeight(l, i) };
        top += r.h;
        if (MenuFlag(l, i, kMenuSeparator)) { c.fill({ r.x + 8, r.cy() - 0.5f, r.w - 16, 1 }, T.separator); continue; }
        // the entry whose submenu is open stays lit
        const bool hot = MenuSelectable(l, i) && (i == l.hover || (isTop && i == g_menu.subOf && (l.hover < 0 || g_menu.keysInSub)));
        if (hot) c.fillRound(r, 5, T.accent);
        const Color ink = MenuFlag(l, i, kMenuDisabled) ? T.tertiary : hot ? T.onAccent : T.text;
        if (i == l.current || MenuFlag(l, i, kMenuChecked)) {
            const D2D1_POINT_2F tick[3] = { { r.x + 8, r.cy() + 0.5f }, { r.x + 11, r.cy() + 3.5f }, { r.x + 16.5f, r.cy() - 3.5f } };
            c.polyline(tick, 3, ink, 1.6f);
        }
        const bool hasSub = MenuFlag(l, i, kMenuSub);
        c.text(l.items[i], { r.x + 24, r.y, r.w - (hasSub ? 44 : 34), r.h }, font, ink);
        if (hasSub) {
            const float cx = r.right() - 12, cy = r.cy();
            const D2D1_POINT_2F chevron[3] = { { cx - 2.5f, cy - 4.5f }, { cx + 2.0f, cy }, { cx - 2.5f, cy + 4.5f } };
            c.polyline(chevron, 3, ink, 1.5f);
        }
    }
    if (l.rt->EndDraw() == D2DERR_RECREATE_TARGET) {
        l.releaseTarget();
        InvalidateRect(l.hwnd, nullptr, FALSE);
    }
}

LRESULT CALLBACK MenuProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    MenuState& m = g_menu;
    MenuLevel* self = MenuLevelOf(hwnd);
    // the top window holds the mouse capture: it receives the mouse for both levels
    auto screenPoint = [&] { POINT p = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) }; ClientToScreen(hwnd, &p); return p; };
    switch (msg) {
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(hwnd, &ps);
        if (self) PaintMenu(*self);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_MOUSEMOVE: {
        if (self != &m.top) break;
        int i;
        MenuLevel* l = MenuAt(screenPoint(), i);
        if (l == &m.sub) {
            m.keysInSub = true;
            if (i != m.sub.hover && i >= 0) { m.sub.hover = i; InvalidateRect(m.sub.hwnd, nullptr, FALSE); }
            if (m.top.hover != m.subOf) { m.top.hover = m.subOf; InvalidateRect(m.top.hwnd, nullptr, FALSE); }
        } else if (l == &m.top) {
            m.keysInSub = false;
            if (i != m.top.hover) { m.top.hover = i; InvalidateRect(m.top.hwnd, nullptr, FALSE); }
            if (i >= 0 && MenuFlag(m.top, i, kMenuSub)) OpenSubmenu(i);
            else if (i >= 0) CloseSubmenu();
        }
        return 0;
    }
    case WM_LBUTTONDOWN: {
        // a press outside dismisses; inside, the choice is made on release (press-drag-release works)
        if (self != &m.top) break;
        int i;
        if (!MenuAt(screenPoint(), i)) CloseMenu();
        return 0;
    }
    case WM_LBUTTONUP: {
        if (self != &m.top) break;
        int i;
        MenuLevel* l = MenuAt(screenPoint(), i);
        if (!l || i < 0) return 0;
        if (l == &m.top && MenuFlag(m.top, i, kMenuSub)) OpenSubmenu(i);
        else MenuChoose(*l, i);
        return 0;
    }
    case WM_RBUTTONDOWN:
        if (self == &m.top) CloseMenu();
        return 0;
    case WM_MOUSEWHEEL: {
        if (!self) break;
        POINT p;
        GetCursorPos(&p);
        int i;
        MenuLevel* l = MenuAt(p, i);
        if (!l) l = m.sub.hwnd ? &m.sub : &m.top;
        const int next = std::clamp(l->first + (GET_WHEEL_DELTA_WPARAM(wp) > 0 ? -2 : 2), 0, std::max(0, (int)l->items.size() - l->visible));
        if (next != l->first) {
            if (l == &m.top) CloseSubmenu();
            l->first = next;
            InvalidateRect(l->hwnd, nullptr, FALSE);
        }
        return 0;
    }
    case WM_CAPTURECHANGED:
        if (self == &m.top && !m.closing) CloseMenu();
        return 0;
    case WM_DESTROY:
        // destroyed by someone else (the owner went away): forget the callbacks, they may dangle
        if (self == &m.top) {
            m.top.hwnd = nullptr;
            m.top.releaseTarget();
            if (m.sub.hwnd) { DestroyWindow(m.sub.hwnd); }
            m.chosen = nullptr;
            m.closed = nullptr;
            m.owner = nullptr;
            m.children.clear();
            m.subOf = -1;
        } else if (self == &m.sub) {
            m.sub.hwnd = nullptr;
            m.sub.releaseTarget();
            m.subOf = -1;
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

Color Mix(Color a, Color b, float t) {
    return { a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t };
}

bool Init(const wchar_t* mainClass) {
    g_mainClass = mainClass;
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &g_d2d))) return false;
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(&g_dw)))) return false;
    g_windows11 = DetectWindows11();
    LoadTheme();
    LoadTextScale();
    LoadTypeface();
    if (SUCCEEDED(g_dw->CreateTypography(&g_tnum))) g_tnum->AddFontFeature({ DWRITE_FONT_FEATURE_TAG_TABULAR_FIGURES, 1 });
    g_d2d->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                                                         D2D1_LINE_JOIN_ROUND), nullptr, 0, &g_round);
    // Unhinted greyscale text: the closest DirectWrite gets to how macOS draws type.
    ComPtr<IDWriteFactory3> f3;
    if (SUCCEEDED(g_dw->QueryInterface(IID_PPV_ARGS(&f3)))) {
        ComPtr<IDWriteRenderingParams3> p3;
        if (SUCCEEDED(f3->CreateCustomRenderingParams(1.8f, 0.5f, 0.5f, 0.0f, DWRITE_PIXEL_GEOMETRY_FLAT,
                DWRITE_RENDERING_MODE1_NATURAL_SYMMETRIC, DWRITE_GRID_FIT_MODE_DISABLED, &p3)))
            g_params = p3.Detach();
    }

    WNDCLASSEXW wc{ sizeof(wc) };
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = View::Proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(wc.hInstance, MAKEINTRESOURCEW(1));
    wc.hIconSm = wc.hIcon;
    wc.lpszClassName = L"FluxOMTView";
    RegisterClassExW(&wc);
    wc.lpszClassName = g_mainClass.c_str();     // the main window, found by a second instance
    RegisterClassExW(&wc);
    WNDCLASSEXW mc{ sizeof(mc) };
    mc.lpfnWndProc = MenuProc;
    mc.hInstance = wc.hInstance;
    mc.hCursor = wc.hCursor;
    mc.lpszClassName = L"FluxOMTMenu";
    RegisterClassExW(&mc);
    return true;
}

int Run() {
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return (int)msg.wParam;
}

void RepaintAll() {
    for (View* v : g_views) v->repaint();
}
int ModalDepth() { return g_modalDepth; }
bool MenuOpen() { return g_menu.top.hwnd != nullptr; }

bool ExcludeFromCapture(bool exclude) {
    g_affinity = exclude ? kWdaExclude : 0;
    bool ok = true;
    auto apply = [&](HWND h) {
        if (!h) return;
        if (!exclude) { SetWindowDisplayAffinity(h, WDA_NONE); return; }
        if (!SetWindowDisplayAffinity(h, kWdaExclude)) {
            ok = false;
            g_affinity = kWdaMonitor;
            SetWindowDisplayAffinity(h, kWdaMonitor);
        }
    };
    for (View* v : g_views) apply(v->hwnd());
    apply(g_menu.top.hwnd);
    apply(g_menu.sub.hwnd);
    return ok;
}

void FlushMouseInput(HWND hwnd) {
    MSG msg;
    while (PeekMessageW(&msg, hwnd, WM_MOUSEFIRST, WM_MOUSELAST, PM_REMOVE)) {}
}

// ------------------------------------------------------------------ canvas

void Canvas::fill(const Rect& r, Color c) { brush->SetColor(D(c)); rt->FillRectangle(D(r), brush); }
void Canvas::fillRound(const Rect& r, float radius, Color c) {
    brush->SetColor(D(c));
    rt->FillRoundedRectangle(D2D1::RoundedRect(D(r), radius, radius), brush);
}
void Canvas::strokeRound(const Rect& r, float radius, Color c, float width) {
    brush->SetColor(D(c));
    const float d = width * 0.5f;
    rt->DrawRoundedRectangle(D2D1::RoundedRect(D(r.inset(d)), radius, radius), brush, width);
}
void Canvas::circle(float cx, float cy, float radius, Color c) {
    brush->SetColor(D(c));
    rt->FillEllipse(D2D1::Ellipse({ cx, cy }, radius, radius), brush);
}
void Canvas::strokeCircle(float cx, float cy, float radius, Color c, float width) {
    brush->SetColor(D(c));
    rt->DrawEllipse(D2D1::Ellipse({ cx, cy }, radius, radius), brush, width);
}
void Canvas::line(float x0, float y0, float x1, float y1, Color c, float width) {
    brush->SetColor(D(c));
    rt->DrawLine({ x0, y0 }, { x1, y1 }, brush, width, g_round);
}
void Canvas::polyline(const D2D1_POINT_2F* pts, int count, Color c, float width) {
    brush->SetColor(D(c));
    for (int i = 0; i + 1 < count; i++) rt->DrawLine(pts[i], pts[i + 1], brush, width, g_round);
}
void Canvas::polygon(const D2D1_POINT_2F* pts, int count, Color c) {
    ComPtr<ID2D1PathGeometry> geo;
    ComPtr<ID2D1GeometrySink> sink;
    if (count < 3 || FAILED(g_d2d->CreatePathGeometry(&geo)) || FAILED(geo->Open(&sink))) return;
    sink->BeginFigure(pts[0], D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLines(pts + 1, (UINT32)count - 1);
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    sink->Close();
    brush->SetColor(D(c));
    rt->FillGeometry(geo.Get(), brush);
}
void Canvas::arc(float cx, float cy, float radius, float fromDeg, float toDeg, Color c, float width) {
    const float k = 3.14159265f / 180.0f;
    const D2D1_POINT_2F a = { cx + radius * std::cos(fromDeg * k), cy + radius * std::sin(fromDeg * k) };
    const D2D1_POINT_2F b = { cx + radius * std::cos(toDeg * k), cy + radius * std::sin(toDeg * k) };
    ComPtr<ID2D1PathGeometry> geo;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(g_d2d->CreatePathGeometry(&geo)) || FAILED(geo->Open(&sink))) return;
    sink->BeginFigure(a, D2D1_FIGURE_BEGIN_HOLLOW);
    sink->AddArc(D2D1::ArcSegment(b, D2D1::SizeF(radius, radius), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
    sink->EndFigure(D2D1_FIGURE_END_OPEN);
    sink->Close();
    brush->SetColor(D(c));
    rt->DrawGeometry(geo.Get(), brush, width, g_round);
}
void Canvas::clip(const Rect& r) { rt->PushAxisAlignedClip(D(r), D2D1_ANTIALIAS_MODE_ALIASED); }
void Canvas::unclip() { rt->PopAxisAlignedClip(); }

void Canvas::text(const std::wstring& s, const Rect& r, const Font& f, Color c, Align align, bool wrap) {
    if (s.empty() || r.w <= 0) return;
    ComPtr<IDWriteTextLayout> layout = Layout(s, f, r.w, r.h, wrap);
    if (!layout) return;
    layout->SetTextAlignment(align == Align::Left ? DWRITE_TEXT_ALIGNMENT_LEADING
                           : align == Align::Right ? DWRITE_TEXT_ALIGNMENT_TRAILING : DWRITE_TEXT_ALIGNMENT_CENTER);
    layout->SetParagraphAlignment(wrap ? DWRITE_PARAGRAPH_ALIGNMENT_NEAR : DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    if (!wrap) {
        const int key = (int)std::lround(f.size * 10.0f) | ((int)f.weight << 16);
        const DWRITE_TRIMMING trim = { DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
        layout->SetTrimming(&trim, g_ellipsis[key]);
    }
    brush->SetColor(D(c));
    rt->DrawTextLayout({ r.x, r.y }, layout.Get(), brush, D2D1_DRAW_TEXT_OPTIONS_NONE);
}

void Canvas::rich(const std::wstring& markup, const Rect& r, const Font& f, Color c) {
    ComPtr<IDWriteTextLayout> layout = RichLayout(markup, f, r.w);
    if (!layout) return;
    brush->SetColor(D(c));
    rt->DrawTextLayout({ r.x, r.y }, layout.Get(), brush, D2D1_DRAW_TEXT_OPTIONS_NONE);
}

float TextWidth(const std::wstring& s, const Font& f) {
    ComPtr<IDWriteTextLayout> layout = Layout(s, f, 8000.0f, 100.0f, false);
    DWRITE_TEXT_METRICS m{};
    return layout && SUCCEEDED(layout->GetMetrics(&m)) ? std::ceil(m.widthIncludingTrailingWhitespace) : 0.0f;
}
float TextHeight(const std::wstring& s, const Font& f, float width) {
    ComPtr<IDWriteTextLayout> layout = Layout(s, f, width, 4000.0f, true);
    DWRITE_TEXT_METRICS m{};
    return layout && SUCCEEDED(layout->GetMetrics(&m)) ? std::ceil(m.height) : 0.0f;
}
float RichHeight(const std::wstring& markup, const Font& f, float width) {
    ComPtr<IDWriteTextLayout> layout = RichLayout(markup, f, width);
    DWRITE_TEXT_METRICS m{};
    return layout && SUCCEEDED(layout->GetMetrics(&m)) ? std::ceil(m.height) : 0.0f;
}
std::wstring Escape(const std::wstring& text) {
    std::wstring out = text;
    std::replace(out.begin(), out.end(), L'<', kLiteralLt);
    return out;
}
std::wstring StripMarkup(const std::wstring& markup) {
    std::wstring out;
    for (size_t i = 0; i < markup.size(); i++) {
        if (markup[i] == L'<') { const size_t end = markup.find(L'>', i); if (end != std::wstring::npos) { i = end; continue; } }
        out += markup[i] == kLiteralLt ? L'<' : markup[i];
    }
    return out;
}

void DrawAppIcon(Canvas& c, const Rect& r) {
    c.fillRound(r, r.w * 0.22f, Rgb(23, 27, 36));
    const float cx = r.x + r.w * 0.30f, cy = r.cy();
    const Color mark = Rgb(96, 156, 255);
    c.circle(cx, cy, r.w * 0.085f, mark);
    for (float radius : { 0.22f, 0.36f, 0.50f })
        c.arc(cx, cy, r.w * radius, -46.0f, 46.0f, mark, r.w * 0.075f);
}

// ------------------------------------------------------------------ controls

void Control::repaint() { if (view) view->repaint({ r.x - 6, r.y - 6, r.w + 12, r.h + 12 }); }
DWORD Control::accState() const {
    DWORD s = 0;
    if (!visible) s |= STATE_SYSTEM_INVISIBLE;
    if (!enabled) s |= STATE_SYSTEM_UNAVAILABLE;
    else if (focusable()) s |= STATE_SYSTEM_FOCUSABLE;
    if (focused) s |= STATE_SYSTEM_FOCUSED;
    if (pressed) s |= STATE_SYSTEM_PRESSED;
    return s;
}

void Label::paint(Canvas& c) {
    const Color ink = !enabled ? T.tertiary : secondary ? T.secondary : T.text;
    c.text(text, r, font, ink, align, wrap);
}

void Panel::paint(Canvas& c) {
    c.fillRound(r, 10, T.group);
    c.strokeRound(r, 10, T.groupBorder);
    for (float y : separators) c.fill({ r.x + 14, y, r.w - 28, 1 }, T.separator);
    for (const Rect& rule : rules) c.fill(rule, T.separator);
}

int PopUp::find(const std::wstring& value) const {
    for (size_t i = 0; i < data.size(); i++)
        if (data[i] == value) return (int)i;
    return -1;
}
void PopUp::select(int index) {
    current = index;
    fit();
    if (view) view->repaint();      // the control changes width: neighbours move too
}
std::wstring PopUp::label() const {
    if (current < 0 || current >= (int)items.size()) return L"—";
    return current < (int)captions.size() && !captions[current].empty() ? captions[current] : items[current];
}
void PopUp::fit() {
    const float w = std::min(TextWidth(label(), Font{}), maxText) + 34.0f;
    const bool moved = std::fabs(w - r.w) > 0.5f;
    r.x = right - w;
    r.w = w;
    r.h = 24.0f;
    if (moved && resized) resized();
}
void PopUp::paint(Canvas& c) {
    if (enabled && (hovered || open)) c.fillRound(r, 6, T.hover);
    c.text(label(), { r.x + 8, r.y, r.w - 32, r.h }, Font{}, enabled ? T.text : T.tertiary, Align::Right);
    const float cx = r.right() - 13.0f, cy = r.cy();
    const Color ink = enabled ? T.secondary : T.tertiary;
    const D2D1_POINT_2F up[3] = { { cx - 3.2f, cy - 2.2f }, { cx, cy - 5.2f }, { cx + 3.2f, cy - 2.2f } };
    const D2D1_POINT_2F down[3] = { { cx - 3.2f, cy + 2.2f }, { cx, cy + 5.2f }, { cx + 3.2f, cy + 2.2f } };
    c.polyline(up, 3, ink, 1.4f);
    c.polyline(down, 3, ink, 1.4f);
}
namespace {
void OpenMenu(View* owner, const Rect& anchor, bool atPoint, const std::vector<MenuEntry>& entries, int current,
              std::function<void(int)> chosen, std::function<void()> closed);
}
void PopUp::openMenu() {
    if (refresh) refresh();
    if (items.empty() || !view) return;
    open = true;
    repaint();
    auto chosen = [this](int i) { select(i); if (activated) activated(i); if (view) view->notifyFocus(); };
    auto closed = [this] { open = false; repaint(); };
    bool grouped = false;
    for (const auto& g : groups) if (!g.empty()) { grouped = true; break; }
    if (!grouped) { ShowMenu(view, r, items, current, chosen, closed); return; }
    // entries in submenus: the plain ones first, then a separator and one submenu per group
    std::vector<MenuEntry> entries;
    std::vector<std::wstring> order;
    for (size_t i = 0; i < items.size(); i++) {
        const std::wstring g = i < groups.size() ? groups[i] : L"";
        MenuEntry e{ items[i], (int)i == current };
        e.id = (int)i;
        if (g.empty()) { entries.push_back(std::move(e)); continue; }
        if (std::find(order.begin(), order.end(), g) == order.end()) order.push_back(g);
    }
    if (!order.empty()) entries.push_back({ L"", false, true, true });
    for (const auto& g : order) {
        MenuEntry sub{ g };
        for (size_t i = 0; i < items.size(); i++) {
            if (i >= groups.size() || groups[i] != g) continue;
            MenuEntry e{ items[i], (int)i == current };
            e.id = (int)i;
            sub.checked = sub.checked || (int)i == current;
            sub.children.push_back(std::move(e));
        }
        entries.push_back(std::move(sub));
    }
    OpenMenu(view, r, false, entries, -1, chosen, closed);
}
bool PopUp::key(WPARAM vk, bool, bool) {
    if (vk == VK_DOWN || vk == VK_UP) { openMenu(); return true; }
    return false;
}

void Switch::paint(Canvas& c) {
    const float fade = enabled ? 1.0f : 0.45f;
    const Color off = T.highContrast ? T.track : T.dark ? Rgb(255, 255, 255, 50) : Rgb(0, 0, 0, 40);
    c.fillRound(r, r.h * 0.5f, Fade(Mix(off, T.accent, t), fade));
    if (T.highContrast) c.strokeRound(r, r.h * 0.5f, T.text);
    const float knob = r.h - 4.0f, x = r.x + 2.0f + knob * 0.5f + t * (r.w - knob - 4.0f);
    c.circle(x, r.cy() + 0.6f, knob * 0.5f, Rgb(0, 0, 0, 40));
    c.circle(x, r.cy(), knob * 0.5f, Fade(T.highContrast ? T.knob : Rgb(255, 255, 255), enabled ? 1.0f : 0.7f));
}
void Switch::activate() {
    on = !on;
    if (view) { view->animate(); view->notifyFocus(); }
    if (toggled) toggled(on);
}
bool Switch::tick() {
    const float target = on ? 1.0f : 0.0f;
    if (std::fabs(target - t) < 0.02f) { if (t != target) { t = target; repaint(); } return false; }
    t += (target - t) * 0.38f;
    repaint();
    return true;
}
DWORD Switch::accState() const { return Control::accState() | (on ? STATE_SYSTEM_CHECKED : 0); }

void CheckBox::paint(Canvas& c) {
    const Rect box = { r.x + 1, r.cy() - 7, 14, 14 };
    if (on) {
        c.fillRound(box, 3.5f, T.accent);
        const D2D1_POINT_2F tick[3] = { { box.x + 3.2f, box.y + 7.2f }, { box.x + 5.8f, box.y + 9.8f }, { box.x + 10.8f, box.y + 3.8f } };
        c.polyline(tick, 3, T.onAccent, 1.7f);
    } else {
        c.fillRound(box, 3.5f, T.field);
        c.strokeRound(box, 3.5f, T.fieldBorder);
    }
    c.text(text, { r.x + 22, r.y, r.w - 22, r.h }, Font{}, T.text);
}
DWORD CheckBox::accState() const { return Control::accState() | (on ? STATE_SYSTEM_CHECKED : 0); }

void Slider::set(int v) {
    v = std::clamp(v, 0, max);
    if (v == value) return;
    value = v;
    repaint();
    if (changed) changed(v);
}
void Slider::moveTo(float x) {
    const float knob = 18.0f;
    int v = (int)std::lround((x - r.x - knob * 0.5f) / std::max(1.0f, r.w - knob) * max);
    if (snap >= 0 && std::abs(v - snap) <= max / 150) v = snap;
    set(v);
}
Rect Slider::focusRect() const {
    const float knob = 18.0f, x = r.x + knob * 0.5f + (r.w - knob) * (float)value / (float)max;
    return { x - 9.0f, r.cy() - 9.0f, 18.0f, 18.0f };
}
void Slider::wheel(int delta) {
    // a mouse notch is 120; a touchpad sends many small deltas: add them up
    wheelRest += delta;
    const int steps = wheelRest / 120;
    if (!steps) return;
    wheelRest -= steps * 120;
    set(value + steps * 10);
    if (released) released();
}
bool Slider::key(WPARAM vk, bool ctrl, bool) {
    int v = value;
    const int fine = std::max(1, max / 120), coarse = std::max(1, max / 20);
    switch (vk) {
    case VK_LEFT: case VK_DOWN: v -= ctrl ? 1 : fine; break;
    case VK_RIGHT: case VK_UP: v += ctrl ? 1 : fine; break;
    case VK_PRIOR: v += coarse; break;
    case VK_NEXT: v -= coarse; break;
    case VK_HOME: v = 0; break;
    case VK_END: v = max; break;
    case VK_BACK: case VK_DELETE: if (snap >= 0) v = snap; break;
    default: return false;
    }
    set(v);
    if (released) released();
    if (view) view->notifyFocus();
    return true;
}
void Slider::paint(Canvas& c) {
    const float knob = 18.0f, radius = knob * 0.5f, cy = r.cy();
    const float x = r.x + radius + (r.w - knob) * (float)value / (float)max;
    c.fillRound({ r.x, cy - 2, r.w, 4 }, 2, T.track);
    c.fillRound({ r.x, cy - 2, x - r.x, 4 }, 2, enabled ? T.accent : T.tertiary);
    c.circle(x, cy + 0.8f, radius, Rgb(0, 0, 0, T.dark ? 90 : 45));
    c.circle(x, cy, radius, enabled ? T.knob : (T.dark ? Rgb(120, 120, 120) : Rgb(230, 230, 230)));
    if (!T.dark || T.highContrast) c.strokeCircle(x, cy, radius, T.highContrast ? T.text : Rgb(0, 0, 0, 30), T.highContrast ? 1.0f : 0.5f);
}

float Button::naturalWidth() const { return std::max(minWidth, TextWidth(text, Font{ 13.0f, Weight::Medium }) + 32.0f); }
void Button::paint(Canvas& c) {
    const float fade = enabled ? 1.0f : 0.4f;
    Color fillColor = kind == Primary ? T.accent : kind == Destructive ? T.red : T.control;
    if (pressed) fillColor = kind == Secondary && T.dark && !T.highContrast ? Rgb(255, 255, 255, 56) : Mix(fillColor, Rgb(0, 0, 0), 0.12f);
    else if (hovered && enabled) fillColor = kind == Secondary && T.dark && !T.highContrast ? Rgb(255, 255, 255, 46) : Mix(fillColor, Rgb(255, 255, 255), 0.08f);
    c.fillRound(r, 6, Fade(fillColor, fade));
    if (kind == Secondary || T.highContrast) c.strokeRound(r, 6, Fade(T.controlBorder, fade));
    const Color ink = kind == Secondary ? (T.highContrast ? Sys(COLOR_BTNTEXT) : T.text) : kind == Primary ? T.onAccent : Rgb(255, 255, 255);
    c.text(text, r, Font{ 13.0f, Weight::Medium }, Fade(ink, fade), Align::Center);
}

void MuteButton::paint(Canvas& c) {
    const float fade = enabled ? 1.0f : 0.4f;
    const Color idle = hovered && enabled ? (T.dark ? Rgb(255, 255, 255, 46) : Rgb(0, 0, 0, 22)) : (T.dark ? T.control : Rgb(0, 0, 0, 14));
    c.fillRound(r, 6, Fade(on ? T.red : idle, fade));
    if (T.highContrast) c.strokeRound(r, 6, T.text);
    const Color ink = Fade(on ? Rgb(255, 255, 255) : T.text, fade);
    const float ox = r.x + (on ? 7.5f : 8.0f), cy = r.cy();
    const D2D1_POINT_2F body[6] = { { ox, cy - 2.4f }, { ox + 2.6f, cy - 2.4f }, { ox + 6.2f, cy - 5.6f },
                                    { ox + 6.2f, cy + 5.6f }, { ox + 2.6f, cy + 2.4f }, { ox, cy + 2.4f } };
    c.polygon(body, 6, ink);
    if (on) {
        c.line(ox + 9.2f, cy - 2.8f, ox + 14.8f, cy + 2.8f, ink, 1.4f);
        c.line(ox + 14.8f, cy - 2.8f, ox + 9.2f, cy + 2.8f, ink, 1.4f);
    } else {
        c.arc(ox + 6.0f, cy, 3.6f, -50.0f, 50.0f, ink, 1.4f);
        c.arc(ox + 6.0f, cy, 6.8f, -50.0f, 50.0f, ink, 1.4f);
    }
}
void MuteButton::activate() {
    on = !on;
    repaint();
    if (view) view->notifyFocus();
    if (toggled) toggled(on);
}
DWORD MuteButton::accState() const { return Control::accState() | (on ? STATE_SYSTEM_CHECKED : 0); }

// ---- text field

size_t TextField::prevStop(size_t i) const {
    if (i == 0) return 0;
    i--;
    if (i > 0 && IS_LOW_SURROGATE(text_[i]) && IS_HIGH_SURROGATE(text_[i - 1])) i--;
    return i;
}
size_t TextField::nextStop(size_t i) const {
    if (i >= text_.size()) return text_.size();
    i++;
    if (i < text_.size() && IS_LOW_SURROGATE(text_[i]) && IS_HIGH_SURROGATE(text_[i - 1])) i++;
    return i;
}
void TextField::setText(const std::wstring& s) {
    text_ = s;
    if (text_.size() > maxLength) {
        size_t n = maxLength;
        if (n > 0 && IS_HIGH_SURROGATE(text_[n - 1])) n--;
        text_.resize(n);
    }
    caret_ = anchor_ = std::min(caret_, text_.size());
    if (!focused) original_ = text_;
    repaint();
}
float TextField::offsetOf(size_t index) const {
    ComPtr<IDWriteTextLayout> layout = Layout(text_, font, 8000.0f, r.h, false);
    FLOAT x = 0, y = 0;
    DWRITE_HIT_TEST_METRICS m{};
    if (layout) layout->HitTestTextPosition((UINT32)std::min(index, text_.size()), FALSE, &x, &y, &m);
    return x;
}
size_t TextField::indexAt(float x) const {
    ComPtr<IDWriteTextLayout> layout = Layout(text_, font, 8000.0f, r.h, false);
    BOOL trailing = FALSE, inside = FALSE;
    DWRITE_HIT_TEST_METRICS m{};
    if (!layout || FAILED(layout->HitTestPoint(x, 4.0f, &trailing, &inside, &m))) return text_.size();
    return std::min(text_.size(), (size_t)m.textPosition + (trailing ? m.length : 0));
}
float TextField::originX() const {
    if (alignRight) return r.right() - 7.0f - TextWidth(text_, font);
    return r.x + 7.0f - scroll_;
}
float TextField::caretX() const { return originX() + offsetOf(caret_); }
void TextField::paint(Canvas& c) {
    const float fade = enabled ? 1.0f : 0.5f;
    c.fillRound(r, 6, Fade(T.field, fade));
    c.strokeRound(r, 6, Fade(T.fieldBorder, fade));
    // keep the caret in view
    const float room = r.w - 14.0f, cx = offsetOf(caret_);
    if (!alignRight) {
        if (!focused) scroll_ = 0;
        else if (cx - scroll_ > room) scroll_ = cx - room;
        else if (cx - scroll_ < 0) scroll_ = cx;
    }
    const float ox = originX();
    c.clip({ r.x + 5, r.y, r.w - 10, r.h });
    if (focused && caret_ != anchor_) {
        const float a = offsetOf(std::min(caret_, anchor_)), b = offsetOf(std::max(caret_, anchor_));
        c.fill({ ox + a, r.y + 3, b - a, r.h - 6 }, Fade(T.accent, 0.45f));
    }
    c.text(text_, { ox, r.y, 8000.0f, r.h }, font, enabled ? T.text : T.tertiary);
    if (focused && caretOn) c.fill({ std::round(ox + cx), r.y + 4, 1, r.h - 8 }, T.text);
    c.unclip();
}
void TextField::press(float x, float) {
    caret_ = anchor_ = indexAt(x - originX());
    caretOn = true;
    repaint();
}
void TextField::drag(float x, float) {
    caret_ = indexAt(x - originX());
    repaint();
}
void TextField::doubleClick(float, float) {
    anchor_ = 0;
    caret_ = text_.size();
    repaint();
}
void TextField::eraseSelection() {
    if (caret_ == anchor_) return;
    const size_t a = std::min(caret_, anchor_), b = std::max(caret_, anchor_);
    text_.erase(a, b - a);
    caret_ = anchor_ = a;
}
void TextField::insert(const std::wstring& s) {
    eraseSelection();
    std::wstring clean;
    for (wchar_t ch : s)
        if (ch >= 32 && ch != 127 && (!numeric || (ch >= L'0' && ch <= L'9'))) clean += ch;
    if (text_.size() + clean.size() > maxLength) {
        size_t room = maxLength > text_.size() ? maxLength - text_.size() : 0;
        if (room > 0 && room < clean.size() && IS_HIGH_SURROGATE(clean[room - 1])) room--;     // never half a character
        clean.resize(std::min(room, clean.size()));
    }
    text_.insert(caret_, clean);
    caret_ = anchor_ = caret_ + clean.size();
}
bool TextField::key(WPARAM vk, bool ctrl, bool shift) {
    auto moveTo = [&](size_t pos) { caret_ = pos; if (!shift) anchor_ = pos; };
    switch (vk) {
    case VK_LEFT:  moveTo(caret_ != anchor_ && !shift ? std::min(caret_, anchor_) : prevStop(caret_)); break;
    case VK_RIGHT: moveTo(caret_ != anchor_ && !shift ? std::max(caret_, anchor_) : nextStop(caret_)); break;
    case VK_HOME:  moveTo(0); break;
    case VK_END:   moveTo(text_.size()); break;
    case VK_BACK:
        if (caret_ == anchor_ && caret_ > 0) anchor_ = prevStop(caret_);
        eraseSelection();
        break;
    case VK_DELETE:
        if (caret_ == anchor_ && caret_ < text_.size()) anchor_ = nextStop(caret_);
        eraseSelection();
        break;
    case VK_RETURN:
        if (view) view->setFocus(nullptr);      // commits
        return true;
    case VK_ESCAPE:
        text_ = original_;                      // Escape abandons the edit
        caret_ = anchor_ = text_.size();
        if (view) view->setFocus(nullptr);
        return true;
    case 'A':
        if (!ctrl) return false;
        anchor_ = 0; caret_ = text_.size();
        break;
    case 'C':
    case 'X':
        if (!ctrl) return false;
        if (caret_ != anchor_ && view) {
            const size_t a = std::min(caret_, anchor_), n = std::max(caret_, anchor_) - a;
            // allocate first: a failed allocation must not wipe what the user had copied before
            HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, (n + 1) * sizeof(wchar_t));
            if (mem) {
                wchar_t* p = static_cast<wchar_t*>(GlobalLock(mem));
                std::copy_n(text_.data() + a, n, p);
                p[n] = 0;
                GlobalUnlock(mem);
                if (OpenClipboard(view->hwnd())) {
                    EmptyClipboard();
                    if (!SetClipboardData(CF_UNICODETEXT, mem)) GlobalFree(mem);
                    CloseClipboard();
                    if (vk == 'X') eraseSelection();
                } else {
                    GlobalFree(mem);
                }
            }
        }
        break;
    case 'V':
        if (!ctrl) return false;
        if (view && OpenClipboard(view->hwnd())) {
            if (HANDLE mem = GetClipboardData(CF_UNICODETEXT)) {
                const size_t bytes = GlobalSize(mem);
                if (const wchar_t* p = static_cast<const wchar_t*>(GlobalLock(mem))) {
                    insert(std::wstring(p, wcsnlen(p, bytes / sizeof(wchar_t))));
                    GlobalUnlock(mem);
                }
            }
            CloseClipboard();
        }
        break;
    default: return false;
    }
    caretOn = true;
    repaint();
    return true;
}
void TextField::character(wchar_t ch) {
    if (ch < 32 || ch == 127) return;
    insert(std::wstring(1, ch));
    caretOn = true;
    repaint();
}
void TextField::focusChanged() {
    if (!focused) {
        caret_ = anchor_ = std::min(caret_, text_.size());
        original_ = text_;
        if (committed) committed();
    } else {
        original_ = text_;
        caretOn = true;
    }
}

// ------------------------------------------------------------------ view

View::View(View* owner, const std::wstring& titleText, float width, float height, bool mainWindow)
    : title(titleText), owner_(owner), main_(mainWindow), w_(width), h_(height) {
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN | (main_ ? WS_MINIMIZEBOX : 0);
    hwnd_ = CreateWindowExW(0, main_ ? g_mainClass.c_str() : L"FluxOMTView", title.empty() ? L"FluxOMT" : title.c_str(), style,
                            CW_USEDEFAULT, CW_USEDEFAULT, 400, 300, owner ? owner->hwnd_ : nullptr, nullptr,
                            GetModuleHandleW(nullptr), this);
    g_views.push_back(this);
    SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    chrome();
    applyScale(nullptr);
    if (owner_) placeOverOwner();
}

View::~View() {
    if (g_menu.owner == this) CloseMenu();
    g_views.erase(std::remove(g_views.begin(), g_views.end(), this), g_views.end());
    discardTarget();
    if (acc_) { DisconnectViewAccessible(acc_); acc_ = nullptr; }
    if (hwnd_) {
        SetWindowLongPtrW(hwnd_, GWLP_USERDATA, 0);
        DestroyWindow(hwnd_);
    }
}

Label* View::label(const std::wstring& text, const Rect& r, const Font& f, bool secondary, Align align) {
    auto* l = add(new Label);
    l->text = text; l->r = r; l->font = f; l->secondary = secondary; l->align = align;
    return l;
}
Panel* View::panel(const Rect& r) {
    auto* p = add(new Panel);
    p->r = r;
    return p;
}

void View::chrome() { ApplyChrome(hwnd_, 2 /* DWMWCP_ROUND */); }
void View::show(int cmd) { ShowWindow(hwnd_, cmd); UpdateWindow(hwnd_); }
void View::repaint() {
    if (!hwnd_) return;
    onVisualChange();       // for what is not drawn by paint() (a renderer of its own)
    InvalidateRect(hwnd_, nullptr, FALSE);
}
bool View::normalPlacement(RECT& rect, bool& maximised) const {
    WINDOWPLACEMENT wp{ sizeof(wp) };
    if (fullScreen_) wp = restore_;
    else if (!hwnd_ || !GetWindowPlacement(hwnd_, &wp)) return false;
    rect = wp.rcNormalPosition;
    maximised = wp.showCmd == SW_SHOWMAXIMIZED || (wp.showCmd == SW_SHOWMINIMIZED && (wp.flags & WPF_RESTORETOMAXIMIZED));
    return true;
}
void View::repaint(const Rect& area) {
    if (!hwnd_) return;
    const RECT rc = { (LONG)std::floor(area.x * scale_), (LONG)std::floor(area.y * scale_),
                      (LONG)std::ceil(area.right() * scale_), (LONG)std::ceil(area.bottom() * scale_) };
    InvalidateRect(hwnd_, &rc, FALSE);
}
void View::setTimer(UINT_PTR id, UINT ms) { SetTimer(hwnd_, id, ms, nullptr); }
void View::animate() { SetTimer(hwnd_, kAnimTimer, 16, nullptr); }
void View::close() { PostMessageW(hwnd_, WM_CLOSE, 0, 0); }

// Scale = monitor DPI x Windows text size, reduced if the window would not fit the monitor.
void View::applyScale(const RECT* suggested) {
    RECT wr;
    GetWindowRect(hwnd_, &wr);
    if (resizable_) {
        // the user sets the size: only the scale follows the monitor, the content is laid out again
        scale_ = std::max(0.5f, GetDpiForWindow(hwnd_) / 96.0f * g_textScale);
        discardTarget();
        if (suggested) SetWindowPos(hwnd_, nullptr, suggested->left, suggested->top, suggested->right - suggested->left,
                                    suggested->bottom - suggested->top, SWP_NOZORDER | SWP_NOACTIVATE);
        RECT rc;
        GetClientRect(hwnd_, &rc);
        w_ = rc.right / scale_; h_ = rc.bottom / scale_;
        onResize();
        repaint();
        return;
    }
    const RECT work = WorkAreaOf(hwnd_, suggested);
    const float dpi = GetDpiForWindow(hwnd_) / 96.0f;
    const float fit = std::min((work.right - work.left - 16) / w_, (work.bottom - work.top - 16) / h_);
    scale_ = std::max(0.5f, std::min(dpi * g_textScale, fit));
    const int pw = (int)std::lround(w_ * scale_), ph = (int)std::lround(h_ * scale_);
    int x = suggested ? suggested->left : wr.left, y = suggested ? suggested->top : wr.top;
    x = std::clamp<int>(x, work.left, std::max<int>(work.left, work.right - pw));
    y = std::clamp<int>(y, work.top, std::max<int>(work.top, work.bottom - ph));
    discardTarget();
    SetWindowPos(hwnd_, nullptr, x, y, pw, ph, SWP_NOZORDER | SWP_NOACTIVATE);
    repaint();
}

// Centred over the owner (its normal position when it is minimised), kept on its monitor.
void View::placeOverOwner() {
    if (!owner_ || !owner_->hwnd_) return;
    RECT o;
    WINDOWPLACEMENT wp{ sizeof(wp) };
    if (IsIconic(owner_->hwnd_) && GetWindowPlacement(owner_->hwnd_, &wp)) o = wp.rcNormalPosition;
    else GetWindowRect(owner_->hwnd_, &o);
    RECT me;
    GetWindowRect(hwnd_, &me);
    const int w = me.right - me.left, h = me.bottom - me.top;
    const RECT work = WorkAreaOf(hwnd_, &o);
    int x = o.left + ((o.right - o.left) - w) / 2, y = o.top + ((o.bottom - o.top) - h) / 3;
    x = std::clamp<int>(x, work.left, std::max<int>(work.left, work.right - w));
    y = std::clamp<int>(y, work.top, std::max<int>(work.top, work.bottom - h));
    SetWindowPos(hwnd_, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

void View::resize(float width, float height) {
    w_ = width; h_ = height;
    if (resizable_) {
        const int pw = (int)std::lround(width * scale_), ph = (int)std::lround(height * scale_);
        SetWindowPos(hwnd_, nullptr, 0, 0, pw, ph, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        return;
    }
    applyScale(nullptr);
    if (owner_) placeOverOwner();
}

void View::setResizable(float minWidth, float minHeight) {
    resizable_ = true;
    minW_ = minWidth; minH_ = minHeight;
    SetWindowLongPtrW(hwnd_, GWL_STYLE, GetWindowLongPtrW(hwnd_, GWL_STYLE) | WS_THICKFRAME | WS_MAXIMIZEBOX);
    SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    applyScale(nullptr);
}

void View::setFullScreen(bool on) {
    if (on == fullScreen_) return;
    const LONG_PTR frame = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX;
    if (on) {
        GetWindowPlacement(hwnd_, &restore_);
        MONITORINFO mi{ sizeof(mi) };
        GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST), &mi);
        fullScreen_ = true;
        SetWindowLongPtrW(hwnd_, GWL_STYLE, (GetWindowLongPtrW(hwnd_, GWL_STYLE) & ~frame) | WS_POPUP);
        const int corner = 1;   // DWMWCP_DONOTROUND
        DwmSetWindowAttribute(hwnd_, 33, &corner, sizeof(corner));
        SetWindowPos(hwnd_, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
    } else {
        fullScreen_ = false;
        LONG_PTR style = (GetWindowLongPtrW(hwnd_, GWL_STYLE) & ~WS_POPUP) | WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU |
                         (main_ ? WS_MINIMIZEBOX : 0) | (resizable_ ? WS_THICKFRAME | WS_MAXIMIZEBOX : 0);
        SetWindowLongPtrW(hwnd_, GWL_STYLE, style);
        chrome();
        SetWindowPlacement(hwnd_, &restore_);
        SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
    }
    repaint();
}

void View::notifyFocus() {
    const LONG id = focus_ ? AccessibleChildId(this, focus_) : CHILDID_SELF;
    if (id || !focus_) NotifyWinEvent(EVENT_OBJECT_FOCUS, hwnd_, OBJID_CLIENT, focus_ ? id : CHILDID_SELF);
    if (focus_ && id) NotifyWinEvent(EVENT_OBJECT_VALUECHANGE, hwnd_, OBJID_CLIENT, id);
}

void View::setFocus(Control* c, bool fromKeyboard) {
    keyboardFocus_ = fromKeyboard || (c && c->wantsTextInput());
    if (c == focus_) { repaint(); return; }
    Control* old = focus_;
    focus_ = c;
    if (old) { old->focused = false; old->focusChanged(); old->repaint(); }
    if (focus_) {
        focus_->focused = true;
        focus_->focusChanged();
        if (focus_->wantsTextInput()) SetTimer(hwnd_, kBlinkTimer, 530, nullptr);
        else KillTimer(hwnd_, kBlinkTimer);
        placeImeWindow();
    } else {
        KillTimer(hwnd_, kBlinkTimer);
    }
    repaint();
    if (GetFocus() == hwnd_) notifyFocus();
}

void View::moveFocus(bool backwards) {
    std::vector<Control*> order;
    for (auto& c : controls_)
        if (c->visible && c->enabled && c->focusable()) order.push_back(c.get());
    if (order.empty()) return;
    auto it = std::find(order.begin(), order.end(), focus_);
    int i = it == order.end() ? (backwards ? 0 : -1) : (int)(it - order.begin());
    i = (i + (backwards ? -1 : 1) + (int)order.size()) % (int)order.size();
    setFocus(order[i], true);
}

// Candidate window of input methods (Japanese, Chinese...) next to the caret.
void View::placeImeWindow() {
    auto* field = dynamic_cast<TextField*>(focus_);
    if (!field) return;
    if (HIMC imc = ImmGetContext(hwnd_)) {
        COMPOSITIONFORM cf{};
        cf.dwStyle = CFS_POINT;
        cf.ptCurrentPos = { (LONG)std::lround(field->caretX() * scale_), (LONG)std::lround((field->r.y + 3) * scale_) };
        ImmSetCompositionWindow(imc, &cf);
        ImmReleaseContext(hwnd_, imc);
    }
}

int View::runModal() {
    modal_ = true;
    modalDone_ = false;
    g_modalDepth++;
    CloseMenu();
    // an owned window is hidden while its owner is minimised: bring the owner back first
    if (owner_ && IsIconic(owner_->hwnd_)) ShowWindow(owner_->hwnd_, SW_RESTORE);
    const bool ownerWasEnabled = owner_ && IsWindowEnabled(owner_->hwnd_);
    if (owner_) EnableWindow(owner_->hwnd_, FALSE);
    placeOverOwner();
    show();
    SetForegroundWindow(hwnd_);
    MSG msg;
    while (!modalDone_) {
        const BOOL got = GetMessageW(&msg, nullptr, 0, 0);
        if (got <= 0) { PostQuitMessage((int)msg.wParam); break; }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    // re-enable the owner only if it was enabled before: with nested dialogs, the outer one
    // keeps it disabled until it closes too
    if (owner_ && ownerWasEnabled) {
        EnableWindow(owner_->hwnd_, TRUE);
        SetForegroundWindow(owner_->hwnd_);
    }
    ShowWindow(hwnd_, SW_HIDE);
    g_modalDepth--;
    modal_ = false;
    return modalCode_;
}
void View::endModal(int code) {
    modalCode_ = code;
    modalDone_ = true;
}

void View::discardTarget() {
    if (brush_) { brush_->Release(); brush_ = nullptr; }
    if (rt_) { rt_->Release(); rt_ = nullptr; }
}

Control* View::at(float x, float y) const {
    for (auto it = controls_.rbegin(); it != controls_.rend(); ++it) {
        Control* c = it->get();
        if (c->visible && c->enabled && c->interactive() && c->hitRect().contains(x, y)) return c;
    }
    return nullptr;
}

int View::lightAt(float x, float y) const {
    for (int i = 0; i < 3; i++) {
        const float cx = 20.0f + i * 20.0f, cy = kBar * 0.5f;
        if (std::fabs(x - cx) <= 9.0f && std::fabs(y - cy) <= 9.0f) return i;
    }
    return -1;
}

// Redraws the given areas, each on its own: two meters far apart do not drag everything between
// them into the redraw.
void View::paint(std::vector<Rect> areas) {
    if (!rt_) {
        rt_ = MakeTarget(hwnd_, scale_, &brush_);
        areas.assign(1, Rect{ 0, 0, w_, h_ });      // a new target starts empty
    }
    if (!rt_) return;
    Canvas c{ rt_, brush_ };
    rt_->BeginDraw();
    for (const Rect& dirty : areas) {
    auto touches = [&](const Rect& r) {
        return r.x - 8 < dirty.right() && r.right() + 8 > dirty.x && r.y - 8 < dirty.bottom() && r.bottom() + 8 > dirty.y;
    };
    c.clip(dirty);
    rt_->Clear(D(T.window));
    if (bar() && dirty.y < kBar) {
        // window buttons: close, minimise, zoom (zoom only for a resizable window)
        static const Color fills[3] = { Rgb(0xFF, 0x5F, 0x57), Rgb(0xFE, 0xBC, 0x2E), Rgb(0x28, 0xC8, 0x40) };
        static const Color rims[3] = { Rgb(0xE0, 0x44, 0x3E), Rgb(0xDE, 0xA1, 0x23), Rgb(0x1A, 0xAB, 0x29) };
        const Color idle = T.dark ? Rgb(255, 255, 255, 46) : Rgb(0, 0, 0, 36);
        for (int i = 0; i < 3; i++) {
            const float cx = 20.0f + i * 20.0f, cy = kBar * 0.5f;
            const bool usable = i == 0 || (i == 1 && main_) || (i == 2 && resizable_);
            const bool lit = usable && (active_ || hoverLights_);
            c.circle(cx, cy, 6.0f, lit ? fills[i] : idle);
            if (lit) c.strokeCircle(cx, cy, 5.75f, rims[i], 0.5f);
            if (lit && hoverLights_) {
                const Color glyph = Rgb(0, 0, 0, 150);
                if (i == 0) { c.line(cx - 2.6f, cy - 2.6f, cx + 2.6f, cy + 2.6f, glyph, 1.2f); c.line(cx + 2.6f, cy - 2.6f, cx - 2.6f, cy + 2.6f, glyph, 1.2f); }
                else if (i == 1) c.line(cx - 3.2f, cy, cx + 3.2f, cy, glyph, 1.2f);
                else {
                    // zoom: two small triangles pointing apart
                    const D2D1_POINT_2F a[3] = { { cx - 3.0f, cy - 3.0f }, { cx + 1.2f, cy - 3.0f }, { cx - 3.0f, cy + 1.2f } };
                    const D2D1_POINT_2F b[3] = { { cx + 3.0f, cy + 3.0f }, { cx - 1.2f, cy + 3.0f }, { cx + 3.0f, cy - 1.2f } };
                    c.polygon(a, 3, glyph);
                    c.polygon(b, 3, glyph);
                }
            }
        }
        if (showTitle) c.text(title, { 80, 0, w_ - 160, kBar }, Font{ 13.0f, Weight::Semibold }, active_ ? T.text : T.secondary, Align::Center);
    }

    for (auto& ctl : controls_)
        if (ctl->visible && touches(ctl->r)) ctl->paint(c);

    // keyboard focus ring, as on macOS: only when the keyboard is being used
    if (focus_ && focus_->visible && keyboardFocus_ && active_) {
        const Rect f = focus_->focusRect();
        c.strokeRound({ f.x - 3.5f, f.y - 3.5f, f.w + 7.0f, f.h + 7.0f }, focus_->focusRadius() + 3.5f,
                      Fade(T.accent, T.highContrast ? 1.0f : 0.55f), 3.0f);
    }
    if (!g_windows11) c.strokeRound({ 0, 0, w_, h_ }, 0, Fade(Rgb(GetRValue(T.windowBorder), GetGValue(T.windowBorder), GetBValue(T.windowBorder)), 1.0f));

    c.unclip();
    }
    if (rt_->EndDraw() == D2DERR_RECREATE_TARGET) { discardTarget(); repaint(); }
}

LRESULT CALLBACK View::Proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        auto* self = static_cast<View*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        self->hwnd_ = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    auto* self = reinterpret_cast<View*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    return self ? self->handle(msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT View::handle(UINT msg, WPARAM wp, LPARAM lp) {
    const HWND hwnd = hwnd_;
    auto toDip = [&](LPARAM l, float& x, float& y) { x = GET_X_LPARAM(l) / scale_; y = GET_Y_LPARAM(l) / scale_; };
    auto releaseCaptured = [&](bool inside) {
        if (Control* c = captured_) {
            captured_ = nullptr;
            c->pressed = false;
            c->release(-1.0f, -1.0f, inside);
            repaint();
        }
    };
    switch (msg) {
    case WM_NCCALCSIZE:
        // no non-client area: the whole window is ours to draw. Maximised, Windows places the
        // window beyond the monitor by the frame thickness: keep the content inside the work area.
        if (wp && resizable_ && IsZoomed(hwnd) && !fullScreen_) {
            auto* p = reinterpret_cast<NCCALCSIZE_PARAMS*>(lp);
            const UINT dpi = GetDpiForWindow(hwnd);
            const int fx = GetSystemMetricsForDpi(SM_CXFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
            const int fy = GetSystemMetricsForDpi(SM_CYFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
            p->rgrc[0].left += fx; p->rgrc[0].right -= fx; p->rgrc[0].top += fy; p->rgrc[0].bottom -= fy;
        }
        return 0;

    case WM_GETMINMAXINFO:
        if (resizable_) {
            auto* mm = reinterpret_cast<MINMAXINFO*>(lp);
            mm->ptMinTrackSize.x = (LONG)std::lround(minW_ * scale_);
            mm->ptMinTrackSize.y = (LONG)std::lround(minH_ * scale_);
            return 0;
        }
        break;

    case WM_NCHITTEST: {
        POINT p = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ScreenToClient(hwnd, &p);
        const float x = p.x / scale_, y = p.y / scale_;
        if (fullScreen_) return HTCLIENT;
        if (resizable_ && !IsZoomed(hwnd)) {
            RECT rc;
            GetClientRect(hwnd, &rc);
            const int edge = (int)std::lround(6 * scale_);
            const bool l = p.x < edge, r = p.x >= rc.right - edge, t = p.y < edge, b = p.y >= rc.bottom - edge;
            if (t && l) return HTTOPLEFT;
            if (t && r) return HTTOPRIGHT;
            if (b && l) return HTBOTTOMLEFT;
            if (b && r) return HTBOTTOMRIGHT;
            if (l) return HTLEFT;
            if (r) return HTRIGHT;
            if (t) return HTTOP;
            if (b) return HTBOTTOM;
        }
        // the title bar drags the window, except over the three buttons and over a control
        if (y >= 0 && y < kBar && x >= 78.0f && !at(x, y)) return HTCAPTION;
        return HTCLIENT;
    }

    case WM_NCACTIVATE:
        active_ = wp != FALSE;
        repaint();
        return DefWindowProcW(hwnd, msg, wp, -1);      // -1: do not repaint a classic caption

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        // the rectangles of the update region (a few at most), not just the box around them
        std::vector<Rect> areas;
        auto toArea = [&](const RECT& u) {
            return Rect{ u.left / scale_ - 1, u.top / scale_ - 1, (u.right - u.left) / scale_ + 2, (u.bottom - u.top) / scale_ + 2 };
        };
        if (HRGN region = CreateRectRgn(0, 0, 0, 0)) {
            if (GetUpdateRgn(hwnd, region, FALSE) == COMPLEXREGION) {
                alignas(RGNDATA) char buffer[sizeof(RGNDATAHEADER) + 8 * sizeof(RECT)];
                const DWORD need = GetRegionData(region, 0, nullptr);
                if (need && need <= sizeof(buffer) && GetRegionData(region, sizeof(buffer), reinterpret_cast<RGNDATA*>(buffer))) {
                    const auto* data = reinterpret_cast<const RGNDATA*>(buffer);
                    const RECT* r = reinterpret_cast<const RECT*>(data->Buffer);
                    for (DWORD i = 0; i < data->rdh.nCount; i++) areas.push_back(toArea(r[i]));
                }
            }
            DeleteObject(region);
        }
        PAINTSTRUCT ps;
        BeginPaint(hwnd, &ps);
        if (areas.empty()) areas.push_back(toArea(ps.rcPaint));
        paint(std::move(areas));
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_SIZE:
        // minimised some other way (Win+M, taskbar): let the application hide it instead
        if (wp == SIZE_MINIMIZED) { if (main_) onMinimize(); return 0; }
        if (rt_) rt_->Resize(D2D1::SizeU(std::max(1, (int)LOWORD(lp)), std::max(1, (int)HIWORD(lp))));
        if (resizable_) {
            w_ = std::max(1, (int)LOWORD(lp)) / scale_;
            h_ = std::max(1, (int)HIWORD(lp)) / scale_;
            onResize();
        }
        repaint();
        return 0;

    case WM_SYSCOMMAND:
        if ((wp & 0xFFF0) == SC_MINIMIZE && main_ && onMinimize()) return 0;
        break;

    case WM_DPICHANGED:
        applyScale(reinterpret_cast<const RECT*>(lp));
        return 0;

    case WM_SETTINGCHANGE:
    case WM_SYSCOLORCHANGE:
    case WM_THEMECHANGED:
        if (msg != WM_SETTINGCHANGE || wp == SPI_SETHIGHCONTRAST ||
            (lp && (wcscmp(reinterpret_cast<const wchar_t*>(lp), L"ImmersiveColorSet") == 0 ||
                    wcscmp(reinterpret_cast<const wchar_t*>(lp), L"WindowsThemeElement") == 0))) {
            LoadTheme();
            for (View* v : g_views) { v->chrome(); v->repaint(); }
        }
        if (msg == WM_SETTINGCHANGE) {
            const float before = g_textScale;
            LoadTextScale();
            if (before != g_textScale) for (View* v : g_views) v->applyScale(nullptr);
        }
        break;

    case WM_GETOBJECT:
        if ((LONG)lp == OBJID_CLIENT) {
            if (!acc_) acc_ = CreateViewAccessible(this);
            if (acc_) return LresultFromObject(IID_IAccessible, wp, acc_);
        }
        break;

    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT && hover_ && hover_->wantsTextInput() && hover_->enabled) {
            SetCursor(LoadCursorW(nullptr, IDC_IBEAM));
            return TRUE;
        }
        break;

    case WM_MOUSEMOVE: {
        float x, y;
        toDip(lp, x, y);
        if (!tracking_) {
            TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
            TrackMouseEvent(&tme);
            tracking_ = true;
        }
        if (captured_) { captured_->drag(x, y); return 0; }
        const bool lights = bar() && y < kBar && x < 78.0f;
        Control* c = at(x, y);
        if (lights != hoverLights_ || c != hover_) {
            if (hover_) hover_->hovered = false;
            hover_ = c;
            if (hover_) hover_->hovered = true;
            hoverLights_ = lights;
            repaint();
        }
        return 0;
    }

    case WM_NCMOUSEMOVE:
    case WM_MOUSELEAVE:
        if (msg == WM_MOUSELEAVE) tracking_ = false;
        if (hover_ || hoverLights_) {
            if (hover_) hover_->hovered = false;
            hover_ = nullptr;
            hoverLights_ = false;
            repaint();
        }
        break;

    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK: {
        float x, y;
        toDip(lp, x, y);
        pressedLight_ = bar() && y < kBar ? lightAt(x, y) : -1;
        if (pressedLight_ >= 0) { SetCapture(hwnd); return 0; }
        Control* c = at(x, y);
        setFocus(c && c->focusable() ? c : nullptr, false);
        if (!c) return 0;
        captured_ = c;
        c->pressed = true;
        SetCapture(hwnd);
        if (msg == WM_LBUTTONDBLCLK) c->doubleClick(x, y); else c->press(x, y);
        repaint();
        return 0;
    }

    case WM_LBUTTONUP: {
        float x, y;
        toDip(lp, x, y);
        if (pressedLight_ >= 0) {
            const int hit = lightAt(x, y), was = pressedLight_;
            pressedLight_ = -1;
            ReleaseCapture();
            if (hit == was) {
                if (hit == 0) close();
                else if (hit == 1 && main_ && !onMinimize()) ShowWindow(hwnd, SW_MINIMIZE);
                else if (hit == 2 && resizable_) ShowWindow(hwnd, IsZoomed(hwnd) ? SW_RESTORE : SW_MAXIMIZE);
            }
            return 0;
        }
        if (Control* c = captured_) {
            captured_ = nullptr;
            c->pressed = false;
            ReleaseCapture();
            c->release(x, y, c->hitRect().contains(x, y));
            repaint();
        }
        return 0;
    }

    case WM_RBUTTONUP: {
        float x, y;
        toDip(lp, x, y);
        if (Control* c = at(x, y)) c->contextMenu(x, y);
        return 0;
    }

    case WM_CANCELMODE:
        // the window was disabled (a dialog opened) in the middle of a drag: end it properly,
        // so that a fader still reports its final value
        releaseCaptured(false);
        if (GetCapture() == hwnd) ReleaseCapture();
        break;

    case WM_CAPTURECHANGED:
        if (reinterpret_cast<HWND>(lp) != hwnd) releaseCaptured(false);
        return 0;

    case WM_MOUSEWHEEL: {
        if (g_menu.top.hwnd) return SendMessageW(g_menu.top.hwnd, msg, wp, lp);
        POINT p = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ScreenToClient(hwnd, &p);
        if (Control* c = at(p.x / scale_, p.y / scale_)) c->wheel(GET_WHEEL_DELTA_WPARAM(wp));
        return 0;
    }

    case WM_KEYDOWN:
    case WM_SYSKEYDOWN: {
        if (msg == WM_SYSKEYDOWN && wp != VK_F10) break;        // Alt+F4 and friends: Windows' own handling
        if (g_menu.top.hwnd) { MenuKey(wp); return 0; }
        const bool ctrl = GetKeyState(VK_CONTROL) < 0, shift = GetKeyState(VK_SHIFT) < 0;
        if (wp == VK_TAB) { moveFocus(shift); return 0; }
        if (focus_ && focus_->key(wp, ctrl, shift)) { placeImeWindow(); return 0; }
        if (focus_ && (wp == VK_SPACE || (wp == VK_RETURN && dynamic_cast<Button*>(focus_)))) {
            keyboardFocus_ = true;
            focus_->activate();
            repaint();
            return 0;
        }
        if (onKey(wp, ctrl, shift)) return 0;
        if (wp == VK_ESCAPE && modal_) endModal(-1);
        else if (wp == VK_RETURN && defaultAction) defaultAction();
        return 0;
    }

    case WM_CHAR: {
        // AltGr is reported as Ctrl+Alt: its characters (@ # € { } on AZERTY) must get through,
        // only plain Ctrl shortcuts are swallowed here
        const bool ctrl = GetKeyState(VK_CONTROL) < 0, alt = GetKeyState(VK_MENU) < 0;
        if (focus_ && focus_->wantsTextInput() && (!ctrl || alt)) {
            focus_->character((wchar_t)wp);
            placeImeWindow();
        }
        return 0;
    }

    case WM_IME_STARTCOMPOSITION:
        placeImeWindow();
        break;

    case WM_SETFOCUS:
        notifyFocus();
        return 0;

    case WM_KILLFOCUS:
        setFocus(nullptr);
        return 0;

    case WM_ACTIVATEAPP:
        if (!wp) CloseMenu();
        break;

    case WM_TIMER:
        if (wp == kBlinkTimer) {
            if (auto* field = dynamic_cast<TextField*>(focus_)) { field->caretOn = !field->caretOn; field->repaint(); }
        } else if (wp == kAnimTimer) {
            bool busy = false;
            for (auto& c : controls_) busy = c->tick() || busy;
            if (!busy) KillTimer(hwnd, kAnimTimer);
        } else {
            onTimer((UINT_PTR)wp);
        }
        return 0;

    case WM_QUERYENDSESSION:
        return TRUE;

    case WM_ENDSESSION:
        // logging off or shutting down: there will be no WM_CLOSE, finish cleanly now
        if (wp && main_) {
            onClosing();
            // asked to close by an installer that wants to replace our files (Restart Manager),
            // not by the end of the session: nobody will end the process for us
            if (lp & ENDSESSION_CLOSEAPP) DestroyWindow(hwnd);
        }
        return 0;

    case WM_CLOSE:
        CloseMenu();
        if (modal_) { endModal(-1); return 0; }
        if (canClose && !canClose()) return 0;
        onClosing();
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        if (g_menu.owner == this) CloseMenu();
        if (acc_) { DisconnectViewAccessible(acc_); acc_ = nullptr; }
        hwnd_ = nullptr;
        discardTarget();
        if (main_) PostQuitMessage(0);
        return 0;

    default:
        if (msg >= WM_APP && onCommand(msg, wp, lp)) return 0;
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ------------------------------------------------------------------ menu, alert

namespace {

// Creates the menu window. `atPoint`: top-left corner at the anchor's origin (context menu);
// otherwise under the anchor, right-aligned with it (pop-up control).
void OpenMenu(View* owner, const Rect& anchor, bool atPoint, const std::vector<MenuEntry>& entries, int current,
              std::function<void(int)> chosen, std::function<void()> closed) {
    CloseMenu();
    if (entries.empty() || !owner) { if (closed) closed(); return; }
    MenuState& m = g_menu;
    m.owner = owner;
    m.scale = owner->scale();
    m.chosen = std::move(chosen);
    m.closed = std::move(closed);
    m.children.clear();
    for (const MenuEntry& e : entries) m.children.push_back(e.children);
    FillLevel(m.top, entries, 18);
    m.top.current = current;
    m.top.first = std::clamp(current - m.top.visible / 2, 0, std::max(0, (int)m.top.items.size() - m.top.visible));
    m.top.hover = atPoint ? -1 : std::max(0, current);

    float w, h;
    LevelSize(m.top, anchor.w, w, h);
    const int pw = (int)std::lround(w * m.scale), ph = (int)std::lround(h * m.scale);
    POINT p = atPoint ? POINT{ (int)std::lround(anchor.x * m.scale), (int)std::lround(anchor.y * m.scale) }
                      : POINT{ (int)std::lround((anchor.right() - w) * m.scale), (int)std::lround((anchor.bottom() + 4.0f) * m.scale) };
    ClientToScreen(owner->hwnd(), &p);
    // the monitor of the control the menu belongs to
    POINT a0 = { (LONG)std::lround(anchor.x * m.scale), (LONG)std::lround(anchor.y * m.scale) };
    ClientToScreen(owner->hwnd(), &a0);
    const RECT anchorRect = { a0.x, a0.y, a0.x + (LONG)std::lround(anchor.w * m.scale), a0.y + (LONG)std::lround(anchor.h * m.scale) };
    const RECT work = WorkAreaOf(owner->hwnd(), &anchorRect);
    if (p.y + ph > work.bottom) p.y = anchorRect.top - (atPoint ? 0 : 4) - ph;       // not enough room below: open upwards
    p.y = std::clamp<LONG>(p.y, work.top + 4, std::max<LONG>(work.top + 4, work.bottom - ph - 4));
    p.x = std::clamp<LONG>(p.x, work.left + 4, std::max<LONG>(work.left + 4, work.right - pw - 4));
    m.top.hwnd = MakeMenuWindow(p.x, p.y, pw, ph);
    if (!m.top.hwnd) { auto cb = std::move(m.closed); m.closed = nullptr; m.chosen = nullptr; m.owner = nullptr; if (cb) cb(); return; }
    SetCapture(m.top.hwnd);
}

} // namespace

void ShowMenu(View* owner, const Rect& anchor, const std::vector<std::wstring>& items, int current,
              std::function<void(int)> chosen, std::function<void()> closed) {
    std::vector<MenuEntry> entries;
    for (const auto& s : items) entries.push_back({ s });
    OpenMenu(owner, anchor, false, entries, current, std::move(chosen), std::move(closed));
}

void ShowMenuAt(View* owner, float x, float y, const std::vector<MenuEntry>& entries,
                std::function<void(int)> chosen, std::function<void()> closed) {
    OpenMenu(owner, { x, y, 0, 0 }, true, entries, -1, std::move(chosen), std::move(closed));
}

int Alert(View* owner, const std::wstring& message, const std::wstring& info, const std::vector<std::wstring>& buttons,
          int primary, bool* suppressed, const std::wstring& suppressText) {
    const float width = 352.0f, textW = 300.0f, left = (width - textW) * 0.5f;
    const Font bold{ 13.0f, Weight::Bold }, note{ 12.0f };
    struct Icon : Control {
        void paint(Canvas& c) override { DrawAppIcon(c, r); }
    };

    const float msgH = TextHeight(message, bold, textW);
    const float infoH = info.empty() ? 0.0f : TextHeight(info, note, textW);
    float y = View::kBar;
    const float iconY = y;                  y += 56.0f + 14.0f;
    const float msgY = y;                   y += msgH;
    const float infoY = y + 8.0f;           if (!info.empty()) y += 8.0f + infoH;
    const float checkY = y + 14.0f;         if (!suppressText.empty()) y += 14.0f + 20.0f;
    const float buttonY = y + 18.0f;        y = buttonY + 28.0f + 20.0f;

    // the window text is the message: screen readers announce it when the alert opens
    View dlg(owner, message, width, y, false);
    dlg.showTitle = false;
    auto* icon = dlg.add(new Icon);
    icon->r = { (width - 56.0f) * 0.5f, iconY, 56.0f, 56.0f };
    Label* m = dlg.label(message, { left, msgY, textW, msgH }, bold, false, Align::Center);
    m->wrap = true;
    if (!info.empty()) {
        Label* i = dlg.label(info, { left, infoY, textW, infoH }, note, true, Align::Center);
        i->wrap = true;
    }
    CheckBox* box = nullptr;
    if (!suppressText.empty()) {
        box = dlg.add(new CheckBox);
        box->text = suppressText;
        box->accName = suppressText;
        const float bw = TextWidth(suppressText, Font{}) + 24.0f;
        box->r = { (width - bw) * 0.5f, checkY, bw, 20.0f };
    }
    if (primary < 0) primary = (int)buttons.size() - 1;
    const int n = (int)buttons.size();
    const float gap = 10.0f, bw = n > 1 ? (textW - gap * (n - 1)) / n : textW;
    Button* primaryButton = nullptr;
    for (int i = 0; i < n; i++) {
        auto* b = dlg.add(new Button);
        b->text = buttons[i];
        b->accName = buttons[i];
        b->kind = i == primary ? Button::Primary : Button::Secondary;
        b->r = { left + i * (bw + gap), buttonY, bw, 28.0f };
        b->clicked = [&dlg, i] { dlg.endModal(i); };
        if (i == primary) primaryButton = b;
    }
    dlg.defaultAction = [&dlg, primary] { dlg.endModal(primary); };
    if (primaryButton) dlg.setFocus(primaryButton, false);     // Space/Enter act on it, screen readers start there
    const int result = dlg.runModal();
    if (suppressed) *suppressed = box && box->on;
    return result;
}

} // namespace ui
