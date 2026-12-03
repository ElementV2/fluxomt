// FluxOMT - user interface and application glue.
//
// The whole panel is drawn with Direct2D in a single typeface (Bahnschrift, the DIN face that
// ships with Windows): square geometry, hairline rules, no stock controls except two borderless
// text fields. Drop-down lists are our own popup so they match the rest pixel for pixel.
#include "common.h"
#include "audio.h"
#include "video.h"
#include "libomt.h"

#include <objbase.h>
#include <commctrl.h>
#include <d2d1.h>
#include <dwmapi.h>
#include <dwrite_1.h>
#include <mmsystem.h>
#include <shlobj.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <cwchar>

namespace {

// ------------------------------------------------------------------ design

const wchar_t* const kFont = L"Bahnschrift";

constexpr uint32_t kBg = 0x0A0A0A, kRaise = 0x161616, kLine = 0x262626, kLineHi = 0x3D3D3D;
constexpr uint32_t kText = 0xF2F2F2, kSub = 0x8C8C8C, kFaint = 0x555555, kOff = 0x1C1C1C;
constexpr uint32_t kWhite = 0xFFFFFF, kBlack = 0x000000, kLive = 0xE10600, kLiveHi = 0xFF2A1F;
constexpr uint32_t kGreen = 0x2BD46B, kAmber = 0xF5B800, kRed = 0xFF3B30;
constexpr uint32_t kGreenDim = 0x12301F, kAmberDim = 0x3A2E0A, kRedDim = 0x3A1512;

constexpr D2D1_COLOR_F Rgb(uint32_t c, float a = 1.0f) {
    return D2D1_COLOR_F{ ((c >> 16) & 0xFF) / 255.0f, ((c >> 8) & 0xFF) / 255.0f, (c & 0xFF) / 255.0f, a };
}
constexpr COLORREF Gdi(uint32_t c) { return RGB((c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF); }

// layout grid (device independent pixels)
constexpr float kW = 980.0f, kH = 548.0f;
constexpr float kL0 = 24.0f, kL1 = 484.0f, kValX = 164.0f;     // left column, value column
constexpr float kDivider = 508.0f;
constexpr float kR0 = 532.0f, kR1 = 956.0f;                     // right column
constexpr float kHeader = 52.0f, kRowH = 38.0f, kRows0 = 92.0f, kStripH = 88.0f;
constexpr int   kSegments = 64;
constexpr float kMeterX0 = kR0 + 40.0f, kMeterX1 = kMeterX0 + kSegments * 5.0f;
constexpr float kFaderMinDb = -48.0f, kFaderMaxDb = 12.0f, kSilenceDb = -100.0f;
constexpr float kItemH = 30.0f;
constexpr int   kMaxVisibleItems = 12;

float RowY(int i) { return kRows0 + i * kRowH; }
float StripTop(int i) { return kRows0 + i * kStripH; }
D2D1_RECT_F MuteRect(int i) { const float t = StripTop(i); return { kR0, t + 46, kR0 + 28, t + 74 }; }
D2D1_RECT_F FaderHit(int i) { const float t = StripTop(i); return { kMeterX0 - 8, t + 61, kMeterX1 + 8, t + 80 }; }
const D2D1_RECT_F kStartRect = { kL0, 336, kL1, 388 };
const D2D1_RECT_F kCursorOn = { kValX, RowY(5) + 8, kValX + 84, RowY(5) + 30 };
const D2D1_RECT_F kCursorOff = { kValX + 84, RowY(5) + 8, kValX + 168, RowY(5) + 30 };
bool In(const D2D1_RECT_F& r, float x, float y) { return x >= r.left && x < r.right && y >= r.top && y < r.bottom; }

enum : int { IDC_NAME = 100, IDC_MBPS };
enum : UINT_PTR { kTimerMeters = 1, kTimerStats = 2 };
enum : UINT { kMsgAutoStart = WM_APP + 1 };
enum SelId { SelDisplay, SelRes, SelFps, SelRate, SelDev0, SelCount = SelDev0 + kAudioStrips };

const wchar_t* const kStripNames[kAudioStrips] = { L"SON DU PC", L"SON DU PC 2", L"MICRO", L"MICRO 2" };

struct FpsOption { const wchar_t* label; int n, d; };
const FpsOption kFps[] = {
    { L"60", 60, 1 }, { L"59,94", 60000, 1001 }, { L"50", 50, 1 }, { L"30", 30, 1 },
    { L"29,97", 30000, 1001 }, { L"25", 25, 1 }, { L"24", 24, 1 },
};
struct ResOption { const wchar_t* label; int w, h; };
const ResOption kRes[] = {
    { L"Native", 0, 0 }, { L"3840 × 2160", 3840, 2160 }, { L"2560 × 1440", 2560, 1440 },
    { L"1920 × 1080", 1920, 1080 }, { L"1280 × 720", 1280, 720 },
};
const wchar_t* const kRates[] = { L"Économique", L"Standard", L"Élevé", L"Maximum", L"Personnalisé" };
constexpr int kRateCustom = 4;

struct Style { IDWriteTextFormat* f = nullptr; float track = 0.0f; bool tabular = false; };

struct Select {
    D2D1_RECT_F r{};
    std::vector<std::wstring> items;
    int sel = 0;
};

struct Strip {
    std::wstring devId;
    std::vector<std::wstring> ids;
    float gainDb = 0.0f;
    bool  muted = false;
    float level[2] = { kSilenceDb, kSilenceDb };
    float hold[2] = { kSilenceDb, kSilenceDb };
    int64_t holdAt[2] = {};
};

struct Popup {
    HWND hwnd = nullptr;
    ID2D1HwndRenderTarget* rt = nullptr;
    ID2D1SolidColorBrush* brush = nullptr;
    int owner = -1, hover = -1, scroll = 0, rows = 0;
    bool closing = false;
};

struct App {
    HINSTANCE inst = nullptr;
    HWND  hwnd = nullptr;
    float scale = 1.0f;
    HFONT font = nullptr;
    HBRUSH bgBrush = nullptr;

    ID2D1Factory* d2d = nullptr;
    IDWriteFactory* dw = nullptr;
    ID2D1HwndRenderTarget* rt = nullptr;
    ID2D1SolidColorBrush* brush = nullptr;
    IDWriteTypography* tabular = nullptr;
    IDWriteInlineObject* ellipsis = nullptr;
    Style sBrand, sCaps, sBody, sNum, sSmall, sBig, sButton;

    HWND hName = nullptr, hMbps = nullptr;
    Select sel[SelCount];
    Popup pop;

    std::vector<DisplayInfo> displays;
    std::wstring displayName;
    bool cursor = true;
    int  customMbps = 200;

    Strip strips[kAudioStrips];
    float master[2] = { kSilenceDb, kSilenceDb }, masterHold[2] = { kSilenceDb, kSilenceDb };
    int64_t masterHoldAt[2] = {};
    float limiterDb = 0.0f;

    AudioEngine audio;
    VideoEngine video;
    omt_send_t* sender = nullptr;
    bool live = false;
    bool showInCapture = false;     // --show-in-capture: leave this window visible in the stream
    int64_t liveSince = 0;
    std::wstring address;

    uint64_t lastFrames = 0, lastBytes = 0;
    int64_t  lastStatsAt = 0;
    double   fps = 0.0, mbps = 0.0;

    int  dragStrip = -1;
    int  hoverSel = -1, hoverMute = -1;
    bool hoverStart = false, pressStart = false;
    bool dirty = true;
    int64_t lastMeterAt = 0;
} g;

// the render target currently being drawn to (main window or popup)
ID2D1RenderTarget* R = nullptr;
ID2D1SolidColorBrush* B = nullptr;

// ------------------------------------------------------------------ helpers

int Px(float dip) { return (int)std::lround(dip * g.scale); }

float DbToLinear(float db) { return db <= kSilenceDb + 1.0f ? 0.0f : std::pow(10.0f, db / 20.0f); }
float LinearToDb(float v) { return v <= 1e-5f ? kSilenceDb : 20.0f * std::log10(v); }
float FaderPos(float db) { return db <= kFaderMinDb ? 0.0f : std::clamp((db - kFaderMinDb) / (kFaderMaxDb - kFaderMinDb), 0.0f, 1.0f); }
float FaderDb(float pos) { return pos <= 0.012f ? kSilenceDb : kFaderMinDb + std::clamp(pos, 0.0f, 1.0f) * (kFaderMaxDb - kFaderMinDb); }

std::string Utf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}
std::wstring Wide(const char* s) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    if (n <= 1) return {};
    std::wstring w(n - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s, -1, w.data(), n);
    return w;
}
std::wstring WindowText(HWND h) {
    const int n = GetWindowTextLengthW(h);
    std::wstring s(n, L'\0');
    if (n) GetWindowTextW(h, s.data(), n + 1);
    return s;
}
void Repaint() { InvalidateRect(g.hwnd, nullptr, FALSE); }

