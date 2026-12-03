#include "ui.h"

#include <dwmapi.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <map>

namespace ui {

Theme T;

namespace {

constexpr UINT_PTR kBlinkTimer = 0xF001, kAnimTimer = 0xF002;
constexpr float kMenuItem = 24.0f, kMenuPad = 5.0f;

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

D2D1_COLOR_F D(Color c) { return { c.r, c.g, c.b, c.a }; }
D2D1_RECT_F  D(const Rect& r) { return { r.x, r.y, r.x + r.w, r.y + r.h }; }

void LoadTheme() {
    DWORD light = 0, size = sizeof(light);
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                 L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &size);
    T.dark = light == 0;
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
        plain += markup[i++];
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

// ---------------------------------------------------------------- pop-up menu window

struct MenuState {
    HWND  hwnd = nullptr;
    View* owner = nullptr;
    std::vector<std::wstring> items;
    int   current = -1, hover = -1, first = 0, visible = 0;
    float scale = 1.0f;
    bool  closing = false;
    ID2D1HwndRenderTarget* rt = nullptr;
    ID2D1SolidColorBrush*  brush = nullptr;
    std::function<void(int)> chosen;
    std::function<void()> closed;
} g_menu;

void CloseMenu() {
    MenuState& m = g_menu;
    if (!m.hwnd) return;
    m.closing = true;
    const HWND h = m.hwnd;
    m.hwnd = nullptr;
    if (GetCapture() == h) ReleaseCapture();
    if (m.brush) { m.brush->Release(); m.brush = nullptr; }
    if (m.rt) { m.rt->Release(); m.rt = nullptr; }
    DestroyWindow(h);
    m.closing = false;
    auto closed = std::move(m.closed);
    m.closed = nullptr;
    m.chosen = nullptr;
    if (closed) closed();
}

int MenuHit(int xPx, int yPx) {
    const MenuState& m = g_menu;
    RECT rc;
    GetClientRect(m.hwnd, &rc);
    if (xPx < 0 || yPx < 0 || xPx >= rc.right || yPx >= rc.bottom) return -1;
    const float y = yPx / m.scale - kMenuPad;
    if (y < 0) return -1;
    const int row = (int)(y / kMenuItem), i = m.first + row;
    return row < m.visible && i < (int)m.items.size() ? i : -1;
}

void MenuChoose(int index) {
    auto chosen = g_menu.chosen;
    CloseMenu();
    if (index >= 0 && chosen) chosen(index);
}

void MenuKey(WPARAM vk) {
    MenuState& m = g_menu;
    const int count = (int)m.items.size();
    if (vk == VK_ESCAPE) { CloseMenu(); return; }
    if (vk == VK_RETURN) { MenuChoose(m.hover); return; }
    if (vk != VK_UP && vk != VK_DOWN) return;
    m.hover = std::clamp(m.hover + (vk == VK_DOWN ? 1 : -1), 0, count - 1);
    m.first = std::clamp(m.first, std::max(0, m.hover - m.visible + 1), m.hover);
    InvalidateRect(m.hwnd, nullptr, FALSE);
}

void PaintMenu() {
    MenuState& m = g_menu;
    if (!m.rt) m.rt = MakeTarget(m.hwnd, m.scale, &m.brush);
    if (!m.rt) return;
    RECT rc;
    GetClientRect(m.hwnd, &rc);
    const float w = rc.right / m.scale, h = rc.bottom / m.scale;
    Canvas c{ m.rt, m.brush };
    m.rt->BeginDraw();
    m.rt->Clear(D(T.menu));
    c.strokeRound({ 0, 0, w, h }, 8, T.menuBorder);
    const Font font;
    for (int row = 0; row < m.visible; row++) {
        const int i = m.first + row;
        if (i >= (int)m.items.size()) break;
        const Rect r = { kMenuPad, kMenuPad + row * kMenuItem, w - 2 * kMenuPad, kMenuItem };
        const bool hot = i == m.hover;
        if (hot) c.fillRound(r, 5, T.accent);
        const Color ink = hot ? Rgb(255, 255, 255) : T.text;
        if (i == m.current) {
            const D2D1_POINT_2F tick[3] = { { r.x + 8, r.cy() + 0.5f }, { r.x + 11, r.cy() + 3.5f }, { r.x + 16.5f, r.cy() - 3.5f } };
            c.polyline(tick, 3, ink, 1.6f);
        }
        c.text(m.items[i], { r.x + 24, r.y, r.w - 34, r.h }, font, ink);
    }
    if (m.rt->EndDraw() == D2DERR_RECREATE_TARGET) {
        m.brush->Release(); m.brush = nullptr;
        m.rt->Release(); m.rt = nullptr;
    }
}

LRESULT CALLBACK MenuProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    MenuState& m = g_menu;
    switch (msg) {
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(hwnd, &ps);
        if (m.hwnd == hwnd) PaintMenu();
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_MOUSEMOVE: {
        if (m.hwnd != hwnd) break;
        const int i = MenuHit(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
        if (i >= 0 && i != m.hover) { m.hover = i; InvalidateRect(hwnd, nullptr, FALSE); }
        return 0;
    }
    case WM_LBUTTONDOWN:
        // a press outside dismisses; inside, the choice is made on release (press-drag-release works)
        if (m.hwnd == hwnd && MenuHit(GET_X_LPARAM(lp), GET_Y_LPARAM(lp)) < 0) {
            RECT rc;
            GetClientRect(hwnd, &rc);
            const POINT p = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            if (!PtInRect(&rc, p)) CloseMenu();
        }
        return 0;
    case WM_LBUTTONUP:
        if (m.hwnd == hwnd) {
            const int i = MenuHit(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            if (i >= 0) MenuChoose(i);
        }
        return 0;
    case WM_RBUTTONDOWN:
        if (m.hwnd == hwnd) CloseMenu();
        return 0;
    case WM_MOUSEWHEEL: {
        if (m.hwnd != hwnd) break;
        const int next = std::clamp(m.first + (GET_WHEEL_DELTA_WPARAM(wp) > 0 ? -2 : 2), 0, std::max(0, (int)m.items.size() - m.visible));
        if (next != m.first) { m.first = next; InvalidateRect(hwnd, nullptr, FALSE); }
        return 0;
    }
    case WM_CAPTURECHANGED:
        if (m.hwnd == hwnd && !m.closing) CloseMenu();
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

Color Mix(Color a, Color b, float t) {
    return { a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t };
}

bool Init() {
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &g_d2d))) return false;
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(&g_dw)))) return false;
    LoadTheme();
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

