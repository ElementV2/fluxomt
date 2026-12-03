// FluxOMT - main window and application glue. The interface is built from the controls in ui.h
// (Direct2D / DirectWrite, no UI framework); the engines are in video.cpp, audio.cpp, camera.cpp.
#include "common.h"
#include "audio.h"
#include "camera.h"
#include "obs.h"
#include "ui.h"
#include "version.h"
#include "video.h"
#include "libomt.h"

#include <objbase.h>
#include <mmsystem.h>
#include <shlobj.h>
#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cwctype>
#include <mutex>
#include <thread>

namespace {

using ui::Font;
using ui::Rect;
using ui::Weight;

constexpr float kFaderMinDb = -48.0f, kSilenceDb = -100.0f;
constexpr int   kFaderSteps = 600;                 // 0.1 dB per step, 0 = silence
constexpr int   kFaderUnity = 480;                 // 0 dB
constexpr UINT_PTR kMeterTimer = 1, kStatsTimer = 2, kStartupTimer = 3, kSaveTimer = 4;
constexpr UINT kMsgStart = WM_APP + 2;             // a second launch with --start asks this instance to go live
constexpr UINT kMsgDevicesChanged = WM_APP + 3;    // the device lists were refreshed in the background

// window geometry, in device-independent pixels
constexpr float kW = 910.0f, kH = 594.0f;
constexpr float kLeft = 20.0f, kLeftW = 410.0f, kRight = 450.0f, kRightW = 440.0f;
constexpr float kTop = 66.0f, kRow = 40.0f, kStateTop = 348.0f, kStateRow = 30.0f, kStrip = 80.0f;
constexpr float kBarY = 548.0f;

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
const int kDelays[] = { 0, 20, 40, 60, 80, 100, 150, 200, 250, 300 };
const wchar_t* const kStripNames[kAudioStrips] = { L"Son du PC", L"Son du PC 2", L"Micro", L"Micro 2" };

float DbToLinear(float db) { return db <= kSilenceDb + 1.0f ? 0.0f : std::pow(10.0f, db / 20.0f); }
float LinearToDb(float v) { return v <= 1e-5f ? kSilenceDb : 20.0f * std::log10(v); }
float FaderToDb(int v) { return v <= 0 ? kSilenceDb : kFaderMinDb + v / 10.0f; }
int   DbToFader(float db) { return db < kFaderMinDb ? 0 : std::clamp((int)std::lround((db - kFaderMinDb) * 10.0f), 1, kFaderSteps); }

// French number formatting: decimal comma.
std::wstring Fr(double v, int decimals) {
    wchar_t buf[48];
    swprintf_s(buf, L"%.*f", decimals, v);
    std::wstring s = buf;
    std::replace(s.begin(), s.end(), L'.', L',');
    return s;
}
std::wstring DbText(float db) {
    if (db <= kSilenceDb + 1.0f) return L"−∞ dB";
    return (db > 0.05f ? L"+" : db < -0.05f ? L"−" : L"") + Fr(std::fabs(db), 1) + L" dB";
}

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
std::wstring Trim(std::wstring s) {
    while (!s.empty() && iswspace(s.back())) s.pop_back();
    while (!s.empty() && iswspace(s.front())) s.erase(s.begin());
    return s;
}
std::wstring ComputerName() {
    wchar_t buf[256];
    DWORD n = ARRAYSIZE(buf);
    if (!GetComputerNameExW(ComputerNameDnsHostname, buf, &n)) return L"CE-PC";
    std::wstring s(buf, n);
    std::transform(s.begin(), s.end(), s.begin(), towupper);
    return s;
}

// ------------------------------------------------------------------ settings (ini in %APPDATA%)

// The file is kept in UTF-16 so that names in any script survive (the ANSI form depends on the
// Windows version and code page). A file written by an earlier build is converted once.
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
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    std::string bytes;
    if (f != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER size{};
        if (GetFileSizeEx(f, &size) && size.QuadPart > 0 && size.QuadPart < (1 << 20)) {
            bytes.resize((size_t)size.QuadPart);
            DWORD got = 0;
            if (!ReadFile(f, bytes.data(), (DWORD)bytes.size(), &got, nullptr)) bytes.clear();
            bytes.resize(got);
        }
        CloseHandle(f);
    }
    const bool unicode = bytes.size() >= 2 && (unsigned char)bytes[0] == 0xFF && (unsigned char)bytes[1] == 0xFE;
    if (!unicode) {
        std::wstring text;
        if (!bytes.empty()) {
            const UINT cp = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), (int)bytes.size(), nullptr, 0) ? CP_UTF8 : CP_ACP;
            const int n = MultiByteToWideChar(cp, 0, bytes.data(), (int)bytes.size(), nullptr, 0);
            text.resize(n);
            MultiByteToWideChar(cp, 0, bytes.data(), (int)bytes.size(), text.data(), n);
        }
        HANDLE w = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (w != INVALID_HANDLE_VALUE) {
            const wchar_t bom = 0xFEFF;
            DWORD put = 0;
            WriteFile(w, &bom, sizeof(bom), &put, nullptr);
            if (!text.empty()) WriteFile(w, text.data(), (DWORD)(text.size() * sizeof(wchar_t)), &put, nullptr);
            CloseHandle(w);
        }
    }
    return path;
}
std::wstring IniGet(const wchar_t* section, const std::wstring& key, const wchar_t* fallback) {
    std::wstring buf(4096, L'\0');
    const DWORD n = GetPrivateProfileStringW(section, key.c_str(), fallback, buf.data(), (DWORD)buf.size(), IniPath().c_str());
    buf.resize(n);
    return buf;
}
int IniInt(const wchar_t* section, const std::wstring& key, int fallback) {
    const std::wstring s = IniGet(section, key, L"");
    if (s.empty()) return fallback;
    wchar_t* end = nullptr;
    const long v = wcstol(s.c_str(), &end, 10);
    return end && end != s.c_str() ? (int)v : fallback;
}
void IniSet(const wchar_t* section, const std::wstring& key, const std::wstring& value) {
    WritePrivateProfileStringW(section, key.c_str(), value.c_str(), IniPath().c_str());
}
// Free text: quoted, because the reader strips one pair of surrounding quotes.
void IniSetText(const wchar_t* section, const std::wstring& key, const std::wstring& value) {
    IniSet(section, key, L"\"" + value + L"\"");
}
// Values written by the Qt build of FluxOMT had every backslash doubled; such a value always
// contains four in a row (\\\\.\\DISPLAY1, @device:pnp:\\\\?\\...), a real one never does.
std::wstring UnescapeLegacy(const std::wstring& s) {
    if (s.find(L"\\\\\\\\") == std::wstring::npos) return s;
    std::wstring out;
    for (size_t i = 0; i < s.size(); i++) {
        out += s[i];
        if (s[i] == L'\\' && i + 1 < s.size() && s[i + 1] == L'\\') i++;
    }
    return out;
}

// ------------------------------------------------------------------ device lists, refreshed off the UI thread

// Enumerating DirectShow devices can take seconds with some capture drivers: the lists shown in
// the menus come from this cache, which a background thread keeps up to date.
class DeviceCache {
public:
    struct Snapshot {
        std::vector<DisplayInfo> displays;
        std::vector<CameraInfo> cameras;
        std::vector<AudioDeviceInfo> audio[2];      // [AudioKind]
        std::wstring defaultName[2];
    };