// ------------------------------------------------------------------ settings

std::wstring IniPath() {
    static std::wstring path;
    if (!path.empty()) return path;
    wchar_t* appdata = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &appdata))) {
        path = std::wstring(appdata) + L"\\FluxOMT";
        CreateDirectoryW(path.c_str(), nullptr);
        path += L"\\settings.ini";
    }
    CoTaskMemFree(appdata);
    return path;
}
std::wstring IniGet(const wchar_t* sec, const wchar_t* key, const wchar_t* def) {
    wchar_t buf[1024];
    GetPrivateProfileStringW(sec, key, def, buf, ARRAYSIZE(buf), IniPath().c_str());
    return buf;
}
int IniGetInt(const wchar_t* sec, const wchar_t* key, int def) {
    return (int)GetPrivateProfileIntW(sec, key, def, IniPath().c_str());
}
void IniSet(const wchar_t* sec, const wchar_t* key, const std::wstring& v) {
    WritePrivateProfileStringW(sec, key, v.c_str(), IniPath().c_str());
}

void SaveSettings() {
    IniSet(L"video", L"name", WindowText(g.hName));
    IniSet(L"video", L"display", g.displayName);
    IniSet(L"video", L"resolution", std::to_wstring(g.sel[SelRes].sel));
    IniSet(L"video", L"fps", std::to_wstring(g.sel[SelFps].sel));
    IniSet(L"video", L"rate", std::to_wstring(g.sel[SelRate].sel));
    IniSet(L"video", L"customMbps", std::to_wstring(g.customMbps));
    IniSet(L"video", L"cursor", g.cursor ? L"1" : L"0");
    for (int i = 0; i < kAudioStrips; i++) {
        const std::wstring n = std::to_wstring(i);
        IniSet(L"audio", (L"device" + n).c_str(), g.strips[i].devId.empty() ? L"default" : g.strips[i].devId);
        IniSet(L"audio", (L"gain" + n).c_str(), std::to_wstring((int)std::lround(g.strips[i].gainDb * 10.0f)));
        IniSet(L"audio", (L"mute" + n).c_str(), g.strips[i].muted ? L"1" : L"0");
    }
}

// ------------------------------------------------------------------ bitrate presets

int CurrentOutputHeight() {
    const int r = g.sel[SelRes].sel;
    if (r > 0 && r < (int)ARRAYSIZE(kRes)) return kRes[r].h;
    for (const auto& d : g.displays)
        if (d.deviceName == g.displayName) return d.height;
    return g.displays.empty() ? 1080 : g.displays[0].height;
}
double CurrentFps() {
    const int i = std::clamp(g.sel[SelFps].sel, 0, (int)ARRAYSIZE(kFps) - 1);
    return (double)kFps[i].n / kFps[i].d;
}
// Targets follow the Open Media Transport quality tiers (defined at 60 fps), scaled to the frame rate.
double PresetMbps(int preset) {
    static const struct { int h; double lq, sq, hq; } table[] = {
        { 4320, 400, 600, 1200 }, { 2160, 200, 300, 600 }, { 1440, 120, 300, 450 },
        { 1080, 86, 200, 260 },   { 720, 45, 68, 136 },    { 0, 24, 36, 72 },
    };
    const int h = CurrentOutputHeight();
    double v = 260;
    for (const auto& row : table) {
        if (h >= row.h) {
            v = preset == 0 ? row.lq : preset == 1 ? row.sq : preset == 2 ? row.hq : row.hq * 2.0;
            break;
        }
    }
    return v * CurrentFps() / 60.0;
}
void UpdateRateField() {
    const int preset = g.sel[SelRate].sel;
    if (preset != kRateCustom) SetWindowTextW(g.hMbps, std::to_wstring((int)std::lround(PresetMbps(preset))).c_str());
    else SetWindowTextW(g.hMbps, std::to_wstring(g.customMbps).c_str());
    EnableWindow(g.hMbps, preset == kRateCustom && !g.live);
}

// ------------------------------------------------------------------ lists

void FillDisplays() {
    g.displays = EnumerateDisplays();
    Select& s = g.sel[SelDisplay];
    s.items.clear();
    s.sel = 0;
    for (size_t i = 0; i < g.displays.size(); i++) {
        s.items.push_back(g.displays[i].label);
        if (g.displays[i].deviceName == g.displayName) s.sel = (int)i;
    }
    if (!g.displays.empty()) g.displayName = g.displays[s.sel].deviceName;
}

void FillDevices(int i) {
    Strip& st = g.strips[i];
    Select& s = g.sel[SelDev0 + i];
    const AudioKind kind = StripKind(i);
    const auto devices = EnumerateAudioDevices(kind);
    const std::wstring def = DefaultAudioDeviceName(kind);
    s.items.clear();
    st.ids.clear();
    st.ids.push_back(L"off");
    s.items.push_back(L"Désactivé");
    st.ids.push_back(L"");
    s.items.push_back(def.empty() ? L"Par défaut" : L"Par défaut  —  " + def);
    for (const auto& d : devices) {
        st.ids.push_back(d.id);
        s.items.push_back(d.name);
    }
    s.sel = -1;
    for (size_t k = 0; k < st.ids.size(); k++)
        if (st.ids[k] == st.devId) { s.sel = (int)k; break; }
    if (s.sel < 0) {
        st.ids.push_back(st.devId);
        s.items.push_back(L"Périphérique déconnecté");
        s.sel = (int)st.ids.size() - 1;
    }
}

bool SelectEnabled(int id) { return id >= SelDev0 || !g.live; }

void OnSelect(int id, int index) {
    Select& s = g.sel[id];
    if (index < 0 || index >= (int)s.items.size()) return;
    s.sel = index;
    if (id == SelDisplay) {
        if (index < (int)g.displays.size()) g.displayName = g.displays[index].deviceName;
    } else if (id >= SelDev0) {
        const int i = id - SelDev0;
        g.strips[i].devId = g.strips[i].ids[index];
        g.audio.SetDevice(i, g.strips[i].devId);
    }
    UpdateRateField();
    SaveSettings();
    Repaint();
}