void Label::paint(Canvas& c) {
    const Color ink = !enabled ? T.tertiary : tint ? *tint : secondary ? T.secondary : T.text;
    c.text(text, r, font, ink, align, wrap);
}

void Panel::paint(Canvas& c) {
    c.fillRound(r, 10, T.group);
    c.strokeRound(r, 10, T.groupBorder);
    for (float y : separators) c.fill({ r.x + 14, y, r.w - 28, 1 }, T.separator);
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
void PopUp::fit() {
    const std::wstring label = current >= 0 && current < (int)items.size() ? items[current] : L"—";
    const float w = std::min(TextWidth(label, Font{}), maxText) + 34.0f;
    const bool moved = std::fabs(w - r.w) > 0.5f;
    r.x = right - w;
    r.w = w;
    r.h = 24.0f;
    if (moved && resized) resized();
}
void PopUp::paint(Canvas& c) {
    if (enabled && (hovered || open)) c.fillRound(r, 6, T.hover);
    const std::wstring label = current >= 0 && current < (int)items.size() ? items[current] : L"—";
    c.text(label, { r.x + 8, r.y, r.w - 32, r.h }, Font{}, enabled ? T.text : T.tertiary, Align::Right);
    const float cx = r.right() - 13.0f, cy = r.cy();
    const Color ink = enabled ? T.secondary : T.tertiary;
    const D2D1_POINT_2F up[3] = { { cx - 3.2f, cy - 2.2f }, { cx, cy - 5.2f }, { cx + 3.2f, cy - 2.2f } };
    const D2D1_POINT_2F down[3] = { { cx - 3.2f, cy + 2.2f }, { cx, cy + 5.2f }, { cx + 3.2f, cy + 2.2f } };
    c.polyline(up, 3, ink, 1.4f);
    c.polyline(down, 3, ink, 1.4f);
}
void PopUp::press(float, float) {
    if (refresh) refresh();
    if (items.empty() || !view) return;
    open = true;
    repaint();
    ShowMenu(view, r, items, current,
             [this](int i) { select(i); if (activated) activated(i); },
             [this] { open = false; repaint(); });
}

void Switch::paint(Canvas& c) {
    const float fade = enabled ? 1.0f : 0.45f;
    const Color off = T.dark ? Rgb(255, 255, 255, 50) : Rgb(0, 0, 0, 40);
    c.fillRound(r, r.h * 0.5f, Fade(Mix(off, T.accent, t), fade));
    const float knob = r.h - 4.0f, x = r.x + 2.0f + knob * 0.5f + t * (r.w - knob - 4.0f);
    c.circle(x, r.cy() + 0.6f, knob * 0.5f, Rgb(0, 0, 0, 40));
    c.circle(x, r.cy(), knob * 0.5f, Fade(Rgb(255, 255, 255), enabled ? 1.0f : 0.7f));
}
void Switch::release(float, float, bool inside) {
    if (!inside) return;
    on = !on;
    if (view) view->animate();
    if (toggled) toggled(on);
}
bool Switch::tick() {
    const float target = on ? 1.0f : 0.0f;
    if (std::fabs(target - t) < 0.02f) { if (t != target) { t = target; repaint(); } return false; }
    t += (target - t) * 0.38f;
    repaint();
    return true;
}

void CheckBox::paint(Canvas& c) {
    const Rect box = { r.x + 1, r.cy() - 7, 14, 14 };
    if (on) {
        c.fillRound(box, 3.5f, T.accent);
        const D2D1_POINT_2F tick[3] = { { box.x + 3.2f, box.y + 7.2f }, { box.x + 5.8f, box.y + 9.8f }, { box.x + 10.8f, box.y + 3.8f } };
        c.polyline(tick, 3, Rgb(255, 255, 255), 1.7f);
    } else {
        c.fillRound(box, 3.5f, T.field);
        c.strokeRound(box, 3.5f, T.fieldBorder);
    }
    c.text(text, { r.x + 22, r.y, r.w - 22, r.h }, Font{}, T.text);
}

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
void Slider::paint(Canvas& c) {
    const float knob = 18.0f, radius = knob * 0.5f, cy = r.cy();
    const float x = r.x + radius + (r.w - knob) * (float)value / (float)max;
    c.fillRound({ r.x, cy - 2, r.w, 4 }, 2, T.track);
    c.fillRound({ r.x, cy - 2, x - r.x, 4 }, 2, enabled ? T.accent : T.tertiary);
    c.circle(x, cy + 0.8f, radius, Rgb(0, 0, 0, T.dark ? 90 : 45));
    c.circle(x, cy, radius, enabled ? T.knob : (T.dark ? Rgb(120, 120, 120) : Rgb(230, 230, 230)));
    if (!T.dark) c.strokeCircle(x, cy, radius, Rgb(0, 0, 0, 30), 0.5f);
}

float Button::naturalWidth() const { return std::max(minWidth, TextWidth(text, Font{ 13.0f, Weight::Medium }) + 32.0f); }
void Button::paint(Canvas& c) {
    const float fade = enabled ? 1.0f : 0.4f;
    Color fillColor = kind == Primary ? T.accent : kind == Destructive ? T.red : T.control;
    if (pressed) fillColor = kind == Secondary && T.dark ? Rgb(255, 255, 255, 56) : Mix(fillColor, Rgb(0, 0, 0), 0.12f);
    else if (hovered && enabled) fillColor = kind == Secondary && T.dark ? Rgb(255, 255, 255, 46) : Mix(fillColor, Rgb(255, 255, 255), 0.08f);
    c.fillRound(r, 6, Fade(fillColor, fade));
    if (kind == Secondary) c.strokeRound(r, 6, Fade(T.controlBorder, fade));
    c.text(text, r, Font{ 13.0f, Weight::Medium }, Fade(kind == Secondary ? T.text : Rgb(255, 255, 255), fade), Align::Center);
}

void MuteButton::paint(Canvas& c) {
    const float fade = enabled ? 1.0f : 0.4f;
    const Color idle = hovered && enabled ? (T.dark ? Rgb(255, 255, 255, 46) : Rgb(0, 0, 0, 22)) : (T.dark ? T.control : Rgb(0, 0, 0, 14));
    c.fillRound(r, 6, Fade(on ? T.red : idle, fade));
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
void MuteButton::release(float, float, bool inside) {
    if (!inside) return;
    on = !on;
    repaint();
    if (toggled) toggled(on);
}

// ---- text field

float TextField::offsetOf(size_t index) const {
    ComPtr<IDWriteTextLayout> layout = Layout(text, font, 8000.0f, r.h, false);
    FLOAT x = 0, y = 0;
    DWRITE_HIT_TEST_METRICS m{};
    if (layout) layout->HitTestTextPosition((UINT32)std::min(index, text.size()), FALSE, &x, &y, &m);
    return x;
}
size_t TextField::indexAt(float x) const {
    ComPtr<IDWriteTextLayout> layout = Layout(text, font, 8000.0f, r.h, false);
    BOOL trailing = FALSE, inside = FALSE;
    DWRITE_HIT_TEST_METRICS m{};
    if (!layout || FAILED(layout->HitTestPoint(x, 4.0f, &trailing, &inside, &m))) return text.size();
    return std::min(text.size(), (size_t)m.textPosition + (trailing ? 1 : 0));
}
float TextField::originX() const {
    if (alignRight) return r.right() - 7.0f - TextWidth(text, font);
    return r.x + 7.0f - scroll;
}
void TextField::paint(Canvas& c) {
    if (focused) c.strokeRound({ r.x - 3, r.y - 3, r.w + 6, r.h + 6 }, 8.5f, Fade(T.accent, 0.45f), 3.0f);
    const float fade = enabled ? 1.0f : 0.5f;
    c.fillRound(r, 6, Fade(T.field, fade));
    c.strokeRound(r, 6, Fade(T.fieldBorder, fade));
    // keep the caret in view
    const float room = r.w - 14.0f, caretX = offsetOf(caret);
    if (!alignRight) {
        if (!focused) scroll = 0;
        else if (caretX - scroll > room) scroll = caretX - room;
        else if (caretX - scroll < 0) scroll = caretX;
    }
    const float ox = originX();
    c.clip({ r.x + 5, r.y, r.w - 10, r.h });
    if (focused && caret != anchor) {
        const float a = offsetOf(std::min(caret, anchor)), b = offsetOf(std::max(caret, anchor));
        c.fill({ ox + a, r.y + 3, b - a, r.h - 6 }, Fade(T.accent, 0.45f));
    }
    c.text(text, { ox, r.y, 8000.0f, r.h }, font, enabled ? T.text : T.tertiary);
    if (focused && caretOn) c.fill({ std::round(ox + caretX), r.y + 4, 1, r.h - 8 }, T.text);
    c.unclip();
}
void TextField::press(float x, float) {
    caret = anchor = indexAt(x - originX());
    caretOn = true;
    repaint();
}
void TextField::drag(float x, float) {
    caret = indexAt(x - originX());
    repaint();
}
void TextField::doubleClick(float, float) {
    anchor = 0;
    caret = text.size();
    repaint();
}
void TextField::eraseSelection() {
    if (caret == anchor) return;
    const size_t a = std::min(caret, anchor), b = std::max(caret, anchor);
    text.erase(a, b - a);
    caret = anchor = a;
}
void TextField::insert(const std::wstring& s) {
    eraseSelection();
    std::wstring clean;
    for (wchar_t ch : s)
        if (ch >= 32 && ch != 127 && (!numeric || (ch >= L'0' && ch <= L'9'))) clean += ch;
    if (text.size() + clean.size() > maxLength) clean.resize(maxLength > text.size() ? maxLength - text.size() : 0);
    text.insert(caret, clean);
    caret = anchor = caret + clean.size();
}
void TextField::key(WPARAM vk, bool ctrl, bool shift) {
    auto moveTo = [&](size_t pos) { caret = pos; if (!shift) anchor = pos; };
    switch (vk) {
    case VK_LEFT:  moveTo(caret != anchor && !shift ? std::min(caret, anchor) : (caret > 0 ? caret - 1 : 0)); break;
    case VK_RIGHT: moveTo(caret != anchor && !shift ? std::max(caret, anchor) : std::min(text.size(), caret + 1)); break;
    case VK_HOME:  moveTo(0); break;
    case VK_END:   moveTo(text.size()); break;
    case VK_BACK:
        if (caret == anchor && caret > 0) anchor = caret - 1;
        eraseSelection();
        break;
    case VK_DELETE:
        if (caret == anchor && caret < text.size()) anchor = caret + 1;
        eraseSelection();
        break;
    case VK_RETURN:
    case VK_ESCAPE:
        if (view) view->setFocus(nullptr);
        return;
    case 'A':
        if (ctrl) { anchor = 0; caret = text.size(); }
        break;
    case 'C':
    case 'X':
        if (ctrl && caret != anchor && view && OpenClipboard(view->hwnd())) {
            const size_t a = std::min(caret, anchor), n = std::max(caret, anchor) - a;
            EmptyClipboard();
            if (HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, (n + 1) * sizeof(wchar_t))) {
                wchar_t* p = static_cast<wchar_t*>(GlobalLock(mem));
                std::copy_n(text.data() + a, n, p);
                p[n] = 0;
                GlobalUnlock(mem);
                SetClipboardData(CF_UNICODETEXT, mem);
            }
            CloseClipboard();
            if (vk == 'X') eraseSelection();
        }
        break;
    case 'V':
        if (ctrl && view && OpenClipboard(view->hwnd())) {
            if (HANDLE mem = GetClipboardData(CF_UNICODETEXT)) {
                if (const wchar_t* p = static_cast<const wchar_t*>(GlobalLock(mem))) { insert(p); GlobalUnlock(mem); }
            }
            CloseClipboard();
        }
        break;
    default: return;
    }
    caretOn = true;
    repaint();
}
void TextField::character(wchar_t ch) {
    if (ch < 32 || ch == 127) return;
    insert(std::wstring(1, ch));
    caretOn = true;
    repaint();
}
void TextField::focusChanged() {
    if (!focused) {
        caret = anchor = std::min(caret, text.size());
        if (committed) committed();
    } else {
        caretOn = true;
    }
}

// ------------------------------------------------------------------ view

View::View(View* owner, const std::wstring& titleText, float width, float height, bool mainWindow)
    : title(titleText), owner_(owner), main_(mainWindow), w_(width), h_(height) {
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN | (main_ ? WS_MINIMIZEBOX : 0);
    scale_ = (owner ? GetDpiForWindow(owner->hwnd_) : GetDpiForSystem()) / 96.0f;
    const int pw = (int)std::lround(w_ * scale_), ph = (int)std::lround(h_ * scale_);
    int x = CW_USEDEFAULT, y = CW_USEDEFAULT;
    if (owner) {
        RECT o;
        GetWindowRect(owner->hwnd_, &o);
        x = o.left + ((o.right - o.left) - pw) / 2;
        y = o.top + ((o.bottom - o.top) - ph) / 3;
    }
    hwnd_ = CreateWindowExW(0, L"FluxOMTView", title.empty() ? L"FluxOMT" : title.c_str(), style, x, y, pw, ph,
                            owner ? owner->hwnd_ : nullptr, nullptr, GetModuleHandleW(nullptr), this);
    g_views.push_back(this);
    SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    const float actual = GetDpiForWindow(hwnd_) / 96.0f;
    if (std::fabs(actual - scale_) > 0.01f) { scale_ = actual; resize(w_, h_); }
    chrome();
}

View::~View() {
    g_views.erase(std::remove(g_views.begin(), g_views.end(), this), g_views.end());
    discardTarget();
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
void View::repaint() { if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE); }
void View::repaint(const Rect& area) {
    if (!hwnd_) return;
    const RECT rc = { (LONG)std::floor(area.x * scale_), (LONG)std::floor(area.y * scale_),
                      (LONG)std::ceil(area.right() * scale_), (LONG)std::ceil(area.bottom() * scale_) };
    InvalidateRect(hwnd_, &rc, FALSE);
}
void View::setTimer(UINT_PTR id, UINT ms) { SetTimer(hwnd_, id, ms, nullptr); }
void View::animate() { SetTimer(hwnd_, kAnimTimer, 16, nullptr); }
void View::close() { PostMessageW(hwnd_, WM_CLOSE, 0, 0); }

void View::resize(float width, float height) {
    w_ = width; h_ = height;
    SetWindowPos(hwnd_, nullptr, 0, 0, (int)std::lround(w_ * scale_), (int)std::lround(h_ * scale_),
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
}

void View::setFocus(Control* c) {
    if (c == focus_) return;
    if (focus_) { focus_->focused = false; focus_->focusChanged(); }
    focus_ = c;
    if (focus_) { focus_->focused = true; focus_->focusChanged(); SetTimer(hwnd_, kBlinkTimer, 530, nullptr); }
    else KillTimer(hwnd_, kBlinkTimer);
    repaint();
}

int View::runModal() {
    modal_ = true;
    modalDone_ = false;
    if (owner_) EnableWindow(owner_->hwnd_, FALSE);
    show();
    MSG msg;
    while (!modalDone_) {
        const BOOL got = GetMessageW(&msg, nullptr, 0, 0);
        if (got <= 0) { PostQuitMessage((int)msg.wParam); break; }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (owner_) {
        EnableWindow(owner_->hwnd_, TRUE);
        SetForegroundWindow(owner_->hwnd_);
    }
    ShowWindow(hwnd_, SW_HIDE);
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

void View::paint(const Rect& area) {
    Rect dirty = area;
    if (!rt_) {
        rt_ = MakeTarget(hwnd_, scale_, &brush_);
        dirty = { 0, 0, w_, h_ };       // a new target starts empty
    }
    if (!rt_) return;
    Canvas c{ rt_, brush_ };
    auto touches = [&](const Rect& r) {
        return r.x - 8 < dirty.right() && r.right() + 8 > dirty.x && r.y - 8 < dirty.bottom() && r.bottom() + 8 > dirty.y;
    };
    rt_->BeginDraw();
    c.clip(dirty);
    rt_->Clear(D(T.window));
    if (dirty.y < kBar) {

    // window buttons: close, minimise, zoom (inert: the window has a fixed size)
    static const Color fills[3] = { Rgb(0xFF, 0x5F, 0x57), Rgb(0xFE, 0xBC, 0x2E), Rgb(0x28, 0xC8, 0x40) };
    static const Color rims[3] = { Rgb(0xE0, 0x44, 0x3E), Rgb(0xDE, 0xA1, 0x23), Rgb(0x1A, 0xAB, 0x29) };
    const Color idle = T.dark ? Rgb(255, 255, 255, 46) : Rgb(0, 0, 0, 36);
    for (int i = 0; i < 3; i++) {
        const float cx = 20.0f + i * 20.0f, cy = kBar * 0.5f;
        const bool usable = i == 0 || (i == 1 && main_);
        const bool lit = usable && (active_ || hoverLights_);
        c.circle(cx, cy, 6.0f, lit ? fills[i] : idle);
        if (lit) c.strokeCircle(cx, cy, 5.75f, rims[i], 0.5f);
        if (lit && hoverLights_) {
            const Color glyph = Rgb(0, 0, 0, 150);
            if (i == 0) { c.line(cx - 2.6f, cy - 2.6f, cx + 2.6f, cy + 2.6f, glyph, 1.2f); c.line(cx + 2.6f, cy - 2.6f, cx - 2.6f, cy + 2.6f, glyph, 1.2f); }
            else c.line(cx - 3.2f, cy, cx + 3.2f, cy, glyph, 1.2f);
        }
    }
    if (showTitle) c.text(title, { 80, 0, w_ - 160, kBar }, Font{ 13.0f, Weight::Semibold }, active_ ? T.text : T.secondary, Align::Center);
    }

    for (auto& ctl : controls_)
        if (ctl->visible && touches(ctl->r)) ctl->paint(c);

    c.unclip();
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
    switch (msg) {
    case WM_NCCALCSIZE:
        return 0;               // no non-client area: the whole window is ours to draw

    case WM_NCHITTEST: {
        POINT p = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ScreenToClient(hwnd, &p);
        const float x = p.x / scale_, y = p.y / scale_;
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
        PAINTSTRUCT ps;
        BeginPaint(hwnd, &ps);
        const RECT& u = ps.rcPaint;
        paint({ u.left / scale_ - 1, u.top / scale_ - 1, (u.right - u.left) / scale_ + 2, (u.bottom - u.top) / scale_ + 2 });
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_SIZE:
        if (rt_) rt_->Resize(D2D1::SizeU(std::max(1, (int)LOWORD(lp)), std::max(1, (int)HIWORD(lp))));
        repaint();
        return 0;

    case WM_DPICHANGED: {
        scale_ = HIWORD(wp) / 96.0f;
        const RECT* r = reinterpret_cast<const RECT*>(lp);
        discardTarget();
        SetWindowPos(hwnd, nullptr, r->left, r->top, (int)std::lround(w_ * scale_), (int)std::lround(h_ * scale_),
                     SWP_NOZORDER | SWP_NOACTIVATE);
        repaint();
        return 0;
    }

    case WM_SETTINGCHANGE:
        if (lp && wcscmp(reinterpret_cast<const wchar_t*>(lp), L"ImmersiveColorSet") == 0) {
            LoadTheme();
            for (View* v : g_views) { v->chrome(); v->repaint(); }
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
        const bool lights = y < kBar && x < 78.0f;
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
        pressedLight_ = y < kBar ? lightAt(x, y) : -1;
        if (pressedLight_ >= 0) { SetCapture(hwnd); return 0; }
        Control* c = at(x, y);
        setFocus(c && c->focusable() ? c : nullptr);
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
                else if (hit == 1 && main_) ShowWindow(hwnd, SW_MINIMIZE);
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

    case WM_CAPTURECHANGED:
        if (captured_ && reinterpret_cast<HWND>(lp) != hwnd) { captured_->pressed = false; captured_ = nullptr; repaint(); }
        return 0;

    case WM_MOUSEWHEEL: {
        if (g_menu.hwnd) return SendMessageW(g_menu.hwnd, msg, wp, lp);
        POINT p = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ScreenToClient(hwnd, &p);
        if (Control* c = at(p.x / scale_, p.y / scale_)) c->wheel(GET_WHEEL_DELTA_WPARAM(wp));
        return 0;
    }

    case WM_KEYDOWN: {
        if (g_menu.hwnd) { MenuKey(wp); return 0; }
        const bool ctrl = GetKeyState(VK_CONTROL) < 0, shift = GetKeyState(VK_SHIFT) < 0;
        if (focus_) { focus_->key(wp, ctrl, shift); return 0; }
        if (wp == VK_ESCAPE && modal_) endModal(-1);
        else if (wp == VK_RETURN && defaultAction) defaultAction();
        return 0;
    }

    case WM_CHAR:
        if (focus_ && !(GetKeyState(VK_CONTROL) < 0)) focus_->character((wchar_t)wp);
        return 0;

    case WM_KILLFOCUS:
        setFocus(nullptr);
        return 0;

    case WM_ACTIVATEAPP:
        if (!wp) CloseMenu();
        break;

    case WM_TIMER:
        if (wp == kBlinkTimer) {
            if (auto* field = dynamic_cast<TextField*>(focus_)) { field->caretOn = !field->caretOn; repaint(); }
        } else if (wp == kAnimTimer) {
            bool busy = false;
            for (auto& c : controls_) busy = c->tick() || busy;
            if (!busy) KillTimer(hwnd, kAnimTimer);
        } else {
            onTimer((UINT_PTR)wp);
        }
        return 0;

    case WM_CLOSE:
        CloseMenu();
        if (canClose && !canClose()) return 0;
        if (modal_) { endModal(-1); return 0; }
        onClosing();
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        hwnd_ = nullptr;
        discardTarget();
        if (main_) PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ------------------------------------------------------------------ menu, alert

void ShowMenu(View* owner, const Rect& anchor, const std::vector<std::wstring>& items, int current,
              std::function<void(int)> chosen, std::function<void()> closed) {
    CloseMenu();
    if (items.empty() || !owner) { if (closed) closed(); return; }
    MenuState& m = g_menu;
    m.owner = owner;
    m.items = items;
    m.current = current;
    m.hover = current;
    m.scale = GetDpiForWindow(owner->hwnd()) / 96.0f;
    m.visible = std::min((int)items.size(), 18);
    m.first = std::clamp(current - m.visible / 2, 0, std::max(0, (int)items.size() - m.visible));
    m.chosen = std::move(chosen);
    m.closed = std::move(closed);

    float widest = 0;
    for (const auto& s : items) widest = std::max(widest, TextWidth(s, Font{}));
    const float w = std::clamp(widest + 54.0f, std::max(anchor.w, 160.0f), 620.0f);
    const float h = m.visible * kMenuItem + 2 * kMenuPad;
    const int pw = (int)std::lround(w * m.scale), ph = (int)std::lround(h * m.scale);
    POINT p = { (int)std::lround((anchor.right() - w) * m.scale), (int)std::lround((anchor.bottom() + 4.0f) * m.scale) };
    ClientToScreen(owner->hwnd(), &p);
    MONITORINFO mi{ sizeof(mi) };
    if (GetMonitorInfoW(MonitorFromWindow(owner->hwnd(), MONITOR_DEFAULTTONEAREST), &mi)) {
        if (p.y + ph > mi.rcWork.bottom) {
            POINT top = { 0, (int)std::lround((anchor.y - 4.0f) * m.scale) };
            ClientToScreen(owner->hwnd(), &top);
            p.y = top.y - ph;
        }
        p.x = std::clamp<LONG>(p.x, mi.rcWork.left + 4, std::max(mi.rcWork.left + 4, mi.rcWork.right - pw - 4));
    }
    m.hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE, L"FluxOMTMenu", L"", WS_POPUP,
                             p.x, p.y, pw, ph, owner->hwnd(), nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!m.hwnd) { auto cb = std::move(m.closed); m.closed = nullptr; m.chosen = nullptr; if (cb) cb(); return; }
    ApplyChrome(m.hwnd, 2);
    // a window kept out of the captured picture keeps its menus out of it too
    DWORD affinity = 0;
    if (GetWindowDisplayAffinity(owner->hwnd(), &affinity) && affinity) SetWindowDisplayAffinity(m.hwnd, affinity);
    ShowWindow(m.hwnd, SW_SHOWNOACTIVATE);
    SetCapture(m.hwnd);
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

    View dlg(owner, L"", width, y, false);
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
        const float bw = TextWidth(suppressText, Font{}) + 24.0f;
        box->r = { (width - bw) * 0.5f, checkY, bw, 20.0f };
    }
    if (primary < 0) primary = (int)buttons.size() - 1;
    const int n = (int)buttons.size();
    const float gap = 10.0f, bw = n > 1 ? (textW - gap * (n - 1)) / n : textW;
    for (int i = 0; i < n; i++) {
        auto* b = dlg.add(new Button);
        b->text = buttons[i];
        b->kind = i == primary ? Button::Primary : Button::Secondary;
        b->r = { left + i * (bw + gap), buttonY, bw, 28.0f };
        b->clicked = [&dlg, i] { dlg.endModal(i); };
    }
    dlg.defaultAction = [&dlg, primary] { dlg.endModal(primary); };
    const int result = dlg.runModal();
    if (suppressed) *suppressed = box && box->on;
    return result;
}

} // namespace ui