    void Start(HWND notify) {
        notify_ = notify;
        Refresh(snapshot_);         // first one now: the window needs the lists to restore its settings
        thread_ = std::thread([this] { Loop(); });
    }
    void Stop() {
        { std::lock_guard<std::mutex> lock(mx_); quit_ = true; }
        cv_.notify_all();
        if (thread_.joinable()) thread_.join();
    }
    void RefreshSoon() {
        { std::lock_guard<std::mutex> lock(mx_); wanted_ = true; }
        cv_.notify_all();
    }
    Snapshot Get() {
        std::lock_guard<std::mutex> lock(mx_);
        return snapshot_;
    }

private:
    static void Refresh(Snapshot& s) {
        s.displays = EnumerateDisplays();
        s.cameras = EnumerateCameras();
        for (int k = 0; k < 2; k++) {
            s.audio[k] = EnumerateAudioDevices((AudioKind)k);
            s.defaultName[k] = DefaultAudioDeviceName((AudioKind)k);
        }
    }
    static bool Same(const Snapshot& a, const Snapshot& b) {
        auto sameDisplays = a.displays.size() == b.displays.size() &&
            std::equal(a.displays.begin(), a.displays.end(), b.displays.begin(),
                       [](const DisplayInfo& x, const DisplayInfo& y) { return x.deviceName == y.deviceName && x.label == y.label; });
        auto sameCams = a.cameras.size() == b.cameras.size() &&
            std::equal(a.cameras.begin(), a.cameras.end(), b.cameras.begin(),
                       [](const CameraInfo& x, const CameraInfo& y) { return x.id == y.id && x.name == y.name; });
        bool sameAudio = true;
        for (int k = 0; k < 2; k++) {
            sameAudio = sameAudio && a.defaultName[k] == b.defaultName[k] && a.audio[k].size() == b.audio[k].size() &&
                std::equal(a.audio[k].begin(), a.audio[k].end(), b.audio[k].begin(),
                           [](const AudioDeviceInfo& x, const AudioDeviceInfo& y) { return x.id == y.id && x.name == y.name; });
        }
        return sameDisplays && sameCams && sameAudio;
    }
    void Loop() {
        SetThreadDescription(GetCurrentThread(), L"FluxOMT device lists");
        const bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
        for (;;) {
            {
                std::unique_lock<std::mutex> lock(mx_);
                cv_.wait_for(lock, std::chrono::seconds(3), [this] { return quit_ || wanted_; });
                if (quit_) break;
                wanted_ = false;
            }
            Snapshot fresh;
            Refresh(fresh);
            bool changed = false;
            {
                std::lock_guard<std::mutex> lock(mx_);
                changed = !Same(fresh, snapshot_);
                if (changed) snapshot_ = std::move(fresh);
            }
            if (changed && notify_) PostMessageW(notify_, kMsgDevicesChanged, 0, 0);
        }
        if (com) CoUninitialize();
    }

    HWND notify_ = nullptr;
    std::mutex mx_;
    std::condition_variable cv_;
    bool quit_ = false, wanted_ = false;
    Snapshot snapshot_;
    std::thread thread_;
};

// ------------------------------------------------------------------ controls specific to this window

// Stereo level meter: two thin capsules with peak hold, green / yellow / red zones.
struct Meter : ui::Control {
    bool  active = true;
    float level[2] = { kSilenceDb, kSilenceDb };
    float hold[2] = { kSilenceDb, kSilenceDb };
    int64_t holdAt[2] = { 0, 0 };

    // Feeds one peak reading (linear) per channel; returns true when the picture changed.
    bool feed(float left, float right, float dt, int64_t nowMs) {
        const float in[2] = { left, right };
        bool changed = false;
        for (int c = 0; c < 2; c++) {
            const float db = LinearToDb(in[c]);
            const float lv = std::max(kSilenceDb, std::max(db, level[c] - 36.0f * dt));
            float hd = hold[c];
            if (db >= hd) { hd = db; holdAt[c] = nowMs; }
            else if (nowMs - holdAt[c] > 1500) hd = std::max(kSilenceDb, hd - 36.0f * dt);
            if (std::fabs(lv - level[c]) > 0.05f || std::fabs(hd - hold[c]) > 0.05f)
                changed = changed || lv > -61.0f || level[c] > -61.0f || hd > -61.0f;
            level[c] = lv;
            hold[c] = hd;
        }
        return changed;
    }

    void paint(ui::Canvas& c) override {
        const float barH = 4.0f, gap = 2.0f;
        const ui::Color zone[3] = { ui::T.green, ui::T.yellow, ui::T.red };
        const float zoneEnd[3] = { (60.0f - 20.0f) / 60.0f, (60.0f - 9.0f) / 60.0f, 1.0f };
        for (int ch = 0; ch < 2; ch++) {
            const Rect bar = { r.x, r.y + ch * (barH + gap), r.w, barH };
            c.fillRound(bar, 2, ui::Fade(ui::T.track, active ? 1.0f : 0.5f));
            if (!active) continue;
            const float lvl = std::clamp((level[ch] + 60.0f) / 60.0f, 0.0f, 1.0f);
            const float lit = bar.w * lvl;
            if (lit >= 1.0f) {
                // coloured zones with square joints, then a rounded cap at each end of the lit length
                int last = 0;
                float from = 0.0f;
                for (int z = 0; z < 3 && from < lvl; z++) {
                    const float to = std::min(lvl, zoneEnd[z]);
                    const float x0 = std::max(bar.w * from, 2.0f), x1 = std::min(bar.w * to, lit - 2.0f);
                    if (x1 > x0) c.fill({ bar.x + x0, bar.y, x1 - x0, barH }, zone[z]);
                    last = z;
                    from = zoneEnd[z];
                }
                const float cap = std::min(4.0f, lit);
                c.fillRound({ bar.x, bar.y, cap, barH }, 2, zone[0]);
                c.fillRound({ bar.x + lit - cap, bar.y, cap, barH }, 2, zone[last]);
            }
            if (hold[ch] > -59.0f) {
                const float hp = std::clamp((hold[ch] + 60.0f) / 60.0f, 0.0f, 1.0f);
                c.fillRound({ std::min(bar.x + bar.w - 2.0f, bar.x + bar.w * hp - 1.0f), bar.y, 2.0f, barH }, 1,
                            zone[hp >= zoneEnd[1] ? 2 : hp >= zoneEnd[0] ? 1 : 0]);
            }
        }
    }
};

// Bottom-left status: a red dot when live, then the state, then the source or the reason it fails.
struct Status : ui::Control {
    bool live = false, warning = false;
    std::wstring head, tail;
    void paint(ui::Canvas& c) override {
        const Font font{ 13.0f, Weight::Regular, true };
        float x = r.x;
        if (live) { c.circle(x + 5.0f, r.cy(), 4.5f, ui::T.red); x += 18.0f; }
        c.text(head, { x, r.y, r.right() - x, r.h }, font, ui::T.secondary);
        if (!tail.empty()) {
            x += ui::TextWidth(head, font);
            c.text(tail, { x, r.y, r.right() - x, r.h }, font, warning ? ui::T.yellow : ui::T.secondary);
        }
    }
    DWORD accRole() const override { return ROLE_SYSTEM_STATICTEXT; }
    std::wstring accValue() const override { return head + tail; }
};