// ------------------------------------------------------------------ stream control

void StopStream() {
    if (!g.live) return;
    g.audio.Detach();
    g.video.Stop();
    if (g.sender) omt_send_destroy(g.sender);
    g.sender = nullptr;
    g.live = false;
    g.address.clear();
    g.fps = g.mbps = 0.0;
    SetThreadExecutionState(ES_CONTINUOUS);
    SetWindowDisplayAffinity(g.hwnd, WDA_NONE);
    EnableWindow(g.hName, TRUE);
    UpdateRateField();
    g.dirty = true;
}

void StartStream() {
    if (g.live) return;
    std::wstring name = WindowText(g.hName);
    while (!name.empty() && name.back() == L' ') name.pop_back();
    if (name.empty()) { name = L"FluxOMT"; SetWindowTextW(g.hName, name.c_str()); }

    VideoConfig cfg;
    cfg.displayName = g.displayName;
    const int r = std::clamp(g.sel[SelRes].sel, 0, (int)ARRAYSIZE(kRes) - 1);
    cfg.outW = kRes[r].w; cfg.outH = kRes[r].h;
    const int f = std::clamp(g.sel[SelFps].sel, 0, (int)ARRAYSIZE(kFps) - 1);
    cfg.fpsN = kFps[f].n; cfg.fpsD = kFps[f].d;
    const int preset = g.sel[SelRate].sel;
    if (preset == kRateCustom) {
        g.customMbps = std::clamp(_wtoi(WindowText(g.hMbps).c_str()), 5, 4000);
        cfg.mbps = g.customMbps;
        cfg.minQuality = 40;
    } else {
        cfg.mbps = PresetMbps(preset);
        cfg.dcShift = preset == 0 ? 3 : 0;
    }
    cfg.cursor = g.cursor;
    SaveSettings();

    g.sender = omt_send_create(Utf8(name).c_str(), OMTQuality_High);
    if (!g.sender) {
        MessageBoxW(g.hwnd, L"Impossible de créer l'émetteur OMT.\nVérifiez que les ports 6400 à 6600 sont libres.", L"FluxOMT", MB_ICONERROR);
        return;
    }
    OMTSenderInfo info{};
    strcpy_s(info.ProductName, "FluxOMT");
    strcpy_s(info.Manufacturer, "FluxOMT");
    strcpy_s(info.Version, "1.0.0");
    omt_send_setsenderinformation(g.sender, &info);

    const int64_t origin = QpcNow() + QpcFreq() / 20;
    std::wstring error;
    if (!g.video.Start(g.sender, cfg, origin, error)) {
        omt_send_destroy(g.sender);
        g.sender = nullptr;
        MessageBoxW(g.hwnd, error.c_str(), L"FluxOMT", MB_ICONERROR);
        return;
    }
    g.audio.Attach(g.sender, origin);

    char addr[OMT_MAX_STRING_LENGTH] = {};
    omt_send_getaddress(g.sender, addr, sizeof(addr));
    g.address = Wide(addr);

    g.live = true;
    g.liveSince = QpcNow();
    g.lastFrames = g.lastBytes = 0;
    g.lastStatsAt = QpcNow();
    g.fps = g.mbps = 0.0;
    // Keep the PC awake, and keep this window out of the picture so its meters never show up
    // in the stream nor wake the encoder on an otherwise still desktop.
    SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED);
    if (!g.showInCapture) SetWindowDisplayAffinity(g.hwnd, 0x00000011 /* WDA_EXCLUDEFROMCAPTURE */);
    EnableWindow(g.hName, FALSE);
    UpdateRateField();
    g.dirty = true;
}

// ------------------------------------------------------------------ drawing primitives

void Fill(const D2D1_RECT_F& r, uint32_t color, float alpha = 1.0f) {
    B->SetColor(Rgb(color, alpha));
    R->FillRectangle(r, B);
}
void Frame(const D2D1_RECT_F& r, uint32_t color) {
    Fill({ r.left, r.top, r.right, r.top + 1 }, color);
    Fill({ r.left, r.bottom - 1, r.right, r.bottom }, color);
    Fill({ r.left, r.top, r.left + 1, r.bottom }, color);
    Fill({ r.right - 1, r.top, r.right, r.bottom }, color);
}
void HLine(float x0, float x1, float y, uint32_t color = kLine) { Fill({ x0, y, x1, y + 1 }, color); }
void VLine(float x, float y0, float y1, uint32_t color = kLine) { Fill({ x, y0, x + 1, y1 }, color); }

void Text(const std::wstring& s, const D2D1_RECT_F& r, const Style& st, uint32_t color,
          DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING, float alpha = 1.0f) {
    if (!st.f || s.empty() || r.right <= r.left) return;
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(g.dw->CreateTextLayout(s.c_str(), (UINT32)s.size(), st.f, r.right - r.left, r.bottom - r.top, &layout))) return;
    const DWRITE_TEXT_RANGE all = { 0, (UINT32)s.size() };
    layout->SetTextAlignment(align);
    if (st.track != 0.0f) {
        ComPtr<IDWriteTextLayout1> l1;
        if (SUCCEEDED(layout.As(&l1))) l1->SetCharacterSpacing(0.0f, st.track, 0.0f, all);
    }
    if (st.tabular && g.tabular) layout->SetTypography(g.tabular, all);
    if (g.ellipsis) {
        const DWRITE_TRIMMING trim = { DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
        layout->SetTrimming(&trim, g.ellipsis);
    }
    B->SetColor(Rgb(color, alpha));
    R->DrawTextLayout({ r.left, r.top }, layout.Get(), B, D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

void Chevron(float cx, float cy, uint32_t color) {
    R->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    B->SetColor(Rgb(color));
    R->DrawLine({ cx - 4.0f, cy - 2.0f }, { cx, cy + 2.0f }, B, 1.3f);
    R->DrawLine({ cx, cy + 2.0f }, { cx + 4.0f, cy - 2.0f }, B, 1.3f);
    R->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
}

void DrawSelect(int id) {
    const Select& s = g.sel[id];
    const bool enabled = SelectEnabled(id);
    const bool open = g.pop.hwnd && g.pop.owner == id;
    if (enabled && (g.hoverSel == id || open)) Fill({ s.r.left - 8, s.r.top + 1, s.r.right, s.r.bottom }, kRaise);
    const std::wstring label = s.sel >= 0 && s.sel < (int)s.items.size() ? s.items[s.sel] : L"—";
    const bool off = id >= SelDev0 && g.strips[id - SelDev0].devId == L"off";
    Text(label, { s.r.left, s.r.top, s.r.right - 26, s.r.bottom }, g.sBody, !enabled ? kFaint : off ? kSub : kText);
    if (enabled) Chevron(s.r.right - 12, (s.r.top + s.r.bottom) * 0.5f, open ? kText : kSub);
}

// Segmented LED-style meter: 64 cells over 60 dB, with a peak-hold cell.
void Meter(float y0, float y1, float db, float holdDb, bool active) {
    const float step = 60.0f / kSegments;
    const int holdCell = holdDb > -59.5f ? std::clamp((int)((holdDb + 60.0f) / step), 0, kSegments - 1) : -1;
    for (int k = 0; k < kSegments; k++) {
        const float lower = -60.0f + k * step;
        const int zone = lower >= -9.0f ? 2 : lower >= -20.0f ? 1 : 0;
        const uint32_t lit[3] = { kGreen, kAmber, kRed };
        const uint32_t dim[3] = { kGreenDim, kAmberDim, kRedDim };
        const bool on = active && (db > lower || k == holdCell);
        const float x = kMeterX0 + k * 5.0f;
        Fill({ x, y0, x + 4.0f, y1 }, on ? lit[zone] : active ? dim[zone] : kOff);
    }
}

// French number formatting: decimal comma.
std::wstring Fr(const wchar_t* text) {
    std::wstring s = text;
    std::replace(s.begin(), s.end(), L'.', L',');
    return s;
}

std::wstring DbText(float db) {
    if (db <= kSilenceDb + 1.0f) return L"−∞ dB";
    wchar_t buf[32];
    swprintf_s(buf, L"%s%.1f dB", db > 0.05f ? L"+" : db < -0.05f ? L"−" : L"", std::fabs(db));
    return Fr(buf);
}

// ------------------------------------------------------------------ main paint

bool EnsureTarget() {
    if (g.rt) return true;
    RECT rc;
    GetClientRect(g.hwnd, &rc);
    const float dpi = 96.0f * g.scale;
    const auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), dpi, dpi);
    if (FAILED(g.d2d->CreateHwndRenderTarget(props, D2D1::HwndRenderTargetProperties(g.hwnd,
            D2D1::SizeU(rc.right - rc.left, rc.bottom - rc.top)), &g.rt))) return false;
    g.rt->CreateSolidColorBrush(Rgb(kText), &g.brush);
    return true;
}
void DiscardTarget() {
    if (g.brush) { g.brush->Release(); g.brush = nullptr; }
    if (g.rt) { g.rt->Release(); g.rt = nullptr; }
}