// Formatted paragraph (<b>, <i>) for the help window.
struct Paragraph : ui::Control {
    std::wstring markup;
    bool secondary = false;
    Font font;
    void paint(ui::Canvas& c) override { c.rich(markup, r, font, secondary ? ui::T.secondary : ui::T.text); }
    DWORD accRole() const override { return ROLE_SYSTEM_STATICTEXT; }
    std::wstring accValue() const override { return {}; }
};

// ------------------------------------------------------------------ main window

class MainView : public ui::View {
public:
    MainView(bool startRequested, bool showInCapture)
        : ui::View(nullptr, L"FluxOMT", kW, kH, true), startRequested_(startRequested), showInCapture_(showInCapture) {
        devices_.Start(hwnd());
        build();
        loadSettings();
        audio_.Start();
        setTimer(kMeterTimer, 33);
        setTimer(kStatsTimer, 500);
        setTimer(kStartupTimer, 700);
    }
    ~MainView() override {
        stopStream();
        audio_.Stop();
        devices_.Stop();
    }

    void startStream() {
        if (live_) return;
        setFocus(nullptr);
        std::wstring name = Trim(name_->text());
        if (name.empty()) { name = L"FluxOMT"; name_->setText(name); }

        VideoConfig cfg;
        if (sourceIsCamera()) {
            cfg.cameraId = sourceValue();       // sent at the device's own resolution
        } else {
            cfg.displayName = sourceValue();
            cfg.displayFriendly = MonitorFriendlyName(cfg.displayName.c_str());
            if (cfg.displayFriendly.empty()) cfg.displayFriendly = displayFriendly_;
            else displayFriendly_ = cfg.displayFriendly;
            const ResOption& res = kRes[std::clamp(res_->current, 0, (int)std::size(kRes) - 1)];
            cfg.outW = res.w; cfg.outH = res.h;
        }
        const FpsOption& fps = kFps[std::clamp(fps_->current, 0, (int)std::size(kFps) - 1)];
        cfg.fpsN = fps.n; cfg.fpsD = fps.d;
        const int preset = rate_->current;
        if (preset == kRateCustom) {
            readCustomMbps();
            cfg.mbps = customMbps_;
            cfg.minQuality = 44;
        } else {
            cfg.mbps = presetMbps(preset);
            cfg.dcShift = preset == 0 ? 3 : 0;
        }
        cfg.cursor = cursor_->on && !sourceIsCamera();
        saveSettings();

        sender_ = omt_send_create(Utf8(name).c_str(), OMTQuality_High);
        if (!sender_) {
            ui::Alert(this, L"Impossible de créer l'émetteur OMT",
                      L"Vérifiez que les ports 6400 à 6600 ne sont pas utilisés par une autre application.", { L"OK" });
            return;
        }
        OMTSenderInfo info{};
        strcpy_s(info.ProductName, "FluxOMT");
        strcpy_s(info.Manufacturer, "FluxOMT");
        strcpy_s(info.Version, FLUXOMT_VERSION);
        omt_send_setsenderinformation(sender_, &info);

        // only while live: a 1 ms system timer and a raised GPU priority cost the rest of the
        // system (battery, games) and are pointless when nothing is being sent
        timeBeginPeriod(1);
        SetGpuPriority(true);
        const int64_t origin = QpcNow() + QpcFreq() / 20;
        std::wstring error;
        if (!video_.Start(sender_, cfg, origin, error)) {
            omt_send_destroy(sender_);
            sender_ = nullptr;
            SetGpuPriority(false);
            timeEndPeriod(1);
            ui::Alert(this, L"Le flux n'a pas pu démarrer", error, { L"OK" });
            return;
        }
        audio_.Attach(sender_, origin);

        char addr[OMT_MAX_STRING_LENGTH] = {};
        omt_send_getaddress(sender_, addr, sizeof(addr));
        address_ = Wide(addr);

        live_ = true;
        liveSince_ = QpcNow();
        lastFrames_ = lastBytes_ = 0;
        lastStatsAt_ = QpcNow();
        // Keep the PC awake, and keep this application's windows out of the picture so its meters
        // and dialogs never show up in the stream nor wake the encoder on a still desktop.
        SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED);
        if (!showInCapture_) ui::ExcludeFromCapture(true);
        applyLiveState();
        ui::FlushMouseInput(hwnd());        // a double-click must not stop what it just started
    }

    void stopStream() {
        if (!live_) return;
        audio_.Detach();
        video_.Stop();
        if (sender_) omt_send_destroy(sender_);
        sender_ = nullptr;
        live_ = false;
        address_.clear();
        SetThreadExecutionState(ES_CONTINUOUS);
        ui::ExcludeFromCapture(false);
        SetGpuPriority(false);
        timeEndPeriod(1);
        if (hwnd()) {
            applyLiveState();
            ui::FlushMouseInput(hwnd());
        }
    }

protected:
    void onTimer(UINT_PTR id) override {
        if (id == kMeterTimer) updateMeters();
        else if (id == kStatsTimer) updateStats();
        else if (id == kSaveTimer) { KillTimer(hwnd(), kSaveTimer); saveSettings(); }
        else if (id == kStartupTimer) {
            KillTimer(hwnd(), kStartupTimer);
            // never over another dialog, and never while live: the stream would show it
            if (ui::ModalDepth() > 0) { setTimer(kStartupTimer, 1000); return; }
            if (!live_ && !startRequested_) offerObsPlugin();
        }
    }
    void onCommand(UINT msg, WPARAM, LPARAM) override {
        if (msg == kMsgStart) { if (ui::ModalDepth() == 0) startStream(); }
        else if (msg == kMsgDevicesChanged && !ui::MenuOpen()) {
            fillSources();
            for (int i = 0; i < kAudioStrips; i++) fillDevices(i);
        }
    }
    void onClosing() override {
        stopStream();
        saveSettings();
    }