void Paint() {
    if (!EnsureTarget()) return;
    R = g.rt; B = g.brush;
    R->BeginDraw();
    R->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);      // everything is a crisp rectangle
    R->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    R->Clear(Rgb(kBg));

    // ---- header
    Text(L"FLUXOMT", { kL0, 0, 200, kHeader }, g.sBrand, kText);
    Text(g.live && !g.address.empty() ? g.address : L"Émetteur Open Media Transport",
         { 150, 1, 720, kHeader }, g.sBody, kSub);
    {
        const D2D1_RECT_F tally = { kR1 - 172, 14, kR1, 38 };
        if (g.live) {
            Fill(tally, kLive);
            const int64_t sec = (QpcNow() - g.liveSince) / QpcFreq();
            wchar_t buf[48];
            swprintf_s(buf, L"EN DIRECT   %02lld:%02lld:%02lld", sec / 3600, (sec / 60) % 60, sec % 60);
            Text(buf, tally, { g.sCaps.f, g.sCaps.track, true }, kWhite, DWRITE_TEXT_ALIGNMENT_CENTER);
        } else {
            Frame(tally, kLineHi);
            Text(L"HORS LIGNE", tally, g.sCaps, kSub, DWRITE_TEXT_ALIGNMENT_CENTER);
        }
    }
    HLine(0, kW, kHeader);
    VLine(kDivider, kHeader + 1, kH);

    // ---- video
    Text(L"VIDÉO", { kL0, 64, kL1, 88 }, g.sCaps, kText);
    const wchar_t* labels[6] = { L"NOM DU FLUX", L"ÉCRAN", L"RÉSOLUTION", L"IMAGES / S", L"DÉBIT", L"CURSEUR" };
    for (int i = 0; i < 6; i++) {
        HLine(kL0, kL1, RowY(i));
        Text(labels[i], { kL0, RowY(i), kValX - 8, RowY(i) + kRowH }, g.sCaps, kSub);
    }
    HLine(kL0, kL1, RowY(6));
    for (int id = SelDisplay; id <= SelRate; id++) DrawSelect(id);
    {
        const float y = RowY(4);
        const bool custom = g.sel[SelRate].sel == kRateCustom && !g.live;
        if (custom) Frame({ 356, y + 7, 418, y + 31 }, kLineHi);
        Text(L"Mb/s", { 426, y, kL1, y + kRowH }, g.sBody, kSub);
    }
    {
        const float a = g.live ? 0.35f : 1.0f;
        const D2D1_RECT_F& on = g.cursor ? kCursorOn : kCursorOff;
        const D2D1_RECT_F& off = g.cursor ? kCursorOff : kCursorOn;
        Fill(on, kWhite, a);
        Frame(off, kLine);
        Text(L"AFFICHÉ", kCursorOn, g.sCaps, g.cursor ? kBlack : kSub, DWRITE_TEXT_ALIGNMENT_CENTER);
        Text(L"MASQUÉ", kCursorOff, g.sCaps, g.cursor ? kSub : kBlack, DWRITE_TEXT_ALIGNMENT_CENTER);
    }

    // ---- start / stop
    {
        const uint32_t c = g.live ? (g.hoverStart ? kLiveHi : kLive) : (g.hoverStart ? 0xD6D6D6 : kWhite);
        Fill(kStartRect, c, g.pressStart ? 0.8f : 1.0f);
        Text(g.live ? L"ARRÊTER LE FLUX" : L"DÉMARRER LE FLUX", kStartRect, g.sButton, g.live ? kWhite : kBlack,
             DWRITE_TEXT_ALIGNMENT_CENTER);
    }

    // ---- stream state
    Text(L"ÉTAT DU FLUX", { kL0, 400, kL1, 424 }, g.sCaps, kText);
    {
        std::wstring v[6] = { L"—", L"—", L"—", L"—", L"—", L"—" };
        if (g.live) {
            wchar_t buf[64];
            swprintf_s(buf, L"%.2f", g.fps); v[0] = Fr(buf);
            swprintf_s(buf, L"%.0f Mb/s", g.mbps); v[1] = buf;
            swprintf_s(buf, L"%.1f ms", g.video.stats.encodeMicros.load() / 1000.0); v[2] = Fr(buf);
            v[3] = std::to_wstring(omt_send_connections(g.sender));
            v[4] = std::to_wstring(g.video.stats.framesDropped.load() + g.video.stats.ticksLate.load());
            const int w = g.video.stats.width.load(), h = g.video.stats.height.load();
            if (w > 0) { swprintf_s(buf, L"%d × %d", w, h); v[5] = buf; }
        }
        const wchar_t* caps[6] = { L"IMAGES / S", L"DÉBIT", L"ENCODAGE", L"CONNEXIONS", L"IMAGES PERDUES", L"SORTIE" };
        const float cw = (kL1 - kL0) / 3.0f;
        for (int i = 0; i < 6; i++) {
            const float x = kL0 + (i % 3) * cw, y = 428.0f + (i / 3) * 56.0f;
            if (i % 3 == 0) HLine(kL0, kL1, y);
            Text(caps[i], { x, y + 8, x + cw - 8, y + 24 }, g.sCaps, kSub);
            Text(v[i], { x, y + 24, x + cw - 8, y + 52 }, g.sBig, g.live ? kText : kFaint);
        }
    }

    // ---- audio
    Text(L"AUDIO", { kR0, 64, kR1, 88 }, g.sCaps, kText);
    Text(L"48 KHZ   STÉRÉO   LIMITEUR −1 DBFS", { kR0 + 80, 64, kR1, 88 }, g.sCaps, kFaint, DWRITE_TEXT_ALIGNMENT_TRAILING);
    for (int i = 0; i < kAudioStrips; i++) {
        const Strip& s = g.strips[i];
        const float t = StripTop(i);
        const bool enabled = s.devId != L"off";
        const bool active = enabled && g.audio.StripOpen(i) && !s.muted;
        HLine(kR0, kR1, t);
        Text(kStripNames[i], { kR0, t + 6, kR0 + 108, t + 38 }, g.sCaps, enabled ? kText : kFaint);
        DrawSelect(SelDev0 + i);

        const D2D1_RECT_F mr = MuteRect(i);
        if (s.muted) Fill(mr, kLive);
        else { if (g.hoverMute == i) Fill(mr, kRaise); Frame(mr, enabled ? kLineHi : kLine); }
        Text(L"M", mr, g.sCaps, s.muted ? kWhite : enabled ? kText : kFaint, DWRITE_TEXT_ALIGNMENT_CENTER);

        Meter(t + 46, t + 52, s.level[0], s.hold[0], active);
        Meter(t + 55, t + 61, s.level[1], s.hold[1], active);

        const float cy = t + 70;
        const float tx = std::round(kMeterX0 + (kMeterX1 - kMeterX0 - 1) * FaderPos(s.gainDb));
        const float zx = std::round(kMeterX0 + (kMeterX1 - kMeterX0 - 1) * FaderPos(0.0f));
        Fill({ kMeterX0, cy, kMeterX1 - 1, cy + 1 }, kLineHi);
        if (enabled) Fill({ kMeterX0, cy, tx, cy + 1 }, kText);
        Fill({ zx, cy - 4, zx + 1, cy + 5 }, kFaint);
        Fill({ tx - 3, cy - 7, tx + 3, cy + 8 }, enabled ? kWhite : kFaint);

        Text(DbText(s.gainDb), { kMeterX1, t + 46, kR1, t + 74 }, g.sNum, enabled ? kText : kFaint, DWRITE_TEXT_ALIGNMENT_TRAILING);
    }
    {
        const float t = StripTop(kAudioStrips);
        HLine(kR0, kR1, t);
        Text(L"MIX", { kR0, t + 10, kR0 + 36, t + 34 }, g.sCaps, kText);
        Meter(t + 14, t + 20, g.master[0], g.masterHold[0], true);
        Meter(t + 23, t + 29, g.master[1], g.masterHold[1], true);
        const bool limiting = g.limiterDb < -0.3f;
        wchar_t buf[32];
        swprintf_s(buf, L"LIM −%.1f", std::fabs(g.limiterDb));
        Text(limiting ? Fr(buf) : L"LIM", { kMeterX1, t + 10, kR1, t + 34 }, { g.sCaps.f, g.sCaps.track, true },
             limiting ? kAmber : kFaint, DWRITE_TEXT_ALIGNMENT_TRAILING);
        const int marks[] = { -60, -50, -40, -30, -20, -9, 0 };
        for (int m : marks) {
            const float x = kMeterX0 + (kMeterX1 - kMeterX0 - 1) * ((m + 60) / 60.0f);
            Fill({ std::round(x), t + 33, std::round(x) + 1, t + 37 }, kFaint);
            swprintf_s(buf, L"%d", m);
            Text(buf, { x - 20, t + 38, x + 21, t + 54 }, g.sSmall, kSub, DWRITE_TEXT_ALIGNMENT_CENTER);
        }
    }

    if (R->EndDraw() == D2DERR_RECREATE_TARGET) DiscardTarget();
}