private:
    struct Strip {
        ui::Label*      name = nullptr;
        ui::PopUp*      device = nullptr;
        ui::MuteButton* mute = nullptr;
        Meter*          meter = nullptr;
        ui::Slider*     fader = nullptr;
        ui::Label*      db = nullptr;
        std::wstring    devId;      // "off", "" (Windows default) or an endpoint id
    };

    static void SetGpuPriority(bool raised) {
        // above normal (not high): our GPU work is tiny, it only has to get through promptly
        using Fn = LONG (WINAPI*)(HANDLE, int);
        static Fn fn = [] {
            HMODULE gdi = LoadLibraryExW(L"gdi32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            return gdi ? reinterpret_cast<Fn>(GetProcAddress(gdi, "D3DKMTSetProcessSchedulingPriorityClass")) : nullptr;
        }();
        if (fn) fn(GetCurrentProcess(), raised ? 3 /* ABOVE_NORMAL */ : 2 /* NORMAL */);
    }

    // ---------------------------------------------------------------- construction

    ui::PopUp* popUp(float rightEdge, float y, float maxText, const std::wstring& accName) {
        auto* p = add(new ui::PopUp);
        p->right = rightEdge;
        p->maxText = maxText;
        p->accName = accName;
        p->r = { rightEdge - 60.0f, y, 60.0f, 24.0f };
        return p;
    }

    void build() {
        const Font header{ 13.0f, Weight::Semibold };
        const float rowRight = kLeft + kLeftW - 10.0f;

        // ---- video
        label(L"Vidéo", { kLeft + 6, kBar, 200, 26 }, header);
        ui::Panel* video = panel({ kLeft, kTop, kLeftW, kRow * 6 });
        for (int i = 1; i < 6; i++) video->separators.push_back(kTop + kRow * i);
        const wchar_t* rows[6] = { L"Nom du flux", L"Source", L"Résolution", L"Images par seconde", L"Débit",
                                   L"Afficher le pointeur de la souris" };
        for (int i = 0; i < 6; i++) label(rows[i], { kLeft + 14, kTop + kRow * i, 240, kRow });

        name_ = add(new ui::TextField);
        name_->r = { rowRight - 210, kTop + 8, 210, 24 };
        name_->accName = rows[0];
        name_->committed = [this] { saveSettings(); };

        source_ = popUp(rowRight, kTop + kRow + 8, 250, rows[1]);
        source_->refresh = [this] { devices_.RefreshSoon(); fillSources(); };
        source_->activated = [this](int i) {
            sourceId_ = source_->data[i];
            updateSourceState();
            updateRateField();
            saveSettings();
        };
        res_ = popUp(rowRight, kTop + kRow * 2 + 8, 230, rows[2]);
        for (const auto& r : kRes) res_->add(r.label);
        res_->activated = [this](int) { updateRateField(); saveSettings(); };
        fps_ = popUp(rowRight, kTop + kRow * 3 + 8, 230, rows[3]);
        for (const auto& f : kFps) fps_->add(f.label);
        fps_->activated = [this](int) { updateRateField(); saveSettings(); };

        mbpsText_ = label(L"", { 0, kTop + kRow * 4, 10, kRow }, Font{ 13.0f, Weight::Regular, true }, true, ui::Align::Right);
        mbpsField_ = add(new ui::TextField);
        mbpsField_->numeric = true;
        mbpsField_->alignRight = true;
        mbpsField_->maxLength = 4;
        mbpsField_->font = Font{ 13.0f, Weight::Regular, true };
        mbpsField_->accName = L"Débit personnalisé, en mégabits par seconde";
        mbpsField_->committed = [this] { readCustomMbps(); };
        rate_ = popUp(rowRight, kTop + kRow * 4 + 8, 230, rows[4]);
        for (const wchar_t* r : kRates) rate_->add(r);
        rate_->activated = [this](int) { updateRateField(); saveSettings(); };
        rate_->resized = [this] { layoutRate(); };

        cursor_ = add(new ui::Switch);
        cursor_->r = { rowRight - 34, kTop + kRow * 5 + 10, 34, 20 };
        cursor_->accName = rows[5];
        cursor_->toggled = [this](bool) { saveSettings(); };

        // ---- stream state
        label(L"État du flux", { kLeft + 6, kStateTop - 26, 200, 26 }, header);
        ui::Panel* state = panel({ kLeft, kStateTop, kLeftW, kStateRow * 6 });
        for (int i = 1; i < 6; i++) state->separators.push_back(kStateTop + kStateRow * i);
        const wchar_t* captions[6] = { L"Images par seconde", L"Débit", L"Encodage", L"Connexions", L"Images perdues", L"Sortie" };
        for (int i = 0; i < 6; i++) {
            const float y = kStateTop + kStateRow * i;
            label(captions[i], { kLeft + 14, y, 200, kStateRow });
            stat_[i] = label(L"—", { kLeft + kLeftW - 14 - 180, y, 180, kStateRow }, Font{ 13.0f, Weight::Regular, true }, true, ui::Align::Right);
            stat_[i]->accName = captions[i];
        }

        // ---- mixer
        label(L"Audio", { kRight + 6, kBar, 200, 26 }, header);
        ui::Panel* mixer = panel({ kRight, kTop, kRightW, kStrip * kAudioStrips + 80 });
        for (int i = 1; i <= kAudioStrips; i++) mixer->separators.push_back(kTop + kStrip * i);
        mixer->separators.push_back(kTop + kStrip * kAudioStrips + 40);
        const float stripRight = kRight + kRightW - 10.0f;
        const float levelX = kRight + 14 + 30 + 10, levelW = stripRight - 58 - 10 - levelX;
        for (int i = 0; i < kAudioStrips; i++) {
            Strip& s = strip_[i];
            const float top = kTop + kStrip * i;
            const std::wstring name = kStripNames[i];
            s.name = label(name, { kRight + 14, top + 8, 150, 24 });
            s.device = popUp(stripRight, top + 8, 260, name + L", périphérique");
            s.device->refresh = [this, i] { devices_.RefreshSoon(); fillDevices(i); };
            s.device->activated = [this, i](int index) {
                strip_[i].devId = strip_[i].device->data[index];
                audio_.SetDevice(i, strip_[i].devId);
                updateStripState(i);
                saveSettings();
            };
            s.mute = add(new ui::MuteButton);
            s.mute->r = { kRight + 14, top + 40, 30, 24 };
            s.mute->accName = name + L", couper";
            s.mute->toggled = [this, i](bool on) {
                audio_.SetMuted(i, on);
                updateStripState(i);
                saveSettings();
            };
            s.meter = add(new Meter);
            s.meter->r = { levelX, top + 36, levelW, 10 };
            s.fader = add(new ui::Slider);
            s.fader->r = { levelX, top + 47, levelW, 22 };
            s.fader->max = kFaderSteps;
            s.fader->snap = kFaderUnity;
            s.fader->value = kFaderUnity;
            s.fader->accName = name + L", niveau d'envoi";
            s.fader->valueText = [](int v) { return DbText(FaderToDb(v)); };
            s.fader->changed = [this, i](int value) {
                audio_.SetGain(i, DbToLinear(FaderToDb(value)));
                strip_[i].db->text = DbText(FaderToDb(value));
                strip_[i].db->repaint();
            };
            s.fader->released = [this] { saveSoon(); };
            s.db = label(L"", { stripRight - 58, top + 36, 58, 33 }, Font{ 12.0f, Weight::Regular, true }, true, ui::Align::Right);
        }
        {
            const float top = kTop + kStrip * kAudioStrips;
            const std::wstring mix = L"Mix envoyé";
            label(mix, { kRight + 14, top, 120, 40 });
            const float x = kRight + 14 + ui::TextWidth(mix, Font{}) + 10;
            masterMeter_ = add(new Meter);
            masterMeter_->r = { x, top + 15, stripRight - 58 - 10 - x, 10 };
            limiter_ = label(L"Limiteur", { stripRight - 58, top, 58, 40 }, Font{ 12.0f, Weight::Regular, true }, true, ui::Align::Right);
            limiter_->accName = L"Limiteur";

            const std::wstring delay = L"Retard du son";
            label(delay, { kRight + 14, top + 40, 200, 40 });
            delay_ = popUp(stripRight, top + 48, 120, delay);
            for (int ms : kDelays) delay_->add(ms ? std::to_wstring(ms) + L" ms" : L"Aucun");
            delay_->activated = [this](int i) { audio_.SetDelay(kDelays[i]); saveSettings(); };
        }
        ui::Label* note = label(L"48 kHz, stéréo. Les sources « Par défaut » suivent le périphérique choisi dans Windows. "
                                L"Un limiteur à −1 dBFS empêche le mix envoyé de saturer. Le retard du son recale "
                                L"le son sur l'image quand celle-ci arrive en retard (sortie Bluetooth…).",
                                { kRight + 6, kTop + kStrip * kAudioStrips + 88, kRightW - 12, 48 }, Font{ 11.0f }, true);
        note->wrap = true;

        // ---- bottom bar (help first: Tab follows the reading order)
        help_ = add(new ui::Button);
        help_->text = L"Recevoir dans OBS ou vMix…";
        start_ = add(new ui::Button);
        start_->kind = ui::Button::Primary;
        start_->text = L"Démarrer le flux";
        start_->r = { kW - 20 - 150, kBarY, 150, 28 };
        start_->clicked = [this] { live_ ? stopStream() : startStream(); };
        const float helpW = help_->naturalWidth();
        help_->r = { start_->r.x - 10 - helpW, kBarY, helpW, 28 };
        help_->clicked = [this] { showReceiveDialog(); };
        status_ = add(new Status);
        status_->r = { kLeft + 6, kBarY, help_->r.x - kLeft - 20, 28 };
        status_->accName = L"État";

        defaultAction = [this] { if (!live_) startStream(); };
        canClose = [this] {
            if (!live_) return true;
            return ui::Alert(this, L"Le flux est en direct", L"Quitter arrête la diffusion pour tous les récepteurs.",
                             { L"Annuler", L"Arrêter et quitter" }, 1) == 1;
        };
    }

    // The rate row: [value or field] [unit] [preset pop-up], laid out from the right.
    void layoutRate() {
        const float y = kTop + kRow * 4;
        const bool custom = rate_->current == kRateCustom;
        const float textW = ui::TextWidth(mbpsText_->text, mbpsText_->font);
        mbpsText_->r = { rate_->r.x - 6 - textW, y, textW, kRow };
        mbpsField_->visible = custom;
        mbpsField_->r = { mbpsText_->r.x - 6 - 56, y + 8, 56, 24 };
    }

    // ---------------------------------------------------------------- settings

    void saveSoon() { setTimer(kSaveTimer, 600); }      // wheel and keyboard steps come in bursts

    void loadSettings() {
        loading_ = true;
        name_->setText(IniGet(L"video", L"name", L"FluxOMT"));
        sourceId_ = UnescapeLegacy(IniGet(L"video", L"source", L""));
        displayFriendly_ = IniGet(L"video", L"displayFriendly", L"");
        res_->select(std::clamp(IniInt(L"video", L"resolution", 0), 0, (int)std::size(kRes) - 1));
        fps_->select(std::clamp(IniInt(L"video", L"fps", 0), 0, (int)std::size(kFps) - 1));
        rate_->select(std::clamp(IniInt(L"video", L"rate", 2), 0, kRateCustom));
        customMbps_ = std::clamp(IniInt(L"video", L"customMbps", 200), 5, 4000);
        cursor_->set(IniInt(L"video", L"cursor", 1) != 0);
        fillSources();
        updateRateField();

        // the microphone stays off until the user picks one: nothing is captured without consent
        const wchar_t* defaults[kAudioStrips] = { L"default", L"off", L"off", L"off" };
        for (int i = 0; i < kAudioStrips; i++) {
            Strip& st = strip_[i];
            const std::wstring n = std::to_wstring(i);
            st.devId = UnescapeLegacy(IniGet(L"audio", L"device" + n, defaults[i]));
            if (st.devId == L"default") st.devId.clear();
            const float db = IniInt(L"audio", L"gain" + n, 0) / 10.0f;
            const bool muted = IniInt(L"audio", L"mute" + n, 0) != 0;
            fillDevices(i);
            audio_.SetDevice(i, st.devId);
            st.fader->value = DbToFader(db);
            st.db->text = DbText(FaderToDb(st.fader->value));
            audio_.SetGain(i, DbToLinear(FaderToDb(st.fader->value)));
            st.mute->on = muted;
            audio_.SetMuted(i, muted);
            updateStripState(i);
        }
        const int delay = IniInt(L"audio", L"delay", 0);
        int d = 0;
        for (int i = 0; i < (int)std::size(kDelays); i++) if (kDelays[i] <= delay) d = i;
        delay_->select(d);
        audio_.SetDelay(kDelays[d]);
        loading_ = false;
        applyLiveState();
    }

    void saveSettings() {
        if (loading_) return;       // nothing is written while the controls are being restored
        KillTimer(hwnd(), kSaveTimer);
        IniSet(L"app", L"format", L"3");
        IniSetText(L"video", L"name", name_->text());
        IniSet(L"video", L"source", sourceId_);
        IniSetText(L"video", L"displayFriendly", displayFriendly_);
        IniSet(L"video", L"resolution", std::to_wstring(res_->current));
        IniSet(L"video", L"fps", std::to_wstring(fps_->current));
        IniSet(L"video", L"rate", std::to_wstring(rate_->current));
        IniSet(L"video", L"customMbps", std::to_wstring(customMbps_));
        IniSet(L"video", L"cursor", cursor_->on ? L"1" : L"0");
        for (int i = 0; i < kAudioStrips; i++) {
            const Strip& st = strip_[i];
            const std::wstring n = std::to_wstring(i);
            IniSet(L"audio", L"device" + n, st.devId.empty() ? L"default" : st.devId);
            IniSet(L"audio", L"gain" + n, std::to_wstring((int)std::lround(FaderToDb(st.fader->value) * 10.0f)));
            IniSet(L"audio", L"mute" + n, st.mute->on ? L"1" : L"0");
        }
        IniSet(L"audio", L"delay", std::to_wstring(kDelays[std::clamp(delay_->current, 0, (int)std::size(kDelays) - 1)]));
    }

    // ---------------------------------------------------------------- lists

    bool sourceIsCamera() const { return sourceId_.rfind(L"camera|", 0) == 0; }
    std::wstring sourceValue() const {
        const size_t bar = sourceId_.find(L'|');
        return bar == std::wstring::npos ? std::wstring() : sourceId_.substr(bar + 1);
    }

    // Displays first, then every video capture device DirectShow knows about
    // (webcams, capture cards, the virtual cameras of OBS and vMix).
    void fillSources() {
        const auto snap = devices_.Get();
        displays_ = snap.displays;
        source_->clear();
        for (const auto& d : displays_) source_->add(d.label, L"screen|" + d.deviceName);
        for (const auto& c : snap.cameras) source_->add(c.name, L"camera|" + c.id);
        int sel = source_->find(sourceId_);
        // Windows renumbered the displays (driver update): find the same monitor by its name
        if (sel < 0 && !sourceIsCamera() && !displayFriendly_.empty()) {
            int match = -1, matches = 0;
            for (size_t i = 0; i < displays_.size(); i++)
                if (MonitorFriendlyName(displays_[i].deviceName.c_str()) == displayFriendly_) { match = (int)i; matches++; }
            if (matches == 1) sel = match;
        }
        if (sel < 0 && sourceIsCamera()) {
            source_->add(L"Périphérique vidéo déconnecté", sourceId_);
            sel = (int)source_->items.size() - 1;
        }
        if (sel < 0) sel = 0;
        if (!source_->items.empty()) {
            source_->select(sel);
            sourceId_ = source_->data[sel];
        }
        updateSourceState();
    }

    void updateSourceState() {
        const bool camera = sourceIsCamera();
        if (camera) res_->select(0);
        res_->enabled = !live_ && !camera;
        cursor_->enabled = !live_ && !camera;
        repaint();
    }

    void fillDevices(int i) {
        Strip& st = strip_[i];
        const auto snap = devices_.Get();
        const int kind = (int)StripKind(i);
        st.device->clear();
        st.device->add(L"Désactivé", L"off");
        const std::wstring& def = snap.defaultName[kind];
        st.device->add(def.empty() ? L"Par défaut" : L"Par défaut — " + def, L"");
        for (const auto& d : snap.audio[kind]) st.device->add(d.name, d.id);
        int sel = st.device->find(st.devId);
        if (sel < 0) {
            st.device->add(L"Périphérique déconnecté", st.devId);
            sel = (int)st.device->items.size() - 1;
        }
        st.device->select(sel);
    }

    void updateStripState(int i) {
        Strip& st = strip_[i];
        const bool enabled = st.devId != L"off";
        st.name->enabled = enabled;
        st.mute->enabled = enabled;
        st.fader->enabled = enabled;
        st.db->enabled = enabled;
        st.meter->active = enabled && !st.mute->on;
        repaint();
    }

    // ---------------------------------------------------------------- bitrate

    int outputHeight() const {
        if (sourceIsCamera()) return 1080;      // the device decides; assume Full HD for the bitrate tier
        const int r = res_->current;
        if (r > 0 && r < (int)std::size(kRes)) return kRes[r].h;
        const std::wstring name = sourceValue();
        for (const auto& d : displays_)
            if (d.deviceName == name) return d.height;
        return displays_.empty() ? 1080 : displays_[0].height;
    }
    double currentFps() const {
        const FpsOption& f = kFps[std::clamp(fps_->current, 0, (int)std::size(kFps) - 1)];
        return (double)f.n / f.d;
    }
    // Targets follow the Open Media Transport quality tiers (defined at 60 fps), scaled to the frame rate.
    double presetMbps(int preset) const {
        static const struct { int h; double lq, sq, hq; } table[] = {
            { 4320, 400, 600, 1200 }, { 2160, 200, 300, 600 }, { 1440, 120, 300, 450 },
            { 1080, 86, 200, 260 },   { 720, 45, 68, 136 },    { 0, 24, 36, 72 },
        };
        const int h = outputHeight();
        double v = 260;
        for (const auto& row : table) {
            if (h >= row.h) {
                v = preset == 0 ? row.lq : preset == 1 ? row.sq : preset == 2 ? row.hq : row.hq * 2.0;
                break;
            }
        }
        return v * currentFps() / 60.0;
    }
    void readCustomMbps() {
        if (rate_->current != kRateCustom) return;
        customMbps_ = std::clamp(_wtoi(mbpsField_->text().c_str()), 5, 4000);
        mbpsField_->setText(std::to_wstring(customMbps_));
        saveSettings();
        repaint();
    }
    // A preset shows its bitrate as plain text; "Personnalisé" turns it into an editable field.
    void updateRateField() {
        const int preset = rate_->current;
        if (preset == kRateCustom) {
            if (!mbpsField_->focused) mbpsField_->setText(std::to_wstring(customMbps_));
            mbpsText_->text = L"Mb/s";
        } else {
            mbpsText_->text = std::to_wstring((int)std::lround(presetMbps(preset))) + L" Mb/s";
        }
        mbpsField_->enabled = !live_;
        layoutRate();
        repaint();
    }

    // ---------------------------------------------------------------- state

    void applyLiveState() {
        name_->enabled = !live_;
        for (ui::PopUp* p : { source_, fps_, rate_ }) p->enabled = !live_;
        updateSourceState();
        updateRateField();
        start_->text = live_ ? L"Arrêter le flux" : L"Démarrer le flux";
        start_->kind = live_ ? ui::Button::Destructive : ui::Button::Primary;
        for (ui::Label* l : stat_) {
            if (!live_) l->text = L"—";
            l->secondary = !live_;
        }
        if (focused() && !focused()->enabled) setFocus(nullptr);
        updateStatus();
        repaint();
    }

    void updateStatus() {
        const std::wstring before = status_->head + status_->tail;
        status_->live = live_;
        status_->warning = false;
        if (!live_) {
            status_->head = L"Hors ligne";
            status_->tail.clear();
        } else {
            const int64_t sec = (QpcNow() - liveSince_) / QpcFreq();
            wchar_t buf[64];
            swprintf_s(buf, L"En direct · %02lld:%02lld:%02lld · ", sec / 3600, (sec / 60) % 60, sec % 60);
            status_->head = buf;
            // when the source is not delivering, say why instead of repeating the source name
            const std::wstring error = video_.CaptureError();
            if (error.empty()) {
                status_->tail = address_;
            } else {
                status_->warning = true;
                status_->tail = error == L"display" ? L"écran introuvable"
                    : error == L"gpu" ? L"carte graphique indisponible"
                    : error == L"format" ? L"taille d'image non prise en charge par le codec"
                    : error == L"silent" ? L"la source n'envoie plus d'images"
                    : (error.find(L"800705AA") != std::wstring::npos || error.find(L"80070005") != std::wstring::npos)
                        ? L"source déjà utilisée par une autre application"
                    : error.find(L"périphérique absent") != std::wstring::npos ? L"périphérique vidéo débranché"
                    : L"source indisponible";
            }
        }
        if (status_->head + status_->tail != before) status_->repaint();
    }

    void updateMeters() {
        if (minimized()) return;
        const int64_t now = QpcNow() * 1000 / QpcFreq();
        const float dt = lastMeterAt_ ? std::min(0.25f, (now - lastMeterAt_) / 1000.0f) : 0.033f;
        lastMeterAt_ = now;
        // each meter redraws only itself, and only when its picture changed
        for (int i = 0; i < kAudioStrips; i++) {
            float l, r;
            audio_.ReadStripPeak(i, l, r);
            if (strip_[i].meter->feed(l, r, dt, now)) strip_[i].meter->repaint();
        }
        float l, r;
        audio_.ReadMasterPeak(l, r);
        if (masterMeter_->feed(l, r, dt, now)) masterMeter_->repaint();

        const float lim = LinearToDb(audio_.ReadLimiterGain());
        limiterDb_ = std::min(lim, std::min(0.0f, limiterDb_ + 12.0f * dt));
        const bool limiting = limiterDb_ < -0.3f;
        const std::wstring text = limiting ? L"−" + Fr(std::fabs(limiterDb_), 1) + L" dB" : L"Limiteur";
        if (text != limiter_->text) {
            limiter_->text = text;
            limiter_->secondary = !limiting;
            limiter_->repaint();
        }
    }

    void updateStats() {
        if (!live_) return;
        updateStatus();
        const int64_t now = QpcNow();
        const double dt = (double)(now - lastStatsAt_) / QpcFreq();
        if (dt < 0.2) return;
        const uint64_t frames = video_.stats.framesSent.load(), bytes = video_.stats.bytesSent.load();
        const double fps = (frames - lastFrames_) / dt, mbps = (bytes - lastBytes_) * 8.0 / dt / 1'000'000.0;
        lastFrames_ = frames; lastBytes_ = bytes; lastStatsAt_ = now;
        const int connections = omt_send_connections(sender_);
        const int w = video_.stats.width.load(), h = video_.stats.height.load();
        const std::wstring values[6] = {
            connections > 0 ? Fr(fps, 2) : L"—",
            connections > 0 ? Fr(mbps, 0) + L" Mb/s" : L"—",
            connections > 0 ? Fr(video_.stats.encodeMicros.load() / 1000.0, 1) + L" ms" : L"—",
            std::to_wstring(connections),
            std::to_wstring(video_.stats.framesDropped.load() + video_.stats.ticksLate.load()),
            w > 0 ? std::to_wstring(w) + L" × " + std::to_wstring(h) : L"—",
        };
        for (int i = 0; i < 6; i++) {
            if (stat_[i]->text != values[i]) { stat_[i]->text = values[i]; stat_[i]->repaint(); }
        }
    }

    // ---------------------------------------------------------------- OBS / vMix

    // Runs the installation on a worker thread: the UAC prompt and the copy may take a while, and
    // the windows must keep painting meanwhile (no "Not responding"). Input stays blocked.
    PluginResult runInstall(ui::View* parent) {
        PluginResult result;
        HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        const HWND owner = parent->hwnd();
        std::thread worker([&] { result = InstallObsPlugin(owner); SetEvent(done); });
        EnableWindow(owner, FALSE);
        for (;;) {
            const DWORD w = MsgWaitForMultipleObjects(1, &done, FALSE, INFINITE, QS_ALLINPUT);
            if (w == WAIT_OBJECT_0) break;
            MSG msg;
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) { PostQuitMessage((int)msg.wParam); break; }
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
        worker.join();
        CloseHandle(done);
        EnableWindow(owner, TRUE);
        SetForegroundWindow(owner);
        return result;
    }

    // Returns true when the plugin is in place afterwards.
    bool installObsPlugin(ui::View* parent) {
        const PluginResult r = runInstall(parent);
        switch (r.status) {
        case PluginInstall::Done:
            ui::Alert(parent, L"Le plugin OMT est installé", DetectObs().running
                ? L"Fermez puis relancez OBS pour qu'il le charge. « OMT Source » apparaîtra ensuite dans la liste des sources."
                : L"Au prochain lancement d'OBS, « OMT Source » sera disponible dans la liste des sources.", { L"OK" });
            return true;
        case PluginInstall::Cancelled:
            return false;
        case PluginInstall::ObsRunning:
            ui::Alert(parent, L"OBS est ouvert", L"OBS utilise le plugin actuellement installé. Fermez OBS, puis relancez l'installation.", { L"OK" });
            return false;
        case PluginInstall::FilesMissing:
            ui::Alert(parent, L"Fichiers du plugin introuvables",
                      L"Le dossier « obs-plugin » et libvmx.dll doivent se trouver à côté de FluxOMT.exe.", { L"OK" });
            return false;
        case PluginInstall::FilesAltered:
            ui::Alert(parent, L"Les fichiers du plugin ont été modifiés",
                      L"Ils ne correspondent pas à ceux livrés avec cette version de FluxOMT : l'installation est refusée. "
                      L"Téléchargez de nouveau FluxOMT.", { L"OK" });
            return false;
        default: {
            wchar_t buf[96];
            swprintf_s(buf, L"Erreur Windows %lu.", r.code);
            ui::Alert(parent, L"L'installation du plugin a échoué", buf, { L"OK" });
            return false;
        }
        }
    }

    // On launch, offer to set up OBS if it is here without the OMT plugin.
    void offerObsPlugin() {
        if (IniInt(L"obs", L"dontAsk", 0) != 0) return;
        const ObsInfo obs = DetectObs();
        if (!obs.installed || !obs.compatible || obs.pluginInstalled) return;
        bool never = false;
        const std::wstring product = obs.version.empty() ? L"OBS Studio" : L"OBS Studio " + obs.version;
        const int choice = ui::Alert(this, product + L" est installé sans le plugin OMT",
            L"Sans lui, OBS ne peut pas recevoir de flux OMT. Voulez-vous l'installer maintenant ?",
            { L"Plus tard", L"Installer" }, 1, &never, L"Ne plus me le demander");
        if (never) IniSet(L"obs", L"dontAsk", L"1");
        if (choice == 1) installObsPlugin(this);
    }

    void showReceiveDialog() {
        const float width = 532.0f, margin = 24.0f, textW = width - 2 * margin;
        std::wstring source = live_ && !address_.empty() ? address_ : ComputerName() + L" (" + Trim(name_->text()) + L")";
        const std::wstring paragraphs[] = {
            L"Le flux apparaît sur le réseau local sous le nom <b>" + ui::Escape(source) + L"</b> dès que vous cliquez sur « Démarrer le flux ».",
            L"<b>vMix</b> — version 29 ou plus récente, rien à installer",
            L"1. Cliquez sur <i>Add Input</i>, puis ouvrez l'onglet <i>NDI / OMT / Desktop Capture</i>.\n"
            L"2. Choisissez la source dans la liste OMT, puis validez.",
            L"<b>OBS Studio</b> — version 31 ou plus récente",
            L"1. Installez le plugin OMT avec le bouton ci-dessous, puis relancez OBS.\n"
            L"2. Dans <i>Sources</i>, cliquez sur <b>+</b> et ajoutez une <i>OMT Source</i>.\n"
            L"3. Choisissez la source dans la liste, puis validez.",
            L"<b>Réseau</b> — OMT n'a ni mot de passe ni chiffrement : toute personne qui peut joindre ce PC sur le réseau "
            L"peut recevoir l'image et le son. Diffusez sur un réseau local de confiance, et quand le pare-feu Windows le "
            L"demande, autorisez FluxOMT sur les réseaux privés uniquement. Un réseau filaire Gigabit ou plus rapide est conseillé.",
        };
        const float gaps[] = { 0, 14, 4, 14, 4, 14 };

        ui::View dlg(this, L"Recevoir le flux", width, 100, false);
        float y = kBar + 4;
        for (size_t i = 0; i < std::size(paragraphs); i++) {
            y += gaps[i];
            auto* p = dlg.add(new Paragraph);
            p->markup = paragraphs[i];
            p->accName = ui::StripMarkup(paragraphs[i]);
            const float h = ui::RichHeight(p->markup, p->font, textW);
            p->r = { margin, y, textW, h };
            y += h;
        }
        y += 16;
        auto* status = dlg.add(new Paragraph);
        status->secondary = true;
        status->font = Font{ 12.0f };
        auto* install = dlg.add(new ui::Button);
        auto* close = dlg.add(new ui::Button);
        close->text = L"Fermer";
        close->accName = close->text;
        close->kind = ui::Button::Primary;
        close->clicked = [&dlg] { dlg.endModal(0); };
        dlg.defaultAction = close->clicked;

        // the status line and the button depend on what is installed; lay the bottom out again after an install
        const float statusY = y;
        auto refresh = [&] {
            const ObsInfo obs = DetectObs();
            const std::wstring product = obs.version.empty() ? L"OBS Studio" : L"OBS Studio " + obs.version;
            if (!obs.installed) {
                status->markup = L"OBS Studio n'a pas été trouvé sur ce PC (les versions portables ne sont pas détectées). "
                                 L"Le plugin peut quand même être préinstallé : OBS le chargera une fois installé.";
                install->text = L"Préinstaller le plugin OMT pour OBS";
            } else if (!obs.compatible) {
                status->markup = product + L" est installé, mais le plugin OMT demande OBS 31 ou plus récent. Mettez OBS à jour.";
                install->text = L"Installer quand même le plugin";
            } else if (obs.pluginInstalled && obs.pluginCurrent) {
                status->markup = product + L" : le plugin OMT est installé et à jour.";
                install->text = L"Réinstaller le plugin OMT";
            } else if (obs.pluginInstalled) {
                status->markup = product + L" : un plugin OMT est installé, mais ce n'est pas celui livré avec FluxOMT.";
                install->text = L"Mettre à jour le plugin OMT";
            } else {
                status->markup = product + L" est installé sans le plugin OMT.";
                install->text = L"Installer le plugin OMT pour OBS";
            }
            status->accName = status->markup;
            install->accName = install->text;
            const float sh = ui::RichHeight(status->markup, status->font, textW);
            status->r = { margin, statusY, textW, sh };
            const float by = statusY + sh + 16;
            install->r = { margin, by, install->naturalWidth(), 28 };
            close->r = { width - margin - 90, by, 90, 28 };
            dlg.resize(width, by + 28 + 20);
            dlg.repaint();
        };
        install->clicked = [&] { installObsPlugin(&dlg); refresh(); };
        refresh();
        dlg.setFocus(close, false);
        dlg.runModal();
    }

    // ---------------------------------------------------------------- data

    bool startRequested_ = false, showInCapture_ = false;
    DeviceCache devices_;

    ui::TextField* name_ = nullptr;
    ui::PopUp*  source_ = nullptr;
    ui::PopUp*  res_ = nullptr;
    ui::PopUp*  fps_ = nullptr;
    ui::PopUp*  rate_ = nullptr;
    ui::PopUp*  delay_ = nullptr;
    ui::TextField* mbpsField_ = nullptr;
    ui::Label*  mbpsText_ = nullptr;
    ui::Switch* cursor_ = nullptr;
    ui::Button* start_ = nullptr;
    ui::Button* help_ = nullptr;
    ui::Label*  stat_[6] = {};
    Status*     status_ = nullptr;
    Strip       strip_[kAudioStrips];
    Meter*      masterMeter_ = nullptr;
    ui::Label*  limiter_ = nullptr;

    std::vector<DisplayInfo> displays_;
    std::wstring sourceId_;             // "screen|<display>" or "camera|<device>"
    std::wstring displayFriendly_;      // the monitor's name, to find it again after a renumbering
    bool loading_ = false;
    int customMbps_ = 200;

    AudioEngine audio_;
    VideoEngine video_;
    omt_send_t* sender_ = nullptr;
    bool live_ = false;
    std::wstring address_;
    int64_t liveSince_ = 0, lastMeterAt_ = 0, lastStatsAt_ = 0;
    float limiterDb_ = 0.0f;
    uint64_t lastFrames_ = 0, lastBytes_ = 0;
};