// ------------------------------------------------------------------ popup list

void ClosePopup() {
    Popup& p = g.pop;
    if (!p.hwnd) return;
    p.closing = true;
    HWND h = p.hwnd;
    p.hwnd = nullptr;
    if (GetCapture() == h) ReleaseCapture();
    if (p.brush) { p.brush->Release(); p.brush = nullptr; }
    if (p.rt) { p.rt->Release(); p.rt = nullptr; }
    DestroyWindow(h);
    p.owner = -1;
    p.closing = false;
    Repaint();
}

int PopupHit(int xPx, int yPx) {
    const Popup& p = g.pop;
    RECT rc;
    GetClientRect(p.hwnd, &rc);
    if (xPx < 0 || yPx < 0 || xPx >= rc.right || yPx >= rc.bottom) return -1;
    const int row = (int)((yPx / g.scale - 1.0f) / kItemH);
    const int idx = p.scroll + row;
    return row >= 0 && row < p.rows && idx < (int)g.sel[p.owner].items.size() ? idx : -1;
}

void PaintPopup() {
    Popup& p = g.pop;
    RECT rc;
    GetClientRect(p.hwnd, &rc);
    if (!p.rt) {
        const float dpi = 96.0f * g.scale;
        const auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), dpi, dpi);
        if (FAILED(g.d2d->CreateHwndRenderTarget(props, D2D1::HwndRenderTargetProperties(p.hwnd,
                D2D1::SizeU(rc.right, rc.bottom)), &p.rt))) return;
        p.rt->CreateSolidColorBrush(Rgb(kText), &p.brush);
    }
    R = p.rt; B = p.brush;
    const float w = rc.right / g.scale, h = rc.bottom / g.scale;
    R->BeginDraw();
    R->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
    R->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    R->Clear(Rgb(0x111111));
    const Select& s = g.sel[p.owner];
    for (int row = 0; row < p.rows; row++) {
        const int idx = p.scroll + row;
        if (idx >= (int)s.items.size()) break;
        const float y = 1.0f + row * kItemH;
        const bool hot = idx == p.hover;
        if (hot) Fill({ 1, y, w - 1, y + kItemH }, kWhite);
        if (idx == s.sel) Fill({ 10, y + kItemH / 2 - 2, 14, y + kItemH / 2 + 2 }, hot ? kBlack : kText);
        Text(s.items[idx], { 24, y, w - 12, y + kItemH }, g.sBody, hot ? kBlack : kText);
    }
    if ((int)s.items.size() > p.rows) {     // scroll position
        const float track = h - 2.0f, len = track * p.rows / s.items.size();
        const float top = 1.0f + (track - len) * p.scroll / (float)(s.items.size() - p.rows);
        Fill({ w - 4, top, w - 2, top + len }, kFaint);
    }
    Frame({ 0, 0, w, h }, kLineHi);
    if (R->EndDraw() == D2DERR_RECREATE_TARGET) {
        p.brush->Release(); p.brush = nullptr;
        p.rt->Release(); p.rt = nullptr;
    }
}

LRESULT CALLBACK PopupProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    Popup& p = g.pop;
    switch (msg) {
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(hwnd, &ps);
        if (p.hwnd == hwnd) PaintPopup();
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_MOUSEMOVE: {
        if (p.hwnd != hwnd) break;
        const int idx = PopupHit(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
        if (idx != p.hover) { p.hover = idx; InvalidateRect(hwnd, nullptr, FALSE); }
        return 0;
    }
    case WM_LBUTTONDOWN:
    case WM_RBUTTONDOWN: {
        if (p.hwnd != hwnd) break;
        const int idx = msg == WM_LBUTTONDOWN ? PopupHit(GET_X_LPARAM(lp), GET_Y_LPARAM(lp)) : -1;
        const int owner = p.owner;
        ClosePopup();
        if (idx >= 0) OnSelect(owner, idx);
        return 0;
    }
    case WM_MOUSEWHEEL: {
        if (p.hwnd != hwnd) break;
        const int count = (int)g.sel[p.owner].items.size();
        const int next = std::clamp(p.scroll + (GET_WHEEL_DELTA_WPARAM(wp) > 0 ? -2 : 2), 0, std::max(0, count - p.rows));
        if (next != p.scroll) { p.scroll = next; InvalidateRect(hwnd, nullptr, FALSE); }
        return 0;
    }
    case WM_CAPTURECHANGED:
        if (p.hwnd == hwnd && !p.closing) ClosePopup();
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void OpenPopup(int id) {
    ClosePopup();
    if (id == SelDisplay) FillDisplays();
    if (id >= SelDev0) FillDevices(id - SelDev0);
    const Select& s = g.sel[id];
    if (s.items.empty()) return;
    Popup& p = g.pop;
    p.owner = id;
    p.hover = s.sel;
    p.rows = std::min((int)s.items.size(), kMaxVisibleItems);
    p.scroll = std::clamp(s.sel - p.rows / 2, 0, (int)s.items.size() - p.rows);

    // wide enough to show every entry in full
    float widest = 0.0f;
    for (const auto& item : s.items) {
        ComPtr<IDWriteTextLayout> layout;
        DWRITE_TEXT_METRICS tm{};
        if (SUCCEEDED(g.dw->CreateTextLayout(item.c_str(), (UINT32)item.size(), g.sBody.f, 4000.0f, kItemH, &layout)) &&
            SUCCEEDED(layout->GetMetrics(&tm)))
            widest = std::max(widest, tm.widthIncludingTrailingWhitespace);
    }
    const int w = Px(std::clamp(widest + 48.0f, std::max(s.r.right - s.r.left + 8.0f, 200.0f), 640.0f));
    const int h = Px(p.rows * kItemH + 2.0f);
    POINT pt = { Px(s.r.left - 8.0f), Px(s.r.bottom) };
    ClientToScreen(g.hwnd, &pt);
    MONITORINFO mi{ sizeof(mi) };
    if (GetMonitorInfoW(MonitorFromWindow(g.hwnd, MONITOR_DEFAULTTONEAREST), &mi)) {
        if (pt.y + h > mi.rcWork.bottom) {
            POINT top = { 0, Px(s.r.top) };
            ClientToScreen(g.hwnd, &top);
            pt.y = top.y - h;
        }
        if (pt.x + w > mi.rcWork.right) pt.x = mi.rcWork.right - w;
    }
    p.hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE, L"FluxOMTPopup", L"", WS_POPUP,
                             pt.x, pt.y, w, h, g.hwnd, nullptr, g.inst, nullptr);
    if (!p.hwnd) { p.owner = -1; return; }
    const int square = 1;   // DWMWCP_DONOTROUND
    DwmSetWindowAttribute(p.hwnd, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &square, sizeof(square));
    if (g.live && !g.showInCapture) SetWindowDisplayAffinity(p.hwnd, 0x00000011);
    ShowWindow(p.hwnd, SW_SHOWNOACTIVATE);
    SetCapture(p.hwnd);
    Repaint();
}

// ------------------------------------------------------------------ meters & stats

void Ballistics(float peakLinear, float& level, float& hold, int64_t& holdAt, float dt, int64_t now) {
    const float db = LinearToDb(peakLinear);
    const float before = level, holdBefore = hold;
    level = std::max(db, level - 36.0f * dt);
    if (level < kSilenceDb) level = kSilenceDb;
    if (db >= hold) { hold = db; holdAt = now; }
    else if (now - holdAt > QpcFreq() * 3 / 2) hold = std::max(kSilenceDb, hold - 36.0f * dt);
    if (std::fabs(level - before) > 0.05f || std::fabs(hold - holdBefore) > 0.05f) {
        if (level > -61.0f || before > -61.0f || hold > -61.0f) g.dirty = true;
    }
}

void UpdateMeters() {
    const int64_t now = QpcNow();
    const float dt = g.lastMeterAt ? std::min(0.25f, (float)(now - g.lastMeterAt) / QpcFreq()) : 0.033f;
    g.lastMeterAt = now;
    for (int i = 0; i < kAudioStrips; i++) {
        float l, r;
        g.audio.ReadStripPeak(i, l, r);
        Strip& s = g.strips[i];
        Ballistics(l, s.level[0], s.hold[0], s.holdAt[0], dt, now);
        Ballistics(r, s.level[1], s.hold[1], s.holdAt[1], dt, now);
    }
    float l, r;
    g.audio.ReadMasterPeak(l, r);
    Ballistics(l, g.master[0], g.masterHold[0], g.masterHoldAt[0], dt, now);
    Ballistics(r, g.master[1], g.masterHold[1], g.masterHoldAt[1], dt, now);
    const float lim = LinearToDb(g.audio.ReadLimiterGain());
    const float before = g.limiterDb;
    g.limiterDb = std::min(lim, std::min(0.0f, g.limiterDb + 12.0f * dt));
    if (std::fabs(before - g.limiterDb) > 0.05f) g.dirty = true;
}

void UpdateStats() {
    if (!g.live) return;
    const int64_t now = QpcNow();
    const double dt = (double)(now - g.lastStatsAt) / QpcFreq();
    if (dt < 0.2) return;
    const uint64_t frames = g.video.stats.framesSent.load(), bytes = g.video.stats.bytesSent.load();
    g.fps = (double)(frames - g.lastFrames) / dt;
    g.mbps = (double)(bytes - g.lastBytes) * 8.0 / dt / 1'000'000.0;
    g.lastFrames = frames; g.lastBytes = bytes; g.lastStatsAt = now;
    g.dirty = true;
}

// ------------------------------------------------------------------ window

void Layout() {
    if (g.font) DeleteObject(g.font);
    g.font = CreateFontW(-Px(14.0f), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                         CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, kFont);
    SendMessageW(g.hName, WM_SETFONT, (WPARAM)g.font, TRUE);
    SendMessageW(g.hMbps, WM_SETFONT, (WPARAM)g.font, TRUE);
    SetWindowPos(g.hName, nullptr, Px(kValX), Px(RowY(0) + 10), Px(kL1 - kValX), Px(19), SWP_NOZORDER | SWP_NOACTIVATE);
    SetWindowPos(g.hMbps, nullptr, Px(362), Px(RowY(4) + 10), Px(50), Px(19), SWP_NOZORDER | SWP_NOACTIVATE);
}

void InitSelectRects() {
    g.sel[SelDisplay].r = { kValX, RowY(1), kL1, RowY(1) + kRowH };
    g.sel[SelRes].r     = { kValX, RowY(2), kL1, RowY(2) + kRowH };
    g.sel[SelFps].r     = { kValX, RowY(3), kL1, RowY(3) + kRowH };
    g.sel[SelRate].r    = { kValX, RowY(4), 344,  RowY(4) + kRowH };
    for (int i = 0; i < kAudioStrips; i++) {
        const float t = StripTop(i);
        g.sel[SelDev0 + i].r = { kR0 + 116, t + 6, kR1, t + 38 };
    }
}

void SetStripGain(int i, float db) {
    Strip& s = g.strips[i];
    if (db > kSilenceDb + 1.0f) db = std::clamp(db, kFaderMinDb, kFaderMaxDb);
    if (std::fabs(db) < 0.35f) db = 0.0f;       // gentle snap to unity
    s.gainDb = db;
    g.audio.SetGain(i, DbToLinear(db));
    g.dirty = true;
}
void DragFader(int i, float x) { SetStripGain(i, FaderDb((x - kMeterX0) / (kMeterX1 - kMeterX0 - 1))); }

void OnCreate() {
    g.bgBrush = CreateSolidBrush(Gdi(kBg));
    g.hName = CreateWindowExW(0, WC_EDITW, nullptr, WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                              0, 0, 10, 10, g.hwnd, (HMENU)(INT_PTR)IDC_NAME, g.inst, nullptr);
    SendMessageW(g.hName, EM_SETLIMITTEXT, 60, 0);
    g.hMbps = CreateWindowExW(0, WC_EDITW, nullptr, WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL | ES_NUMBER | ES_RIGHT,
                              0, 0, 10, 10, g.hwnd, (HMENU)(INT_PTR)IDC_MBPS, g.inst, nullptr);
    SendMessageW(g.hMbps, EM_SETLIMITTEXT, 4, 0);

    InitSelectRects();
    for (const auto& r : kRes) g.sel[SelRes].items.push_back(r.label);
    for (const auto& f : kFps) g.sel[SelFps].items.push_back(f.label);
    for (const auto* r : kRates) g.sel[SelRate].items.push_back(r);

    SetWindowTextW(g.hName, IniGet(L"video", L"name", L"FluxOMT").c_str());
    g.displayName = IniGet(L"video", L"display", L"");
    g.sel[SelRes].sel = std::clamp(IniGetInt(L"video", L"resolution", 0), 0, (int)ARRAYSIZE(kRes) - 1);
    g.sel[SelFps].sel = std::clamp(IniGetInt(L"video", L"fps", 0), 0, (int)ARRAYSIZE(kFps) - 1);
    g.sel[SelRate].sel = std::clamp(IniGetInt(L"video", L"rate", 2), 0, kRateCustom);
    g.customMbps = std::clamp(IniGetInt(L"video", L"customMbps", 200), 5, 4000);
    g.cursor = IniGetInt(L"video", L"cursor", 1) != 0;
    FillDisplays();
    UpdateRateField();

    const wchar_t* defaults[kAudioStrips] = { L"default", L"off", L"default", L"off" };
    for (int i = 0; i < kAudioStrips; i++) {
        const std::wstring n = std::to_wstring(i);
        Strip& s = g.strips[i];
        s.devId = IniGet(L"audio", (L"device" + n).c_str(), defaults[i]);
        if (s.devId == L"default") s.devId.clear();
        s.gainDb = IniGetInt(L"audio", (L"gain" + n).c_str(), 0) / 10.0f;
        if (s.gainDb < kFaderMinDb) s.gainDb = kSilenceDb;
        s.gainDb = std::min(s.gainDb, kFaderMaxDb);
        s.muted = IniGetInt(L"audio", (L"mute" + n).c_str(), 0) != 0;
        FillDevices(i);
        g.audio.SetDevice(i, s.devId);
        g.audio.SetGain(i, DbToLinear(s.gainDb));
        g.audio.SetMuted(i, s.muted);
    }
    g.audio.Start();

    Layout();
    SetTimer(g.hwnd, kTimerMeters, 33, nullptr);
    SetTimer(g.hwnd, kTimerStats, 500, nullptr);
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE:
        g.hwnd = hwnd;
        OnCreate();
        return 0;

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(hwnd, &ps);
        Paint();
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_SIZE:
        if (g.rt) g.rt->Resize(D2D1::SizeU(LOWORD(lp), HIWORD(lp)));
        return 0;

    case WM_DPICHANGED: {
        ClosePopup();
        g.scale = HIWORD(wp) / 96.0f;
        const RECT* r = reinterpret_cast<const RECT*>(lp);
        SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        DiscardTarget();
        Layout();
        Repaint();
        return 0;
    }

    case WM_TIMER:
        if (wp == kTimerMeters) UpdateMeters();
        else if (wp == kTimerStats) UpdateStats();
        if (g.dirty && !IsIconic(hwnd)) {
            g.dirty = false;
            Repaint();
        }
        return 0;

    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORSTATIC: {
        HDC dc = (HDC)wp;
        SetTextColor(dc, Gdi(kText));
        SetBkColor(dc, Gdi(kBg));
        return (LRESULT)g.bgBrush;
    }

    case WM_COMMAND:
        if (LOWORD(wp) == IDC_MBPS && HIWORD(wp) == EN_KILLFOCUS && g.sel[SelRate].sel == kRateCustom) {
            g.customMbps = std::clamp(_wtoi(WindowText(g.hMbps).c_str()), 5, 4000);
            SetWindowTextW(g.hMbps, std::to_wstring(g.customMbps).c_str());
            SaveSettings();
        }
        return 0;

    case WM_ACTIVATEAPP:
        if (!wp) ClosePopup();
        return 0;

    case WM_KEYDOWN:
        if (wp == VK_ESCAPE) ClosePopup();
        return 0;

    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK: {
        const float x = GET_X_LPARAM(lp) / g.scale, y = GET_Y_LPARAM(lp) / g.scale;
        SetFocus(hwnd);
        if (In(kStartRect, x, y)) {
            g.pressStart = true;
            SetCapture(hwnd);
        } else if ((In(kCursorOn, x, y) || In(kCursorOff, x, y)) && !g.live) {
            g.cursor = In(kCursorOn, x, y);
            SaveSettings();
        } else {
            for (int id = 0; id < SelCount; id++) {
                const D2D1_RECT_F& r = g.sel[id].r;
                if (SelectEnabled(id) && In({ r.left - 8, r.top, r.right, r.bottom }, x, y)) { OpenPopup(id); return 0; }
            }
            for (int i = 0; i < kAudioStrips; i++) {
                if (In(MuteRect(i), x, y)) {
                    g.strips[i].muted = !g.strips[i].muted;
                    g.audio.SetMuted(i, g.strips[i].muted);
                    SaveSettings();
                } else if (In(FaderHit(i), x, y)) {
                    if (msg == WM_LBUTTONDBLCLK) {
                        SetStripGain(i, 0.0f);
                        SaveSettings();
                    } else {
                        g.dragStrip = i;
                        SetCapture(hwnd);
                        DragFader(i, x);
                    }
                }
            }
        }
        Repaint();
        return 0;
    }

    case WM_MOUSEMOVE: {
        const float x = GET_X_LPARAM(lp) / g.scale, y = GET_Y_LPARAM(lp) / g.scale;
        if (g.dragStrip >= 0) {
            DragFader(g.dragStrip, x);
            Repaint();
            return 0;
        }
        int hoverSel = -1, hoverMute = -1;
        for (int id = 0; id < SelCount; id++) {
            const D2D1_RECT_F& r = g.sel[id].r;
            if (SelectEnabled(id) && In({ r.left - 8, r.top, r.right, r.bottom }, x, y)) hoverSel = id;
        }
        for (int i = 0; i < kAudioStrips; i++)
            if (In(MuteRect(i), x, y)) hoverMute = i;
        const bool hoverStart = In(kStartRect, x, y);
        if (hoverSel != g.hoverSel || hoverMute != g.hoverMute || hoverStart != g.hoverStart) {
            g.hoverSel = hoverSel; g.hoverMute = hoverMute; g.hoverStart = hoverStart;
            Repaint();
            TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
            TrackMouseEvent(&tme);
        }
        return 0;
    }

    case WM_MOUSELEAVE:
        if (g.hoverSel >= 0 || g.hoverMute >= 0 || g.hoverStart) {
            g.hoverSel = g.hoverMute = -1;
            g.hoverStart = false;
            Repaint();
        }
        return 0;

    case WM_LBUTTONUP: {
        const float x = GET_X_LPARAM(lp) / g.scale, y = GET_Y_LPARAM(lp) / g.scale;
        if (g.dragStrip >= 0) {
            g.dragStrip = -1;
            ReleaseCapture();
            SaveSettings();
        } else if (g.pressStart) {
            g.pressStart = false;
            ReleaseCapture();
            if (In(kStartRect, x, y)) {
                if (g.live) StopStream(); else StartStream();
            }
        }
        Repaint();
        return 0;
    }

    case WM_MOUSEWHEEL: {
        if (g.pop.hwnd) return SendMessageW(g.pop.hwnd, msg, wp, lp);
        POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ScreenToClient(hwnd, &pt);
        const float x = pt.x / g.scale, y = pt.y / g.scale;
        for (int i = 0; i < kAudioStrips; i++) {
            const float t = StripTop(i);
            if (In({ kMeterX0 - 8, t + 40, kR1, t + kStripH }, x, y)) {
                const float step = GET_WHEEL_DELTA_WPARAM(wp) > 0 ? 1.0f : -1.0f;
                const float cur = g.strips[i].gainDb <= kSilenceDb + 1.0f ? kFaderMinDb - 1.0f : g.strips[i].gainDb;
                float next = std::round(cur) + step;
                if (next < kFaderMinDb) next = kSilenceDb;
                SetStripGain(i, next);
                SaveSettings();
                Repaint();
            }
        }
        return 0;
    }

    case kMsgAutoStart:
        StartStream();
        Repaint();
        return 0;

    case WM_CLOSE:
        ClosePopup();
        StopStream();
        SaveSettings();
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        KillTimer(hwnd, kTimerMeters);
        KillTimer(hwnd, kTimerStats);
        g.audio.Stop();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// Scheduling: this process must keep its cadence even when minimised or when a game owns the GPU.
void TuneProcess() {
    timeBeginPeriod(1);
    SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);

    PROCESS_POWER_THROTTLING_STATE throttle{};
    throttle.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    throttle.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | 0x4 /* IGNORE_TIMER_RESOLUTION */;
    throttle.StateMask = 0;     // never throttle us, never coarsen our timers
    if (!SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &throttle, sizeof(throttle))) {
        throttle.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
        SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &throttle, sizeof(throttle));
    }

    if (HMODULE gdi = GetModuleHandleW(L"gdi32.dll")) {
        using SetGpuPriorityFn = LONG (WINAPI*)(HANDLE, int);
        if (auto fn = reinterpret_cast<SetGpuPriorityFn>(GetProcAddress(gdi, "D3DKMTSetProcessSchedulingPriorityClass")))
            fn(GetCurrentProcess(), 4 /* D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH */);
    }
}