// The process keeps its cadence even when minimised: Windows must not throttle it in the
// background. Priorities are left at normal: the capture and audio threads get theirs from MMCSS.
void TuneProcess() {
    PROCESS_POWER_THROTTLING_STATE throttle{};
    throttle.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    throttle.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    throttle.StateMask = 0;
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &throttle, sizeof(throttle));
}

// The OMT libraries are loaded by full path from the application's folder, never searched for:
// libvmx first, so that libomt (which loads it by name) finds it already in memory.
bool LoadOmtLibraries() {
    const std::wstring dir = AppDir();
    if (!LoadLibraryExW((dir + L"\\libvmx.dll").c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32)) return false;
    return LoadLibraryExW((dir + L"\\libomt.dll").c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32) != nullptr;
}

// Writes to redirected output (UTF-8) when there is one, otherwise to the console the
// application was started from.
void PrintLine(const std::wstring& line) {
    const std::wstring text = line + L"\n";
    HANDLE std = GetStdHandle(STD_OUTPUT_HANDLE);
    const DWORD type = std && std != INVALID_HANDLE_VALUE ? GetFileType(std) : FILE_TYPE_UNKNOWN;
    if (type == FILE_TYPE_DISK || type == FILE_TYPE_PIPE) {
        const std::string utf8 = Utf8(text);
        DWORD put = 0;
        WriteFile(std, utf8.data(), (DWORD)utf8.size(), &put, nullptr);
        return;
    }
    static const bool console = AttachConsole(ATTACH_PARENT_PROCESS) != FALSE;
    if (!console) return;
    HANDLE out = CreateFileW(L"CONOUT$", GENERIC_WRITE, FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (out == INVALID_HANDLE_VALUE) return;
    DWORD put = 0;
    WriteConsoleW(out, text.c_str(), (DWORD)text.size(), &put, nullptr);
    CloseHandle(out);
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int show) {
    // DLLs are only ever loaded from System32 or by full path (see also /DEPENDENTLOADFLAG)
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);
    const std::wstring cmd = GetCommandLineW();
    if (cmd.find(L"--install-obs-plugin") != std::wstring::npos) return InstallObsPluginElevatedMain();
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (cmd.find(L"--list-sources") != std::wstring::npos) {
        // the ids usable as video/source in settings.ini
        for (const auto& d : EnumerateDisplays()) PrintLine(L"screen|" + d.deviceName + L"\t" + d.label);
        for (const auto& c : EnumerateCameras()) PrintLine(L"camera|" + c.id + L"\t" + c.name);
        return 0;
    }
    const bool start = cmd.find(L"--start") != std::wstring::npos;

    HANDLE single = CreateMutexW(nullptr, TRUE, L"FluxOMT.SingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (HWND other = FindWindowW(L"FluxOMTMain", nullptr)) {
            ShowWindow(other, SW_RESTORE);
            SetForegroundWindow(other);
            if (start) PostMessageW(other, kMsgStart, 0, 0);
        }
        return 0;
    }
    if (!LoadOmtLibraries()) {
        MessageBoxW(nullptr, L"libomt.dll et libvmx.dll doivent se trouver à côté de FluxOMT.exe.", L"FluxOMT", MB_ICONERROR);
        return 1;
    }
    TuneProcess();
    if (!ui::Init()) {
        MessageBoxW(nullptr, L"Direct2D est indisponible sur ce système.", L"FluxOMT", MB_ICONERROR);
        return 1;
    }

    int code = 0;
    {
        MainView window(start, cmd.find(L"--show-in-capture") != std::wstring::npos);
        window.show(show);
        // "FluxOMT.exe --start" goes live immediately (handy for a shortcut in the Startup folder).
        if (start) window.startStream();
        code = ui::Run();
    }
    omt_shutdown();
    if (single) CloseHandle(single);
    CoUninitialize();
    return code;
}