Style MakeStyle(float size, DWRITE_FONT_WEIGHT weight, float track, bool tabular) {
    Style st;
    st.track = track;
    st.tabular = tabular;
    g.dw->CreateTextFormat(kFont, nullptr, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"fr-fr", &st.f);
    if (st.f) {
        st.f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        st.f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }
    return st;
}

} // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
    HANDLE single = CreateMutexW(nullptr, TRUE, L"FluxOMT.SingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (HWND other = FindWindowW(L"FluxOMTWindow", nullptr)) {
            ShowWindow(other, SW_RESTORE);
            SetForegroundWindow(other);
        }
        return 0;
    }
    g.inst = inst;
    g.showInCapture = wcsstr(GetCommandLineW(), L"--show-in-capture") != nullptr;
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    TuneProcess();

    D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &g.d2d);
    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(&g.dw));
    if (!g.d2d || !g.dw) return 1;
    g.sBrand  = MakeStyle(15.0f, DWRITE_FONT_WEIGHT_BOLD, 3.2f, false);
    g.sCaps   = MakeStyle(11.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, 1.3f, false);
    g.sBody   = MakeStyle(14.0f, DWRITE_FONT_WEIGHT_NORMAL, 0.0f, false);
    g.sNum    = MakeStyle(13.0f, DWRITE_FONT_WEIGHT_NORMAL, 0.0f, true);
    g.sSmall  = MakeStyle(10.5f, DWRITE_FONT_WEIGHT_NORMAL, 0.0f, true);
    g.sBig    = MakeStyle(21.0f, DWRITE_FONT_WEIGHT_SEMI_LIGHT, 0.0f, true);
    g.sButton = MakeStyle(13.0f, DWRITE_FONT_WEIGHT_BOLD, 2.4f, false);
    if (SUCCEEDED(g.dw->CreateTypography(&g.tabular)))
        g.tabular->AddFontFeature({ DWRITE_FONT_FEATURE_TAG_TABULAR_FIGURES, 1 });
    if (g.sBody.f) g.dw->CreateEllipsisTrimmingSign(g.sBody.f, &g.ellipsis);

    WNDCLASSEXW wc{ sizeof(wc) };
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hIconSm = wc.hIcon;
    wc.lpszClassName = L"FluxOMTWindow";
    RegisterClassExW(&wc);

    WNDCLASSEXW pc{ sizeof(pc) };
    pc.lpfnWndProc = PopupProc;
    pc.hInstance = inst;
    pc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    pc.lpszClassName = L"FluxOMTPopup";
    RegisterClassExW(&pc);

    g.scale = GetDpiForSystem() / 96.0f;
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
    RECT r = { 0, 0, Px(kW), Px(kH) };
    AdjustWindowRectExForDpi(&r, style, FALSE, 0, GetDpiForSystem());
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"FluxOMT", style, CW_USEDEFAULT, CW_USEDEFAULT,
                                r.right - r.left, r.bottom - r.top, nullptr, nullptr, inst, nullptr);
    if (!hwnd) return 1;

    // dark, square window chrome that matches the panel
    const BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
    const int square = 1;       // DWMWCP_DONOTROUND
    DwmSetWindowAttribute(hwnd, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &square, sizeof(square));
    const COLORREF caption = Gdi(kBg), border = Gdi(kLine), captionText = Gdi(kSub);
    DwmSetWindowAttribute(hwnd, 34 /* DWMWA_BORDER_COLOR */, &border, sizeof(border));
    DwmSetWindowAttribute(hwnd, 35 /* DWMWA_CAPTION_COLOR */, &caption, sizeof(caption));
    DwmSetWindowAttribute(hwnd, 36 /* DWMWA_TEXT_COLOR */, &captionText, sizeof(captionText));

    const float actual = GetDpiForWindow(hwnd) / 96.0f;
    if (std::fabs(actual - g.scale) > 0.01f) {
        g.scale = actual;
        RECT rr = { 0, 0, Px(kW), Px(kH) };
        AdjustWindowRectExForDpi(&rr, style, FALSE, 0, GetDpiForWindow(hwnd));
        SetWindowPos(hwnd, nullptr, 0, 0, rr.right - rr.left, rr.bottom - rr.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        Layout();
    }
    ShowWindow(hwnd, show);
    UpdateWindow(hwnd);

    // "FluxOMT.exe --start" goes live immediately (handy for a shortcut in the Startup folder).
    if (wcsstr(GetCommandLineW(), L"--start")) PostMessageW(hwnd, kMsgAutoStart, 0, 0);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    omt_shutdown();
    timeEndPeriod(1);
    DiscardTarget();
    if (single) CloseHandle(single);
    CoUninitialize();
    return 0;
}
