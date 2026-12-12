// FluxOMT - main window and application glue. The interface is built from the controls in ui.h
// (Direct2D / DirectWrite, no UI framework); the engines are in video.cpp, audio.cpp, camera.cpp.
#include "common.h"
#include "audio.h"
#include "camera.h"
#include "obs.h"
#include "preview.h"
#include "overlay.h"
#include "syncprobe.h"
#include "mire.h"
#include "ui.h"
#include "update.h"
#include "version.h"
#include "video.h"
#include "libomt.h"

#include <objbase.h>
#include <mmsystem.h>
#include <shellapi.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windowsx.h>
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
constexpr UINT_PTR kMeterTimer = 1, kStatsTimer = 2, kStartupTimer = 3, kSaveTimer = 4, kTrayTimer = 5;
constexpr UINT kMsgStart = WM_APP + 2;             // a second launch with --start asks this instance to go live
constexpr UINT kMsgDevicesChanged = WM_APP + 3;    // the device lists were refreshed in the background
constexpr UINT kMsgTray = WM_APP + 4;              // notification-area icon events
constexpr UINT kMsgUpdate = WM_APP + 5;            // the check for a newer version finished

// Set before the window closes when FluxOMT must start again (the graphics card it runs on changed):
// the arguments of the new instance, launched once this one has let go of everything.
static std::wstring g_restartArgs;
static bool g_restart = false;
constexpr UINT kMsgPreviewClosed = WM_APP + 6;     // the preview window was closed
enum : UINT { kTrayOpen = 1, kTrayStream, kTrayQuit, kTrayMultiviewer };
const wchar_t* const kRunKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";

// window geometry, in device-independent pixels
// Long names (a screen, a camera, an audio device) are shortened with an ellipsis: the columns are
// as narrow as their rows allow, the "Résolution | Images/s" row deciding the left one.
constexpr float kLeft = 16.0f, kLeftW = 356.0f, kRight = 388.0f, kRightW = 390.0f;
constexpr float kHeaderY = 46.0f, kTop = 78.0f, kRow = 36.0f;
constexpr float kStateTop = 334.0f, kCellH = 40.0f;           // "État du flux": three rows of two
constexpr float kLeftBottom = kStateTop + 3 * kCellH;          // where both columns end
constexpr float kStripOn = 73.0f, kStripOff = 36.0f;          // a strip in use, one switched off
constexpr float kMixMinH = 38.0f, kSyncRowH = 46.0f;
// The two columns always end together: the mix line takes what the strips leave, and with all
// four in use it still has its minimum. The window never changes size.
static_assert(kTop + 4 * kStripOn + kMixMinH + kSyncRowH <= kLeftBottom, "the audio column must fit the left one");
constexpr float kBarY = kLeftBottom + 13.0f;                  // the bottom bar
constexpr float kW = 794.0f, kH = kBarY + 28.0f + 14.0f;      // the Multiviewer's minimum size too (viewer.cpp)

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
// Encoding quality, done by libomt. "Automatique" follows what the receivers ask for.
const wchar_t* const kQualities[] = { L"Automatique", L"Économique", L"Standard", L"Haute" };
const OMTQuality kQualityValues[] = { OMTQuality_Default, OMTQuality_Low, OMTQuality_Medium, OMTQuality_High };

// Estimated data rate of libomt's encoding, in Mb/s, for a picture size, a frame rate and a level
// (0 Low, 1 Medium, 2 High). From the table the OMT project publishes (720p, 1080p and 2160p at
// 60 frames/s, rate proportional to the frame rate), per pixel and frame, interpolated between
// those sizes. Typical pictures; plain ones (a desktop, a slide) take much less.
double EstimatedMbps(int w, int h, double fps, int level) {
    static const double sizes[3] = { 1280.0 * 720, 1920.0 * 1080, 3840.0 * 2160 };
    static const double at60[3][3] = { { 45, 68, 136 }, { 86, 200, 260 }, { 200, 300, 600 } };   // [size][level]
    double perPixel[3];
    for (int i = 0; i < 3; i++) perPixel[i] = at60[i][level] / (sizes[i] * 60.0);
    const double pixels = std::max(1.0, (double)w * h);
    double k;
    if (pixels <= sizes[0]) k = perPixel[0];
    else if (pixels >= sizes[2]) k = perPixel[2];
    else {
        const int i = pixels < sizes[1] ? 0 : 1;
        const double t = (std::log(pixels) - std::log(sizes[i])) / (std::log(sizes[i + 1]) - std::log(sizes[i]));
        k = perPixel[i] + t * (perPixel[i + 1] - perPixel[i]);
    }
    return k * pixels * fps;
}
// "45", "200", "580": no more precision than an estimate has
std::wstring RoundMbps(double v) {
    const double step = v < 20 ? 1 : v < 100 ? 5 : 10;
    return std::to_wstring((long long)(std::round(v / step) * step));
}
// Synchronisation: which side is held back, and by how much.
enum SyncUnit { UnitMs = 0, UnitFrames = 1 };
constexpr int kMaxSyncMs = 500;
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
    // A file that exists but could not be read whole (locked, damaged, huge) is left alone:
    // rewriting it here would throw the settings away.
    bool readable = f == INVALID_HANDLE_VALUE && GetLastError() == ERROR_FILE_NOT_FOUND;
    if (f != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER size{};
        if (GetFileSizeEx(f, &size) && size.QuadPart < (1 << 20)) {
            bytes.resize((size_t)size.QuadPart);
            DWORD got = 0;
            readable = bytes.empty() || (ReadFile(f, bytes.data(), (DWORD)bytes.size(), &got, nullptr) && got == bytes.size());
            if (!readable) bytes.clear();
        }
        CloseHandle(f);
    }
    const bool unicode = bytes.size() >= 2 && (unsigned char)bytes[0] == 0xFF && (unsigned char)bytes[1] == 0xFE;
    if (!unicode && readable) {
        std::wstring text;
        // a UTF-8 byte order mark must not end up in front of the first section name
        if (bytes.size() >= 3 && (unsigned char)bytes[0] == 0xEF && (unsigned char)bytes[1] == 0xBB && (unsigned char)bytes[2] == 0xBF) bytes.erase(0, 3);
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
        bool defaultEnhanced[2] = {};               // Windows' audio enhancements on the default device
        bool defaultSpatial = false;                // spatial sound on the default playback device
        std::vector<AudioAppInfo> apps;             // programs with sound, for the "Son du PC" strips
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
    // Nobody looks at the lists (window hidden): stop refreshing them every few seconds.
    void SetIdle(bool idle) {
        { std::lock_guard<std::mutex> lock(mx_); if (idle_ == idle) return; idle_ = idle; wanted_ = !idle; }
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
            s.defaultEnhanced[k] = AudioEnhancementsOn((AudioKind)k, L"");
        }
        s.defaultSpatial = SpatialSoundOn(L"");
        if (AppAudioSupported()) s.apps = EnumerateAudioApps();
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
            // the enhancements too: the warning goes away as soon as they are turned off
            sameAudio = sameAudio && a.defaultName[k] == b.defaultName[k] && a.defaultEnhanced[k] == b.defaultEnhanced[k] && a.defaultSpatial == b.defaultSpatial &&
                a.audio[k].size() == b.audio[k].size() &&
                std::equal(a.audio[k].begin(), a.audio[k].end(), b.audio[k].begin(),
                           [](const AudioDeviceInfo& x, const AudioDeviceInfo& y) { return x.id == y.id && x.name == y.name && x.enhanced == y.enhanced && x.spatial == y.spatial; });
        }
        const bool sameApps = a.apps.size() == b.apps.size() &&
            std::equal(a.apps.begin(), a.apps.end(), b.apps.begin(),
                       [](const AudioAppInfo& x, const AudioAppInfo& y) { return x.exe == y.exe && x.name == y.name; });
        return sameDisplays && sameCams && sameAudio && sameApps;
    }
    void Loop() {
        SetThreadDescription(GetCurrentThread(), L"FluxOMT device lists");
        const bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
        for (;;) {
            {
                std::unique_lock<std::mutex> lock(mx_);
                cv_.wait_for(lock, std::chrono::seconds(idle_ ? 3600 : 3), [this] { return quit_ || wanted_; });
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
    bool quit_ = false, wanted_ = false, idle_ = false;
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

// Bottom-left status: a dot (red when live, grey otherwise), then the state, then the source or
// the reason it fails.
struct Status : ui::Control {
    bool live = false, warning = false;
    std::wstring head, tail;
    void paint(ui::Canvas& c) override {
        const Font font{ 13.0f, Weight::Regular, true };
        float x = r.x;
        c.circle(x + 4.0f, r.cy(), live ? 4.5f : 3.5f, live ? ui::T.red : ui::T.secondary);
        x += 15.0f;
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

// ------------------------------------------------------------------ network interfaces

// An active network adapter with an IPv4 address: what the "Carte réseau" option offers.
struct NetAdapter {
    std::wstring id;        // adapter GUID, "{...}": what libomt's NetworkInterface setting takes
    std::wstring name;      // "Ethernet 2"
    std::wstring address;   // first IPv4 address
};
std::vector<NetAdapter> EnumerateAdapters() {
    std::vector<NetAdapter> out;
    ULONG size = 16 * 1024;
    std::vector<uint8_t> buf;
    ULONG rc = ERROR_BUFFER_OVERFLOW;
    for (int tries = 0; tries < 3 && rc == ERROR_BUFFER_OVERFLOW; tries++) {
        buf.resize(size);
        rc = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, nullptr,
                                  reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()), &size);
    }
    if (rc != NO_ERROR) return out;
    for (auto* a = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()); a; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK || !a->FirstUnicastAddress) continue;
        const SOCKET_ADDRESS& sa = a->FirstUnicastAddress->Address;
        if (!sa.lpSockaddr || sa.lpSockaddr->sa_family != AF_INET) continue;
        const uint8_t* b = reinterpret_cast<const uint8_t*>(&reinterpret_cast<const sockaddr_in*>(sa.lpSockaddr)->sin_addr);
        wchar_t ip[24];
        swprintf_s(ip, L"%u.%u.%u.%u", b[0], b[1], b[2], b[3]);     // no Winsock start-up needed for this
        out.push_back({ Wide(a->AdapterName), a->FriendlyName ? a->FriendlyName : L"", ip });
    }
    return out;
}
// The interface chosen in Options ("" = all), handed to libomt: senders made afterwards accept
// connections and announce themselves only through it.
std::wstring ChosenAdapter() { return IniGet(L"network", L"interface", L""); }
// A laptop with two graphics cards may run FluxOMT on the one that does not drive the screen,
// and Windows then refuses to capture it. Checked in a separate process before this one uses
// graphics (Windows reads its per-program setting only then), once per screen and per place
// FluxOMT runs from: the setting it may put right counts for this very launch.
void CheckGraphicsCardOnce() {
    const std::wstring source = IniGet(L"video", L"source", L"");
    if (source.rfind(L"screen|", 0) != 0) return;
    const std::wstring display = source.substr(7);
    wchar_t exe[MAX_PATH];
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) return;
    const std::wstring done = std::wstring(exe) + L"|" + display + L"|" + DisplayCardName(display);
    if (IniGet(L"app", L"graphicsChecked", L"") == done) return;
    std::wstring command = L"\"" + std::wstring(exe) + L"\" --gpu-check " + display;
    STARTUPINFOW si{ sizeof(si) };
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) return;
    DWORD code = 1;
    if (WaitForSingleObject(pi.hProcess, 5000) == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &code);
    else TerminateProcess(pi.hProcess, 1);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (code == 0 || code == 2) IniSet(L"app", L"graphicsChecked", done);
}

void ApplyAdapter() { omt_settings_set_string("NetworkInterface", Utf8(ChosenAdapter()).c_str()); }

// Small eye beside "Source": opens or closes the preview. Lit while the preview is open.
struct EyeButton : ui::Control {
    bool on = false;
    std::function<void()> clicked;
    bool interactive() const override { return true; }
    bool focusable() const override { return true; }
    void paint(ui::Canvas& c) override {
        if (hovered || pressed) c.fillRound(r, 6, ui::T.hover);
        const ui::Color ink = on ? ui::T.accent : ui::T.secondary;
        const float cx = r.cx(), cy = r.cy();
        D2D1_POINT_2F upper[13], lower[13];
        for (int i = 0; i <= 12; i++) {
            const float t = -1.0f + i / 6.0f, x = cx + 7.5f * t, dy = 4.6f * (1.0f - t * t);
            upper[i] = { x, cy - dy };
            lower[i] = { x, cy + dy };
        }
        c.polyline(upper, 13, ink, 1.4f);
        c.polyline(lower, 13, ink, 1.4f);
        c.circle(cx, cy, 2.4f, ink);
    }
    void release(float, float, bool inside) override { if (inside) activate(); }
    void activate() override { if (clicked) clicked(); }
    DWORD accRole() const override { return ROLE_SYSTEM_CHECKBUTTON; }
    DWORD accState() const override { return ui::Control::accState() | (on ? STATE_SYSTEM_CHECKED : 0); }
    std::wstring accAction() const override { return on ? L"Fermer l'aperçu" : L"Afficher l'aperçu"; }
};

// A small "i" in a circle: opens a help sheet.
struct InfoButton : ui::Control {
    std::function<void()> clicked;
    bool interactive() const override { return true; }
    bool focusable() const override { return true; }
    float focusRadius() const override { return r.h / 2; }
    void paint(ui::Canvas& c) override {
        if (hovered || pressed) c.fillRound(r, r.h / 2, ui::T.hover);
        const ui::Color ink = hovered ? ui::T.text : ui::T.secondary;
        const float d = 14.0f;
        c.strokeRound({ r.cx() - d / 2, r.cy() - d / 2, d, d }, d / 2, ink, 1.2f);
        c.text(L"i", r, ui::Font{ 11.0f, ui::Weight::Semibold }, ink, ui::Align::Center);
    }
    void release(float, float, bool inside) override { if (inside) activate(); }
    void activate() override { if (clicked) clicked(); }
    DWORD accRole() const override { return ROLE_SYSTEM_PUSHBUTTON; }
    std::wstring accAction() const override { return L"Ouvrir"; }
};

// "Mono", beside the name of an audio strip: a small pill, filled when on.
struct MonoToggle : ui::Control {
    bool on = false;
    std::function<void(bool)> toggled;
    static constexpr float kWidth = 42.0f, kHeight = 18.0f;
    bool interactive() const override { return true; }
    bool focusable() const override { return true; }
    float focusRadius() const override { return kHeight / 2; }
    void paint(ui::Canvas& c) override {
        const float radius = r.h / 2;
        if (on) c.fillRound(r, radius, enabled ? ui::T.accent : ui::T.hover);
        else {
            if (hovered || pressed) c.fillRound(r, radius, ui::T.hover);
            c.strokeRound(r, radius, ui::T.separator, 1.0f);
        }
        const ui::Color ink = on ? (enabled ? ui::Rgb(255, 255, 255) : ui::T.secondary) : (enabled ? ui::T.secondary : ui::T.tertiary);
        c.text(L"Mono", r, ui::Font{ 11.0f, ui::Weight::Medium }, ink, ui::Align::Center);
    }
    void release(float, float, bool inside) override { if (inside) activate(); }
    void activate() override {
        if (!enabled) return;
        on = !on;
        repaint();
        if (toggled) toggled(on);
    }
    DWORD accRole() const override { return ROLE_SYSTEM_CHECKBUTTON; }
    DWORD accState() const override { return ui::Control::accState() | (on ? STATE_SYSTEM_CHECKED : 0); }
    std::wstring accAction() const override { return L"Basculer"; }
};

// A yellow warning triangle after a strip's name: Windows' audio enhancements process the sound of
// its device before FluxOMT gets it. A click explains.
struct FxWarning : ui::Control {
    std::function<void()> clicked;
    static constexpr float kSize = 20.0f;
    bool interactive() const override { return true; }
    bool focusable() const override { return true; }
    void paint(ui::Canvas& c) override {
        if (hovered || pressed) c.fillRound(r, 5, ui::T.hover);
        const float cx = r.cx(), cy = r.cy() + 0.5f;
        const D2D1_POINT_2F tri[3] = { { cx, cy - 7.0f }, { cx + 7.5f, cy + 6.0f }, { cx - 7.5f, cy + 6.0f } };
        c.polygon(tri, 3, ui::T.yellow);
        const ui::Color ink = ui::Rgb(0, 0, 0);
        c.line(cx, cy - 2.6f, cx, cy + 1.4f, ink, 1.6f);
        c.circle(cx, cy + 3.7f, 0.95f, ink);
    }
    void release(float, float, bool inside) override { if (inside) activate(); }
    void activate() override { if (clicked) clicked(); }
    DWORD accRole() const override { return ROLE_SYSTEM_PUSHBUTTON; }
    std::wstring accAction() const override { return L"Expliquer"; }
};

// The delay of one audio strip: a small clock and "0 ms", filled when the strip is held back.
// A double click opens the value for typing.
struct DelayPill : ui::Control {
    int ms = 0;
    std::function<void(int)> changed;
    static constexpr float kWidth = 64.0f, kHeight = 18.0f;
    bool interactive() const override { return true; }
    bool focusable() const override { return true; }
    bool wantsTextInput() const override { return editing_; }
    float focusRadius() const override { return kHeight / 2; }
    void paint(ui::Canvas& c) override {
        const float radius = r.h / 2;
        const ui::Font font{ 11.0f, ui::Weight::Medium };
        if (editing_) {
            // being typed: a field, the digits selected until the first key
            c.fillRound(r, radius, ui::T.field);
            c.strokeRound(r, radius, ui::T.accent, 1.2f);
            const std::wstring unit = L" ms";
            const float wd = ui::TextWidth(typed_, font), wu = ui::TextWidth(unit, font);
            const float x = r.x + (r.w - wd - wu) / 2;
            if (all_ && !typed_.empty()) c.fill({ x - 1, r.y + 3, wd + 2, r.h - 6 }, ui::Fade(ui::T.accent, 0.45f));
            c.text(typed_, { x, r.y, wd + 4, r.h }, font, ui::T.text);
            c.text(unit, { x + wd, r.y, wu + 4, r.h }, font, ui::T.secondary);
            if (!all_) c.fill({ std::round(x + wd), r.y + 4, 1, r.h - 8 }, ui::T.text);
            return;
        }
        const bool on = ms > 0;
        if (on) c.fillRound(r, radius, enabled ? ui::T.accent : ui::T.hover);
        else {
            if (hovered || pressed) c.fillRound(r, radius, ui::T.hover);
            c.strokeRound(r, radius, ui::T.separator, 1.0f);
        }
        const ui::Color ink = on ? (enabled ? ui::Rgb(255, 255, 255) : ui::T.secondary) : (enabled ? ui::T.secondary : ui::T.tertiary);
        // a clock: the strip waits
        const float cx = r.x + 11.0f, cy = r.cy();
        c.strokeRound({ cx - 4.2f, cy - 4.2f, 8.4f, 8.4f }, 4.2f, ink, 1.1f);
        const D2D1_POINT_2F hands[3] = { { cx, cy - 2.6f }, { cx, cy }, { cx + 2.0f, cy + 1.0f } };
        c.polyline(hands, 3, ink, 1.1f);
        c.text(std::to_wstring(ms) + L" ms", { r.x + 18.0f, r.y, r.w - 22.0f, r.h }, font, ink, ui::Align::Center);
    }
    // A double click (or Enter, Space) opens the value for typing, all of it selected: the
    // number typed replaces it, Enter sets it, Escape leaves it as it was.
    void doubleClick(float, float) override { beginEdit(); }
    void activate() override { beginEdit(); }
    bool key(WPARAM vk, bool, bool) override {
        if (!editing_) {
            if (vk != VK_RETURN) return false;
            beginEdit();
            return true;
        }
        switch (vk) {
        case VK_RETURN: commit(); return true;
        case VK_ESCAPE: editing_ = false; repaint(); return true;
        case VK_BACK:
            if (all_) typed_.clear();
            else if (!typed_.empty()) typed_.pop_back();
            all_ = false;
            repaint();
            return true;
        case VK_DELETE: typed_.clear(); all_ = false; repaint(); return true;
        case VK_LEFT: case VK_RIGHT: case VK_HOME: case VK_END: all_ = false; repaint(); return true;
        case VK_SPACE: return true;
        }
        return false;
    }
    void character(wchar_t ch) override {
        if (!editing_ || ch < L'0' || ch > L'9') return;
        if (all_) { typed_.clear(); all_ = false; }
        if (typed_.size() < 3) typed_ += ch;
        repaint();
    }
    void focusChanged() override { if (!focused && editing_) commit(); }     // a click elsewhere sets it too
    DWORD accRole() const override { return ROLE_SYSTEM_TEXT; }
    std::wstring accValue() const override { return editing_ ? typed_ : ms ? std::to_wstring(ms) + L" ms" : L"aucun retard"; }
    std::wstring accAction() const override { return L"Modifier"; }

private:
    bool editing_ = false, all_ = false;
    std::wstring typed_;
    void beginEdit() {
        if (!enabled || editing_) return;
        editing_ = true;
        all_ = true;
        typed_ = std::to_wstring(ms);
        repaint();
    }
    void commit() {
        editing_ = false;
        const int v = std::clamp(typed_.empty() ? 0 : _wtoi(typed_.c_str()), 0, kMaxSyncMs);
        repaint();
        if (v == ms) return;
        ms = v;
        if (changed) changed(v);
    }
};

class MainView : public ui::View {
public:
    MainView(bool startRequested, bool showInCapture)
        : ui::View(nullptr, L"FluxOMT", kW, kH, true), startRequested_(startRequested), showInCapture_(showInCapture) {
        devices_.Start(hwnd());
        build();
        loadSettings();
        audio_.Start();
        RefreshAutostart();
        addTrayIcon();
        // once a day at most, a few seconds after start-up
        if (Updater::DueForAutomaticCheck()) updater_.check(hwnd(), kMsgUpdate, false, 4000);
        setTimer(kMeterTimer, 33);
        setTimer(kStatsTimer, 500);
        setTimer(kStartupTimer, 700);
    }
    ~MainView() override {
        stopStream();
        audio_.Stop();
        devices_.Stop();
    }

    // ---- notification area ("system tray")

    void hideToTray() {
        closePreview();         // nobody looks: nothing captured for it
        ShowWindow(hwnd(), SW_HIDE);
        // the first time, say where the window went
        if (IniInt(L"app", L"trayHintShown", 0) == 0) {
            IniSet(L"app", L"trayHintShown", L"1");
            NOTIFYICONDATAW nid = trayData(NIF_INFO);
            wcscpy_s(nid.szInfoTitle, L"FluxOMT continue de tourner");
            wcscpy_s(nid.szInfo, L"La fenêtre est réduite dans la zone de notification. Cliquez sur l'icône pour la rouvrir.");
            nid.dwInfoFlags = NIIF_INFO | NIIF_RESPECT_QUIET_TIME;
            Shell_NotifyIconW(NIM_MODIFY, &nid);
        }
    }
    void restoreFromTray() {
        ShowWindow(hwnd(), SW_SHOW);
        ShowWindow(hwnd(), SW_RESTORE);
        SetForegroundWindow(hwnd());
        // what waited for the window to be on screen
        if (offerPending_) { offerPending_ = false; setTimer(kStartupTimer, 500); }
    }

    void startStream() {
        if (live_) return;
        setFocus(nullptr);
        std::wstring name = Trim(name_->text());
        if (name.empty()) { name = L"FluxOMT"; name_->setText(name); }

        VideoConfig cfg;
        if (sourceIsCamera()) {
            cfg.cameraId = sourceValue();
        } else {
            cfg.displayName = sourceValue();
            cfg.displayFriendly = MonitorFriendlyName(cfg.displayName.c_str());
            if (cfg.displayFriendly.empty()) cfg.displayFriendly = displayFriendly_;
            else displayFriendly_ = cfg.displayFriendly;
        }
        // "Native" sends the source as it comes; any other size is fitted, proportions kept
        const ResOption& res = kRes[std::clamp(res_->current, 0, (int)std::size(kRes) - 1)];
        cfg.outW = res.w; cfg.outH = res.h;
        const FpsOption& fps = kFps[std::clamp(fps_->current, 0, (int)std::size(kFps) - 1)];
        cfg.fpsN = fps.n; cfg.fpsD = fps.d;
        cfg.cursor = cursor_->on && !sourceIsCamera();
        if (!sourceIsCamera()) cfg.overlay = overlay_;      // laid over screens only
        saveSettings();

        sender_ = omt_send_create(Utf8(name).c_str(), kQualityValues[std::clamp(quality_->current, 0, (int)std::size(kQualities) - 1)]);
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
        streamOrigin_ = origin;
        std::wstring error;
        if (preview_) preview_->pause();        // a camera opened by the preview must be free for the stream
        video_.WantThumbnails(preview_ != nullptr);
        if (!video_.Start(sender_, cfg, origin, error)) {
            omt_send_destroy(sender_);
            sender_ = nullptr;
            SetGpuPriority(false);
            timeEndPeriod(1);
            refreshPreview();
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
        lastSendDrops_ = 0;
        saturatedUntil_ = 0;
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
        else if (id == kStatsTimer) {
            if (startPending_ && ui::ModalDepth() == 0) { startPending_ = false; startStream(); }
            if (updatePending_) offerUpdate();
            if (devicesPending_ && !ui::MenuOpen()) refillDevices();
            if (video_.CaptureError() == L"cross-gpu") crossGpuSeen_ = true;
            fixGraphicsCard();
            updateStats();
        }
        else if (id == kSaveTimer) { KillTimer(hwnd(), kSaveTimer); saveSettings(); }
        else if (id == kStartupTimer) {
            KillTimer(hwnd(), kStartupTimer);
            // never over another dialog, and never while live: the stream would show it
            if (ui::ModalDepth() > 0) { setTimer(kStartupTimer, 1000); return; }
            // started hidden (launch with Windows): a dialog nobody sees would block the tray menu
            // and a later "--start"; it waits until the window is opened
            if (!IsWindowVisible(hwnd())) { offerPending_ = true; return; }
            if (!live_ && !startRequested_) offerObsPlugin();
        }
        else if (id == kTrayTimer) addTrayIcon();
    }
    bool onCommand(UINT msg, WPARAM wp, LPARAM lp) override {
        if (msg == kMsgStart) {
            // a dialog is open: go live as soon as it closes (checked by the statistics timer)
            if (ui::ModalDepth() == 0) startStream(); else startPending_ = true;
            return true;
        }
        if (msg == kMsgDevicesChanged) {
            // not under an open menu: done as soon as it closes (the statistics timer looks)
            if (ui::MenuOpen()) devicesPending_ = true;
            else refillDevices();
            return true;
        }
        if (msg == kMsgTray) { trayEvent(LOWORD(lp), wp); return true; }
        if (msg == kMsgUpdate) { updateChecked((UpdateResult)wp, lp != 0); return true; }
        if (msg == kMsgPreviewClosed) { closePreview(); return true; }
        if (msg == taskbarCreated_) { addTrayIcon(); return true; }     // Explorer restarted
        return false;
    }
    bool onMinimize() override {
        closePreview();
        if (!trayMinimize_) return false;
        hideToTray();
        return true;
    }
    void onClosing() override {
        preview_.reset();
        removeTrayIcon();       // while the window still exists: the shell identifies the icon by it
        stopStream();
        saveSettings();
    }

private:
    struct Strip {
        ui::Label*      name = nullptr;
        ui::PopUp*      device = nullptr;
        ui::MuteButton* mute = nullptr;
        MonoToggle*     mono = nullptr;
        FxWarning*      fx = nullptr;       // Windows' audio enhancements are on for its device
        DelayPill*      delay = nullptr;
        Meter*          meter = nullptr;
        ui::Slider*     fader = nullptr;
        ui::Label*      db = nullptr;
        std::wstring    devId;      // "off", "" (Windows default) or an endpoint id
        bool            fxOn = false;       // the triangle is shown: enhancements, spatial sound or both
        bool            enhanced = false, spatial = false;
    };

    // Intel's graphics are left at normal priority, as OBS does: raising it there is known to do more
    // harm than good. (On a laptop with two cards, a game runs on the other one anyway.)
    static bool OnIntelGraphics() {
        ComPtr<IDXGIFactory1> f;
        ComPtr<IDXGIAdapter1> a;
        DXGI_ADAPTER_DESC1 d{};
        return SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&f))) && SUCCEEDED(f->EnumAdapters1(0, &a)) &&
               SUCCEEDED(a->GetDesc1(&d)) && d.VendorId == 0x8086;
    }

    static void SetGpuPriority(bool raised) {
        // Our GPU work is tiny (one conversion a frame), but behind a game that keeps the card
        // busy it waited its turn for 60 ms and more, a picture repeated each time (measured with
        // the Multiviewer, same work: down to 15 frames a second). Only the real-time class gets
        // ahead of a game; Windows grants it to programs run as administrator (OBS does the same).
        using Fn = LONG (WINAPI*)(HANDLE, int);
        static Fn fn = [] {
            HMODULE gdi = LoadLibraryExW(L"gdi32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            return gdi ? reinterpret_cast<Fn>(GetProcAddress(gdi, "D3DKMTSetProcessSchedulingPriorityClass")) : nullptr;
        }();
        if (!fn) return;
        if (!raised || OnIntelGraphics()) { fn(GetCurrentProcess(), 2 /* NORMAL */); return; }
        wchar_t forced[4] = {};          // FLUXOMT_GPU_CLASS=n (development): that class only
        if (GetEnvironmentVariableW(L"FLUXOMT_GPU_CLASS", forced, 4)) { fn(GetCurrentProcess(), _wtoi(forced)); return; }
        if (fn(GetCurrentProcess(), 5 /* REALTIME */) != 0 && fn(GetCurrentProcess(), 4 /* HIGH */) != 0) fn(GetCurrentProcess(), 3 /* ABOVE_NORMAL */);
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

        // ---- video: six rows, resolution and frame rate side by side on the fourth
        label(L"Vidéo", { kLeft + 6, kHeaderY, 200, 26 }, header);
        ui::Panel* video = panel({ kLeft, kTop, kLeftW, kRow * 6 });
        for (int i = 1; i < 6; i++) video->separators.push_back(kTop + kRow * i);
        // between "Résolution" and "Images/s": right after the widest resolution
        float widestRes = 0;
        for (const auto& r : kRes) widestRes = std::max(widestRes, ui::TextWidth(r.label, Font{}));
        const float splitX = std::round(kLeft + 14 + ui::TextWidth(L"Résolution", Font{}) + 8 + widestRes + 34 + 8);
        video->rules.push_back({ splitX, kTop + kRow * 3, 1, kRow });
        const wchar_t* rows[6] = { L"Nom du flux", L"Source", L"Caméra incrustée", L"Résolution", L"Qualité",
                                   L"Afficher le pointeur de la souris" };
        for (int i = 0; i < 6; i++) label(rows[i], { kLeft + 14, kTop + kRow * i, i == 3 ? 120.0f : 240.0f, kRow });
        label(L"Images/s", { splitX + 12, kTop + kRow * 3, 90, kRow });

        name_ = add(new ui::TextField);
        name_->r = { rowRight - 170, kTop + 6, 170, 24 };
        name_->accName = rows[0];
        name_->committed = [this] { saveSettings(); updateStatus(); };

        eye_ = add(new EyeButton);
        eye_->r = { kLeft + 14 + ui::TextWidth(rows[1], Font{}) + 6, kTop + kRow + 6, 26, 24 };
        eye_->accName = L"Aperçu de l'image envoyée";
        eye_->clicked = [this] { if (preview_) closePreview(); else showPreview(); };
        source_ = popUp(rowRight, kTop + kRow + 6, 200, rows[1]);
        source_->refresh = [this] { devices_.RefreshSoon(); fillSources(); };
        source_->activated = [this](int i) {
            sourceId_ = source_->data[i];
            updateSourceState();
            saveSettings();
            showPreview();          // which one it was: see it
        };
        // a camera over the screen: placed and resized in the preview, which opens for it
        pipCam_ = popUp(rowRight, kTop + kRow * 2 + 6, 180, rows[2]);
        pipCam_->refresh = [this] { devices_.RefreshSoon(); fillPipCameras(); };
        pipCam_->activated = [this](int i) {
            overlay_->SetDevice(pipCam_->data[i]);
            updateOverlayActive();
            saveSettings();
            if (!pipCam_->data[i].empty()) showPreview();
            else refreshPreview();
        };
        res_ = popUp(splitX - 8, kTop + kRow * 3 + 6, widestRes, rows[3]);
        for (const auto& r : kRes) res_->add(r.label);
        res_->activated = [this](int) { saveSettings(); refreshPreview(); };
        fps_ = popUp(rowRight, kTop + kRow * 3 + 6, 90, L"Images par seconde");
        for (const auto& f : kFps) fps_->add(f.label);
        fps_->activated = [this](int) { updateSync(); saveSettings(); refreshPreview(); };

        quality_ = popUp(rowRight, kTop + kRow * 4 + 6, 200, rows[4]);
        for (const wchar_t* q : kQualities) quality_->add(q);
        quality_->activated = [this](int) { saveSettings(); };
        quality_->refresh = [this] { updateQualityLabels(); };

        cursor_ = add(new ui::Switch);
        cursor_->r = { rowRight - 34, kTop + kRow * 5 + 8, 34, 20 };
        cursor_->accName = rows[5];
        cursor_->toggled = [this](bool) { saveSettings(); refreshPreview(); };

        // ---- stream state: a grid of six cells (three rows of two), the caption above the value
        label(L"État du flux", { kLeft + 6, kStateTop - 32, 200, 26 }, header);
        // beside the title: a dot (red when live), the state, and what goes wrong
        status_ = add(new Status);
        status_->accName = L"État";
        const float statusX = std::round(kLeft + 6 + ui::TextWidth(L"État du flux", header) + 12);
        // at the end of the title line: how many streams a network carries
        auto* netHelp = add(new InfoButton);
        netHelp->r = { kLeft + kLeftW - 24, kStateTop - 30, 22, 22 };
        netHelp->accName = L"Capacité du réseau : combien de flux une carte réseau fait passer";
        netHelp->clicked = [this] { showNetworkHelp(); };
        status_->r = { statusX, kStateTop - 32, netHelp->r.x - 6 - statusX, 26 };
        ui::Panel* state = panel({ kLeft, kStateTop, kLeftW, kCellH * 3 });
        const float cellW = std::floor(kLeftW / 2);
        state->rules.push_back({ kLeft + cellW, kStateTop, 1, kCellH * 3 });
        for (int r = 1; r < 3; r++) state->rules.push_back({ kLeft, kStateTop + kCellH * r, kLeftW, 1 });
        const wchar_t* captions[6] = { L"Images/s", L"Débit réseau", L"Encodage", L"Récepteurs", L"Images perdues", L"Sortie" };
        for (int i = 0; i < 6; i++) {
            const float x = kLeft + cellW * (i % 2) + 12, y = kStateTop + kCellH * (i / 2);
            label(captions[i], { x, y + 3, cellW - 20, 17 }, Font{ 12.0f }, true);
            stat_[i] = label(L"—", { x, y + 19, cellW - 20, 18 }, Font{ 13.0f, Weight::Regular, true });
            stat_[i]->accName = captions[i];
        }

        // ---- mixer: placed by layoutAudio, a strip switched off taking a single line
        label(L"Audio", { kRight + 6, kHeaderY, 200, 26 }, header);
        mixer_ = panel({ kRight, kTop, kRightW, 100 });
        for (int i = 0; i < kAudioStrips; i++) {
            Strip& s = strip_[i];
            const std::wstring name = kStripNames[i];
            s.mute = add(new ui::MuteButton);
            s.mute->accName = name + L", couper";
            s.mute->toggled = [this, i](bool on) {
                audio_.SetMuted(i, on);
                updateStripState(i);
                saveSettings();
            };
            s.name = label(name, { 0, 0, 150, 24 });
            // Mono: for a microphone on one input of a stereo pair (the left of "Analog 7+8"),
            // heard on both sides. Right after the name.
            s.mono = add(new MonoToggle);
            s.mono->accName = name + L", mono (le son sur les deux côtés)";
            s.mono->toggled = [this, i](bool on) { audio_.SetMono(i, on); saveSettings(); };
            s.fx = add(new FxWarning);
            s.fx->visible = false;
            s.fx->accName = name + L", effets audio de Windows actifs";
            s.fx->clicked = [this, i] { explainEnhancements(i); };
            s.device = popUp(kRight + kRightW - 10.0f, 0, 160, name + L", périphérique");
            s.device->refresh = [this, i] { devices_.RefreshSoon(); fillDevices(i); };
            s.device->activated = [this, i](int index) {
                strip_[i].devId = strip_[i].device->data[index];
                audio_.SetDevice(i, strip_[i].devId);
                updateEnhancements(i);
                updateStripState(i);
                saveSettings();
            };
            s.device->resized = [this] { layoutAudio(); };
            s.meter = add(new Meter);
            s.fader = add(new ui::Slider);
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
            s.db = label(L"", { 0, 0, 58, 33 }, Font{ 12.0f, Weight::Regular, true }, true, ui::Align::Right);
            // its own delay: the PC's sound waits for a late microphone (Bluetooth, processed),
            // without moving the rest
            s.delay = add(new DelayPill);
            s.delay->accName = name + L", retard";
            s.delay->changed = [this, i](int ms) { audio_.SetStripDelay(i, ms); saveSettings(); layoutAudio(); };
        }
        mixLabel_ = label(L"Mix envoyé", { 0, 0, 120, 40 });
        masterMeter_ = add(new Meter);
        limiter_ = label(L"Limiteur", { 0, 0, 58, 40 }, Font{ 12.0f, Weight::Regular, true }, true, ui::Align::Right);
        limiter_->accName = L"Limiteur";

        // The picture's delay; the sound is delayed strip by strip (the pill of each strip).
        syncLabel_ = label(L"Décalage de l'image", { 0, 0, 200, kSyncRowH });
        measure_ = add(new ui::Button);
        measure_->text = L"Mesurer…";
        measure_->accName = L"Mesurer la synchronisation de l'image et du son";
        measure_->clicked = [this] { showSyncDialog(); };
        syncHint_ = label(L"", { 0, 0, 10, kSyncRowH }, Font{ 13.0f, Weight::Regular, true }, true, ui::Align::Right);
        syncField_ = add(new ui::TextField);
        syncField_->numeric = true;
        syncField_->alignRight = true;
        syncField_->maxLength = 3;
        syncField_->font = Font{ 13.0f, Weight::Regular, true };
        syncField_->accName = L"Décalage de l'image";
        syncField_->committed = [this] { readSyncValue(); };
        syncUnit_ = popUp(kRight + kRightW - 10.0f, 0, 120, L"Unité du décalage de l'image");
        syncUnit_->add(L"ms");
        syncUnit_->add(L"images");
        syncUnit_->activated = [this](int unit) { changeSyncUnit(unit); };
        syncUnit_->resized = [this] { layoutSync(); };

        // ---- bottom bar (help first: Tab follows the reading order); placed by layoutAudio
        help_ = add(new ui::Button);
        help_->text = L"OBS / vMix…";
        help_->accName = L"OBS et vMix : recevoir et envoyer en OMT";
        help_->clicked = [this] { showReceiveDialog(); };
        start_ = add(new ui::Button);
        start_->kind = ui::Button::Primary;
        start_->text = L"Démarrer le flux";
        start_->clicked = [this] { live_ ? stopStream() : startStream(); };
        options_ = add(new ui::Button);
        options_->text = L"Options…";
        options_->clicked = [this] { showOptions(); };
        multiviewer_ = add(new ui::Button);
        multiviewer_->text = L"Multiviewer";
        multiviewer_->accName = L"Ouvrir FluxOMT Multiviewer";
        multiviewer_->clicked = [this] { openMultiviewer(); };
        // bottom left, always: the stream's full name, as receivers list it
        where_ = label(L"", { 0, 0, 10, 28 }, Font{ 13.0f, Weight::Regular, true }, true);
        where_->accName = L"Nom du flux sur le réseau";
        layoutAudio();

        defaultAction = [this] { if (!live_) startStream(); };
        canClose = [this] {
            if (!live_ || g_restart || installing_) return true;      // installing: the offer already said it stops the stream
            return ui::Alert(this, L"Le flux est en direct", L"Quitter arrête la diffusion pour tous les récepteurs.",
                             { L"Annuler", L"Arrêter et quitter" }, 1) == 1;
        };
    }

    // ---------------------------------------------------------------- settings

    void saveSoon() { setTimer(kSaveTimer, 600); }      // wheel and keyboard steps come in bursts

    // ---- synchronisation: a value in ms or in frames, converted with the stream's frame rate

    double syncFps() const { return currentFps(); }
    int maxSyncValue(int unit) const {
        return unit == UnitMs ? kMaxSyncMs : std::max(1, (int)std::floor(kMaxSyncMs * syncFps() / 1000.0 + 1e-6));
    }
    double syncMs() const {
        return syncUnit_->current == UnitFrames ? syncValue_ * 1000.0 / syncFps() : (double)syncValue_;
    }
    // The picture waits; each sound strip has its own delay.
    void applySync() {
        audio_.SetDelay(0);
        video_.SetDelay((int64_t)std::llround(syncMs() * 10'000.0));
    }
    // The value as typed, and its equivalent in the other unit beside it.
    void updateSync() {
        syncValue_ = std::clamp(syncValue_, 0, maxSyncValue(syncUnit_->current));
        if (!syncField_->focused) syncField_->setText(std::to_wstring(syncValue_));
        const bool on = true;
        if (syncUnit_->current == UnitFrames) {
            const double ms = syncMs();
            syncHint_->text = L"= " + (std::fabs(ms - std::round(ms)) < 0.05 ? std::to_wstring((int)std::lround(ms)) : Fr(ms, 1)) + L" ms";
        } else {
            const double frames = syncValue_ * syncFps() / 1000.0;
            const bool whole = std::fabs(frames - std::round(frames)) < 0.05;
            const std::wstring n = whole ? std::to_wstring((int)std::lround(frames)) : Fr(frames, 1);
            syncHint_->text = (whole ? L"= " : L"≈ ") + n + (frames >= 2.0 || (!whole && frames > 1.0) ? L" images" : L" image");
        }
        syncHint_->enabled = on;
        layoutSync();
        applySync();
        repaint();
    }
    void layoutSync() {
        const float y = syncTop_;
        syncField_->r = { syncUnit_->r.x - 6 - 54, y + 11, 54, 24 };
        const float hintW = ui::TextWidth(syncHint_->text, syncHint_->font);
        syncHint_->r = { syncField_->r.x - 10 - hintW, y, hintW, kSyncRowH };
        // the equivalence in the other unit only when there is a delay to convert, and only where
        // it does not run into the button
        syncHint_->visible = syncValue_ > 0 && (!measure_ || syncHint_->r.x >= measure_->r.right() + 8);
    }

    // Places the audio strips, the mix and the picture's delay, then the bottom bar. A strip in use
    // has its name line, then its meter and fader; one switched off only its name line (and its
    // delay, when it has one). The mix line takes the room left, so that the two columns always
    // end together (see kMixMinH).
    void layoutAudio() {
        if (!mixer_ || !where_) return;
        const float stripRight = kRight + kRightW - 10.0f;
        const float levelX = kRight + 14, levelW = stripRight - 58 - 5 - DelayPill::kWidth - 11 - levelX;
        float y = kTop;
        mixer_->separators.clear();
        for (int i = 0; i < kAudioStrips; i++) {
            Strip& s = strip_[i];
            const bool on = s.devId != L"off";
            const float h = on ? kStripOn : kStripOff;
            const float cy = y + (on ? 20.0f : h / 2);         // the name line
            s.mute->r = { kRight + 12, cy - 11, 28, 22 };
            s.name->r = { kRight + 48, cy - 12, 150, 24 };
            s.mono->r = { kRight + 48 + ui::TextWidth(s.name->text, Font{}) + 8, cy - MonoToggle::kHeight / 2,
                          MonoToggle::kWidth, MonoToggle::kHeight };
            s.device->r.y = cy - 12;
            s.fx->visible = on && s.fxOn;
            s.fx->r = { s.mono->r.right() + 6, cy - FxWarning::kSize / 2, FxWarning::kSize, FxWarning::kSize };
            s.meter->visible = s.fader->visible = s.db->visible = on;
            s.meter->r = { levelX, y + 40, levelW, 10 };
            s.fader->r = { levelX, y + 49, levelW, 22 };
            s.db->r = { stripRight - 58, y + 36, 58, 33 };
            // switched off, the delay stays in sight only when there is one, before the device
            s.delay->visible = on || s.delay->ms > 0;
            s.delay->r = on ? Rect{ levelX + levelW + 11, y + 43, DelayPill::kWidth, DelayPill::kHeight }
                            : Rect{ s.device->r.x - 8 - DelayPill::kWidth, cy - DelayPill::kHeight / 2, DelayPill::kWidth, DelayPill::kHeight };
            y += h;
            mixer_->separators.push_back(y);
        }
        const float mixH = kLeftBottom - y - kSyncRowH;      // at least kMixMinH (static_assert above)
        mixLabel_->r = { kRight + 14, y, 120, mixH };
        const float mx = kRight + 14 + ui::TextWidth(mixLabel_->text, Font{}) + 10;
        masterMeter_->r = { mx, y + mixH / 2 - 5, stripRight - 58 - 10 - mx, 10 };
        limiter_->r = { stripRight - 58, y, 58, mixH };
        y += mixH;
        mixer_->separators.push_back(y);
        syncTop_ = y;
        syncLabel_->r = { kRight + 14, y, 200, kSyncRowH };
        measure_->r = { kRight + 14 + ui::TextWidth(syncLabel_->text, Font{}) + 10, y + 11, measure_->naturalWidth(), 24 };
        syncUnit_->r.y = y + 11;
        y += kSyncRowH;
        mixer_->r = { kRight, kTop, kRightW, y - kTop };

        const float barY = kBarY;
        start_->r = { kW - 16 - 148, barY, 148, 28 };
        const float helpW = help_->naturalWidth(), optionsW = options_->naturalWidth(), mvW = multiviewer_->naturalWidth();
        help_->r = { start_->r.x - 10 - helpW, barY, helpW, 28 };
        options_->r = { help_->r.x - 10 - optionsW, barY, optionsW, 28 };
        multiviewer_->r = { options_->r.x - 10 - mvW, barY, mvW, 28 };
        where_->r = { kLeft + 6, barY, multiviewer_->r.x - kLeft - 18, 28 };
        layoutSync();
        repaint();
    }
    void readSyncValue() {
        syncValue_ = _wtoi(syncField_->text().c_str());
        updateSync();
        saveSettings();
    }
    // Switching units keeps the same delay: 50 ms at 60 fps becomes 3 frames, and back.
    void changeSyncUnit(int unit) {
        if (unit == syncUnitShown_) return;     // the same unit picked again: nothing to convert
        syncUnitShown_ = unit;
        const double fps = syncFps();
        syncValue_ = unit == UnitFrames ? (int)std::lround(syncValue_ * fps / 1000.0)
                                        : (int)std::lround(syncValue_ * 1000.0 / fps);
        updateSync();
        saveSettings();
    }

    void loadSettings() {
        loading_ = true;
        bool migrated = false;
        name_->setText(IniGet(L"video", L"name", L"FluxOMT"));
        sourceId_ = UnescapeLegacy(IniGet(L"video", L"source", L""));
        displayFriendly_ = IniGet(L"video", L"displayFriendly", L"");
        res_->select(std::clamp(IniInt(L"video", L"resolution", 0), 0, (int)std::size(kRes) - 1));
        fps_->select(std::clamp(IniInt(L"video", L"fps", 0), 0, (int)std::size(kFps) - 1));
        // older versions stored a bitrate tier (Économique, Standard, Élevé, Maximum, Personnalisé)
        const int oldRate = IniInt(L"video", L"rate", 2);
        quality_->select(std::clamp(IniInt(L"video", L"quality", oldRate <= 1 ? oldRate + 1 : 3), 0, (int)std::size(kQualities) - 1));
        cursor_->set(IniInt(L"video", L"cursor", 1) != 0);
        overlay_->SetDevice(UnescapeLegacy(IniGet(L"video", L"overlay", L"")));
        overlay_->SetPlace(IniInt(L"video", L"overlayX", 7000) / 10000.0f, IniInt(L"video", L"overlayY", 6600) / 10000.0f,
                           IniInt(L"video", L"overlayW", 2700) / 10000.0f);
        overlay_->SetDelay(IniInt(L"video", L"overlayDelay", 0));
        fillSources();
        fillPipCameras();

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
            st.mono->on = IniInt(L"audio", L"mono" + n, 0) != 0;
            audio_.SetMono(i, st.mono->on);
            st.delay->ms = std::clamp(IniInt(L"audio", L"delay" + n, 0), 0, kMaxSyncMs);
            audio_.SetStripDelay(i, st.delay->ms);
            updateStripState(i);
        }
        // the picture's delay
        if (!IniGet(L"video", L"pictureDelay", L"").empty()) {
            syncUnit_->select(std::clamp(IniInt(L"video", L"pictureDelayUnit", UnitMs), 0, 1));
            syncValue_ = IniInt(L"video", L"pictureDelay", 0);
        } else {
            // Settings of an earlier version: one delay, of the picture or of the whole sound (and,
            // before that, "delay": the sound, in ms). A sound delay now goes to every strip.
            const int legacy = IniInt(L"audio", L"delay", 0);
            const int side = IniInt(L"audio", L"syncSide", legacy > 0 ? 2 : 0);      // 1 picture, 2 sound
            const int unit = std::clamp(IniInt(L"audio", L"syncUnit", UnitMs), 0, 1);
            const int value = IniInt(L"audio", L"syncValue", legacy);
            syncUnit_->select(unit);
            syncValue_ = side == 1 ? value : 0;
            if (side == 2 && value > 0) {
                const int ms = (int)std::lround(unit == UnitFrames ? value * 1000.0 / syncFps() : (double)value);
                for (int i = 0; i < kAudioStrips; i++) {
                    Strip& st = strip_[i];
                    if (st.devId == L"off") continue;       // nothing to delay on a strip that is off
                    st.delay->ms = std::clamp(st.delay->ms + ms, 0, kMaxSyncMs);
                    audio_.SetStripDelay(i, st.delay->ms);
                }
            }
            migrated = true;
        }
        syncUnitShown_ = syncUnit_->current;
        updateSync();
        loading_ = false;
        applyLiveState();
        if (migrated) saveSettings();       // written once in the new form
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
        IniSet(L"video", L"quality", std::to_wstring(quality_->current));
        IniSet(L"video", L"cursor", cursor_->on ? L"1" : L"0");
        IniSet(L"video", L"overlay", overlay_->Device());
        float ox, oy, ow;
        overlay_->Place(ox, oy, ow);
        IniSet(L"video", L"overlayX", std::to_wstring((int)std::lround(ox * 10000)));
        IniSet(L"video", L"overlayY", std::to_wstring((int)std::lround(oy * 10000)));
        IniSet(L"video", L"overlayW", std::to_wstring((int)std::lround(ow * 10000)));
        IniSet(L"video", L"overlayDelay", std::to_wstring(overlay_->Delay()));
        for (int i = 0; i < kAudioStrips; i++) {
            const Strip& st = strip_[i];
            const std::wstring n = std::to_wstring(i);
            IniSet(L"audio", L"device" + n, st.devId.empty() ? L"default" : st.devId);
            IniSet(L"audio", L"gain" + n, std::to_wstring((int)std::lround(FaderToDb(st.fader->value) * 10.0f)));
            IniSet(L"audio", L"mute" + n, st.mute->on ? L"1" : L"0");
            IniSet(L"audio", L"mono" + n, st.mono->on ? L"1" : L"0");
            IniSet(L"audio", L"delay" + n, std::to_wstring(st.delay->ms));
        }
        IniSet(L"video", L"pictureDelay", std::to_wstring(syncValue_));
        IniSet(L"video", L"pictureDelayUnit", std::to_wstring(syncUnit_->current));
    }

    // ---------------------------------------------------------------- lists

    bool sourceIsCamera() const { return sourceId_.rfind(L"camera|", 0) == 0; }

    // The cameras that can be laid over the screen ("Aucune" first).
    void fillPipCameras() {
        const auto snap = devices_.Get();
        const std::wstring chosen = overlay_->Device();
        pipCam_->clear();
        pipCam_->add(L"Aucune", L"");
        for (const auto& c : snap.cameras) pipCam_->add(c.name, c.id);
        int sel = pipCam_->find(chosen);
        if (sel < 0) {
            pipCam_->add(L"Caméra déconnectée", chosen);
            sel = (int)pipCam_->items.size() - 1;
        }
        pipCam_->select(sel);
    }
    // The overlay camera is open only while its picture is used: on air, or in the preview.
    void updateOverlayActive() {
        overlay_->SetActive(!sourceIsCamera() && !overlay_->Device().empty() && (live_ || preview_ != nullptr));
    }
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
        res_->enabled = !live_;
        cursor_->enabled = !live_ && !camera;
        pipCam_->enabled = !camera;     // laid over screens; it can change while on air
        updateOverlayActive();
        updateQualityLabels();          // another source: another native size
        repaint();
    }

    void refillDevices() {
        devicesPending_ = false;
        fillSources();
        for (int i = 0; i < kAudioStrips; i++) fillDevices(i);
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
        // The sound of one program, or of everything but one (the voice chat, so that nobody hears
        // themselves back): the programs that have sound, in two submenus.
        static const wchar_t* const kAppGroup = L"Une application";
        static const wchar_t* const kAllButGroup = L"Tout le son sauf";
        const bool apps = StripKind(i) == AudioKind::Output && AppAudioSupported();
        if (apps) {
            for (const auto& a : snap.apps) st.device->add(a.name, L"app:" + a.exe + L"|" + a.name, kAppGroup, L"Application — " + a.name);
            for (const auto& a : snap.apps) st.device->add(a.name, L"appx:" + a.exe + L"|" + a.name, kAllButGroup, L"Tout sauf — " + a.name);
        }
        int sel = st.device->find(st.devId);
        const bool app = st.devId.rfind(L"app:", 0) == 0, allBut = st.devId.rfind(L"appx:", 0) == 0;
        if (sel < 0 && (app || allBut)) {
            // the same program under another description (updated): found by its file name
            const std::wstring key = st.devId.substr(0, st.devId.find(L'|'));
            for (size_t k = 0; k < st.device->data.size() && sel < 0; k++)
                if (st.device->data[k].substr(0, st.device->data[k].find(L'|')) == key) sel = (int)k;
            if (sel < 0) {
                // chosen earlier, silent or not running now: kept, it is captured as soon as it plays
                const size_t bar = st.devId.find(L'|');
                const std::wstring name = bar == std::wstring::npos ? st.devId.substr(app ? 4 : 5) : st.devId.substr(bar + 1);
                st.device->add(name + L" (pas de son)", st.devId, apps ? (app ? kAppGroup : kAllButGroup) : L"",
                               (app ? L"Application — " : L"Tout sauf — ") + name);
                sel = (int)st.device->items.size() - 1;
            }
        }
        if (sel < 0) {
            st.device->add(L"Périphérique déconnecté", st.devId);
            sel = (int)st.device->items.size() - 1;
        }
        st.device->select(sel);
        updateEnhancements(i);
    }

    // The warning triangle of strip `i`: shown when Windows' audio enhancements or its spatial sound
    // process the sound of its device (a program's own sound, "app:", is not checked). The device
    // menu leaves it room.
    void updateEnhancements(int i) {
        Strip& st = strip_[i];
        const auto snap = devices_.Get();
        const int kind = (int)StripKind(i);
        st.enhanced = st.spatial = false;
        if (st.devId.empty()) { st.enhanced = snap.defaultEnhanced[kind]; st.spatial = kind == (int)AudioKind::Output && snap.defaultSpatial; }
        else for (const auto& d : snap.audio[kind]) if (d.id == st.devId) { st.enhanced = d.enhanced; st.spatial = d.spatial; }
        const bool on = st.enhanced || st.spatial;
        st.fx->accName = std::wstring(kStripNames[i]) + (st.enhanced && st.spatial ? L", effets audio et son spatial de Windows actifs"
                                                        : st.spatial ? L", son spatial de Windows actif" : L", effets audio de Windows actifs");
        if (on == st.fxOn) return;
        st.fxOn = on;
        st.device->maxText = on ? 130.0f : 160.0f;
        st.device->fit();
        layoutAudio();
    }
    void explainEnhancements(int i) {
        Strip& st = strip_[i];
        const std::wstring device = st.device->label();
        const bool fx = st.enhanced, spatial = st.spatial;
        std::wstring what, how;
        if (fx) {
            what += L"Windows applique les « améliorations audio » de son pilote (Realtek, Nahimic, Dolby, réduction de bruit…) "
                    L"au son de « " + device + L" » avant que FluxOMT ne le reçoive : les récepteurs l'entendent comme un MP3 très compressé.";
            how = L"« Améliorations audio » : Désactivé";
        }
        if (spatial) {
            what += std::wstring(fx ? L"\n\n" : L"") + L"Le son spatial (Windows Sonic, Dolby Atmos, DTS…) est actif sur « " + device +
                    L" » : le son est transformé pour un casque, et les récepteurs l'entendent déformé, comme dans une boîte.";
            how += std::wstring(fx ? L" et " : L"") + L"« Son spatial » : Désactivé";
        }
        const int choice = ui::Alert(this,
            fx && spatial ? L"Les effets audio et le son spatial de Windows sont actifs"
                          : spatial ? L"Le son spatial de Windows est actif" : L"Les effets audio de Windows sont actifs",
            what + L"\n\nFluxOMT peut les couper pour ce périphérique, comme dans Paramètres > Système > Son (" + how +
            L"). Ce réglage vaut aussi pour les autres applications.",
            { L"Plus tard", L"Paramètres du son", L"Tout couper" }, 2);
        if (choice == 1) ShellExecuteW(nullptr, L"open", L"ms-settings:sound", nullptr, nullptr, SW_SHOWNORMAL);
        if (choice != 2) return;
        // each one checked against what Windows reports afterwards; on a thread of its own, in the
        // multithreaded apartment: the spatial sound call waits on a cross-process operation,
        // which must not block this window's thread
        bool fxDone = !fx, spatialDone = !spatial;
        const AudioKind kind = StripKind(i);
        const std::wstring id = st.devId;
        std::thread([&] {
            const bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
            if (!fxDone) fxDone = DisableAudioEnhancements(kind, id);
            if (!spatialDone) spatialDone = DisableSpatialSound(id);
            if (com) CoUninitialize();
        }).join();
        devices_.RefreshSoon();         // the lists confirm it on their next pass
        if (fxDone && spatialDone) {
            st.enhanced = st.spatial = st.fxOn = false;
            st.device->maxText = 160.0f;
            st.device->fit();
            layoutAudio();
            return;
        }
        std::wstring left;
        if (!fxDone) left = L"« Améliorations audio »";
        if (!spatialDone) left += std::wstring(left.empty() ? L"" : L" et ") + L"« Son spatial »";
        if (ui::Alert(this, L"Windows n'a pas tout coupé",
                      L"Dans Paramètres > Système > Son, choisissez « " + device + L" », puis mettez " + left + L" sur Désactivé.",
                      { L"Annuler", L"Paramètres du son" }, 1) == 1)
            ShellExecuteW(nullptr, L"open", L"ms-settings:sound", nullptr, nullptr, SW_SHOWNORMAL);
    }

    void updateStripState(int i) {
        Strip& st = strip_[i];
        const bool enabled = st.devId != L"off";
        st.name->enabled = enabled;
        st.mute->enabled = enabled;
        st.mono->enabled = enabled;
        st.delay->enabled = enabled;
        st.fader->enabled = enabled;
        st.db->enabled = enabled;
        st.meter->active = enabled && !st.mute->on;
        layoutAudio();          // switched on or off: the strip takes two lines or one
    }

    // ---------------------------------------------------------------- frame rate

    double currentFps() const {
        const FpsOption& f = kFps[std::clamp(fps_->current, 0, (int)std::size(kFps) - 1)];
        return (double)f.n / f.d;
    }

    // ---------------------------------------------------------------- state

    // ---- notification area

    NOTIFYICONDATAW trayData(UINT flags) const {
        NOTIFYICONDATAW nid{ sizeof(nid) };
        nid.hWnd = hwnd();
        nid.uID = 1;
        nid.uFlags = flags;
        return nid;
    }
    void addTrayIcon() {
        NOTIFYICONDATAW nid = trayData(NIF_ICON | NIF_TIP | NIF_MESSAGE | NIF_SHOWTIP);
        nid.uCallbackMessage = kMsgTray;
        nid.hIcon = (HICON)LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1), IMAGE_ICON,
                                      GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR);
        wcscpy_s(nid.szTip, live_ ? L"FluxOMT — en direct" : L"FluxOMT — hors ligne");
        Shell_NotifyIconW(NIM_DELETE, &nid);
        const bool added = Shell_NotifyIconW(NIM_ADD, &nid) != FALSE;
        nid.uVersion = NOTIFYICON_VERSION_4;
        if (added) Shell_NotifyIconW(NIM_SETVERSION, &nid);
        if (nid.hIcon) DestroyIcon(nid.hIcon);
        // at sign-in the shell may not be ready yet: without the icon a hidden window is unreachable
        if (added) KillTimer(hwnd(), kTrayTimer); else setTimer(kTrayTimer, 2000);
    }
    void updateTrayTip() {
        NOTIFYICONDATAW nid = trayData(NIF_TIP | NIF_SHOWTIP);
        std::wstring tip = live_ ? L"FluxOMT — en direct" : L"FluxOMT — hors ligne";
        if (live_ && !address_.empty()) tip += L"\n" + address_;
        wcsncpy_s(nid.szTip, tip.c_str(), _TRUNCATE);
        Shell_NotifyIconW(NIM_MODIFY, &nid);
    }
    void removeTrayIcon() {
        NOTIFYICONDATAW nid = trayData(0);
        Shell_NotifyIconW(NIM_DELETE, &nid);
    }
    void trayEvent(UINT event, WPARAM anchor) {
        // A click arrives as mouse messages AND as NIN_SELECT: only the latter is acted on, or
        // the window would open and close again. The icon always opens the window.
        if (event == NIN_SELECT || event == NIN_KEYSELECT) { restoreFromTray(); return; }
        if (event != WM_CONTEXTMENU) return;
        HMENU menu = CreatePopupMenu();
        AppendMenuW(menu, MF_STRING, kTrayOpen, L"Ouvrir FluxOMT");
        AppendMenuW(menu, MF_STRING, kTrayMultiviewer, L"Ouvrir le Multiviewer");
        AppendMenuW(menu, MF_STRING | (ui::ModalDepth() ? MF_GRAYED : 0), kTrayStream, live_ ? L"Arrêter le flux" : L"Démarrer le flux");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING | (ui::ModalDepth() ? MF_GRAYED : 0), kTrayQuit, L"Quitter");
        SetMenuDefaultItem(menu, kTrayOpen, FALSE);
        SetForegroundWindow(hwnd());        // so that the menu closes when clicking elsewhere
        const UINT cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON | TPM_BOTTOMALIGN,
                                          GET_X_LPARAM(anchor), GET_Y_LPARAM(anchor), hwnd(), nullptr);
        DestroyMenu(menu);
        PostMessageW(hwnd(), WM_NULL, 0, 0);
        if (cmd == kTrayOpen) restoreFromTray();
        else if (cmd == kTrayMultiviewer) openMultiviewer();
        else if (cmd == kTrayStream) { if (live_) stopStream(); else startStream(); }
        else if (cmd == kTrayQuit) {
            if (live_) restoreFromTray();       // the confirmation needs the window
            close();
        }
    }

    // ---- launch with Windows

    static std::wstring ExePath() {
        std::wstring path(1024, L'\0');
        const DWORD n = GetModuleFileNameW(nullptr, path.data(), (DWORD)path.size());
        path.resize(n);
        return path;
    }
    static bool AutostartEnabled() {
        HKEY key = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_READ, &key) != ERROR_SUCCESS) return false;
        const bool present = RegQueryValueExW(key, L"FluxOMT", nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
        RegCloseKey(key);
        return present;
    }
    // The application folder may have moved since the option was switched on.
    static void RefreshAutostart() {
        HKEY key = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_READ, &key) != ERROR_SUCCESS) return;
        wchar_t stored[2048] = {};
        DWORD size = sizeof(stored) - sizeof(wchar_t), type = 0;
        const bool present = RegQueryValueExW(key, L"FluxOMT", nullptr, &type, reinterpret_cast<BYTE*>(stored), &size) == ERROR_SUCCESS && type == REG_SZ;
        RegCloseKey(key);
        if (present && _wcsicmp(stored, (L"\"" + ExePath() + L"\" --autorun").c_str()) != 0) SetAutostart(true);
    }
    static void SetAutostart(bool on) {
        HKEY key = nullptr;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) return;
        if (on) {
            const std::wstring command = L"\"" + ExePath() + L"\" --autorun";
            RegSetValueExW(key, L"FluxOMT", 0, REG_SZ, reinterpret_cast<const BYTE*>(command.c_str()), (DWORD)((command.size() + 1) * sizeof(wchar_t)));
        } else {
            RegDeleteValueW(key, L"FluxOMT");
        }
        RegCloseKey(key);
    }

    // ---- updates

    // A check the user asked for is answered at once, live or not: in the Options window when it
    // is still open, by an alert otherwise. An automatic one never interrupts: found while live,
    // the newer version is only said in the status line and in Options, never popped up later
    // (at the end of the stream, nobody would know where it came from).
    void updateChecked(UpdateResult result, bool manual) {
        const bool available = result == UpdateResult::Available;
        // a version the user chose to ignore is only mentioned when they ask
        if (available && !manual && updater_.info().version == Updater::Skipped()) return;
        if (available) { updateKnown_ = true; updateStatus(); }
        if (optionsCheck_) { optionsCheck_(result, manual); return; }
        if (available) {
            if (manual) offerUpdateNow(this);
            else { updatePending_ = true; offerUpdate(); }
        } else if (manual) {
            if (result == UpdateResult::UpToDate)
                ui::Alert(this, L"FluxOMT est à jour", L"Vous utilisez la version " FLUXOMT_VERSION_W L", la plus récente.", { L"OK" });
            else
                ui::Alert(this, L"La recherche de mise à jour a échoué", L"Vérifiez la connexion à Internet, puis réessayez.", { L"OK" });
        }
    }
    // An automatic find, shown when it disturbs nothing: not over another dialog, not behind a
    // hidden window. Live, it is not shown at all (see updateChecked).
    void offerUpdate() {
        if (!updatePending_) return;
        if (live_) { updatePending_ = false; return; }
        if (ui::ModalDepth() > 0 || !IsWindowVisible(hwnd()) || minimized()) return;
        updatePending_ = false;
        offerUpdateNow(this);
    }
    // The offer itself. True when the installer was started: FluxOMT is then closing.
    bool offerUpdateNow(ui::View* owner) {
        const UpdateInfo info = updater_.info();
        const bool started = OfferUpdate(owner, info, L"FluxOMT.exe",
                                         live_ ? L"Installer maintenant arrête le flux en cours, le temps de la mise à jour." : L"");
        if (!started && Updater::Skipped() == info.version) { updateKnown_ = false; updateStatus(); }
        if (started) { installing_ = true; close(); }      // the installer is running: make way
        return started;
    }

    void showOptions() {
        const float width = 480.0f, margin = 20.0f, rowH = 40.0f, panelW = width - 2 * margin;
        ui::View dlg(this, L"Options", width, 100, false);
        const float top = ui::View::kBar + 10;
        const wchar_t* texts[4] = { L"Lancer FluxOMT au démarrage de Windows",
                                    L"Démarrer réduit dans la zone de notification",
                                    L"Démarrer le flux automatiquement",
                                    L"Réduire la fenêtre dans la zone de notification" };
        ui::Panel* group = dlg.panel({ margin, top, panelW, rowH * 4 });
        for (int i = 1; i < 4; i++) group->separators.push_back(top + rowH * i);
        ui::Switch* sw[4] = {};
        ui::Label* lbl[4] = {};
        for (int i = 0; i < 4; i++) {
            const float indent = (i == 1 || i == 2) ? 16.0f : 0.0f;     // the two that depend on the first
            lbl[i] = dlg.label(texts[i], { margin + 14 + indent, top + rowH * i, panelW - 80 - indent, rowH });
            sw[i] = dlg.add(new ui::Switch);
            sw[i]->r = { margin + panelW - 10 - 34, top + rowH * i + 10, 34, 20 };
            sw[i]->accName = texts[i];
        }
        sw[0]->set(AutostartEnabled());
        sw[1]->set(IniInt(L"app", L"startMinimized", 1) != 0);
        sw[2]->set(IniInt(L"app", L"autoStream", 0) != 0);
        sw[3]->set(trayMinimize_);
        auto sync = [&] {
            for (int i = 1; i <= 2; i++) { sw[i]->enabled = sw[0]->on; lbl[i]->enabled = sw[0]->on; }
            dlg.repaint();
        };
        sw[0]->toggled = [&](bool on) { SetAutostart(on); sync(); };
        sw[1]->toggled = [](bool on) { IniSet(L"app", L"startMinimized", on ? L"1" : L"0"); };
        sw[2]->toggled = [](bool on) { IniSet(L"app", L"autoStream", on ? L"1" : L"0"); };
        sw[3]->toggled = [this](bool on) { trayMinimize_ = on; IniSet(L"app", L"trayMinimize", on ? L"1" : L"0"); };
        sync();
        float y = top + rowH * 4 + 14;

        // updates
        ui::Panel* updates = dlg.panel({ margin, y, panelW, rowH * 2 });
        updates->separators.push_back(y + rowH);
        const wchar_t* autoText = L"Rechercher les mises à jour automatiquement";
        dlg.label(autoText, { margin + 14, y, panelW - 80, rowH });
        auto* autoCheck = dlg.add(new ui::Switch);
        autoCheck->r = { margin + panelW - 10 - 34, y + 10, 34, 20 };
        autoCheck->accName = autoText;
        autoCheck->set(Updater::AutomaticCheck());
        autoCheck->toggled = [](bool on) { Updater::SetAutomaticCheck(on); };
        // The check is answered in this row, without closing the window: "searching", then "up to
        // date", "failed" or the newer version (offered at once, and installable from here).
        ui::Label* version = dlg.label(L"", { margin + 14, y + rowH, 200, rowH }, Font{ 13.0f, Weight::Regular, true }, true);
        version->accName = L"Mise à jour";
        auto* checkNow = dlg.add(new ui::Button);
        const float rowY = y + rowH;
        auto showRow = [&, version, checkNow, rowY](const std::wstring& state, const wchar_t* button, bool enabled) {
            version->text = state;
            checkNow->text = button;
            checkNow->accName = button;
            checkNow->enabled = enabled;
            const float w = checkNow->naturalWidth();
            checkNow->r = { margin + panelW - 10 - w, rowY + 8, w, 24 };
            version->r.w = checkNow->r.x - 10 - version->r.x;
            dlg.repaint();
        };
        auto showKnown = [&, showRow] {
            showRow(L"FluxOMT " + updater_.info().version + L" est disponible", L"Installer…", true);
        };
        auto showIdle = [&, showRow] {
            if (updateKnown_) showKnown();
            else if (updater_.busy()) showRow(L"Version " FLUXOMT_VERSION_W L" · recherche…", L"Rechercher maintenant", false);
            else showRow(L"Version " FLUXOMT_VERSION_W, L"Rechercher maintenant", true);
        };
        checkNow->clicked = [&, showRow] {
            if (updateKnown_) {
                if (offerUpdateNow(&dlg)) dlg.endModal(0);      // the installer runs: FluxOMT closes
                else showIdle();                                // later, or this version skipped
                return;
            }
            showRow(L"Version " FLUXOMT_VERSION_W L" · recherche…", L"Rechercher maintenant", false);
            updater_.check(hwnd(), kMsgUpdate, true);
        };
        optionsCheck_ = [&, showRow](UpdateResult result, bool manual) {
            if (result == UpdateResult::Available) {
                showKnown();
                if (manual && offerUpdateNow(&dlg)) { dlg.endModal(0); return; }
                showIdle();
            } else if (!manual) {
                showIdle();
            } else if (result == UpdateResult::UpToDate) {
                showRow(L"Version " FLUXOMT_VERSION_W L" · à jour", L"Rechercher maintenant", true);
            } else {
                showRow(L"Recherche impossible : vérifiez la connexion", L"Réessayer", true);
            }
        };
        showIdle();
        y += rowH * 2 + 14;

        // network card
        dlg.panel({ margin, y, panelW, rowH });
        dlg.label(L"Carte réseau", { margin + 14, y, 140, rowH });
        auto* nic = dlg.add(new ui::PopUp);
        nic->accName = L"Carte réseau du flux";
        nic->right = margin + panelW - 10;
        nic->maxText = 260;
        nic->r = { nic->right - 60, y + 8, 60, 24 };
        nic->add(L"Toutes les cartes", L"");
        const std::wstring chosen = ChosenAdapter();
        int current = 0;
        for (const NetAdapter& a : EnumerateAdapters()) {
            nic->add(a.name + L"  —  " + a.address, a.id);
            if (_wcsicmp(a.id.c_str(), chosen.c_str()) == 0) current = (int)nic->items.size() - 1;
        }
        if (!chosen.empty() && current == 0) {         // chosen earlier, not here now
            nic->add(L"Carte absente (toutes utilisées)", chosen);
            current = (int)nic->items.size() - 1;
        }
        nic->select(current);
        nic->activated = [this, nic](int i) {
            IniSet(L"network", L"interface", nic->data[i]);
            ApplyAdapter();
        };
        y += rowH + 18;

        auto* done = dlg.add(new ui::Button);
        done->text = L"OK";
        done->accName = L"OK";
        done->kind = ui::Button::Primary;
        done->r = { width - margin - 90, y, 90, 28 };
        done->clicked = [&dlg] { dlg.endModal(0); };
        dlg.defaultAction = done->clicked;
        dlg.resize(width, y + 28 + 18);
        dlg.setFocus(done, false);
        dlg.runModal();
        optionsCheck_ = nullptr;        // a check still running answers by an alert from now on
    }

    // ---- multiviewer

    // Brings the Multiviewer forward if it runs, starts it otherwise (it is installed beside FluxOMT).
    void openMultiviewer() {
        if (HWND other = FindWindowW(L"FluxOMTMultiviewer", nullptr)) {
            if (IsIconic(other)) ShowWindow(other, SW_RESTORE);
            SetForegroundWindow(other);
            return;
        }
        const std::wstring exe = AppDir() + L"\\FluxOMTMultiviewer.exe";
        STARTUPINFOW si{ sizeof(si) };
        PROCESS_INFORMATION pi{};
        std::wstring command = L"\"" + exe + L"\"";
        if (CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, AppDir().c_str(), &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            return;
        }
        ui::Alert(this, L"FluxOMT Multiviewer est introuvable",
                  L"FluxOMTMultiviewer.exe doit se trouver dans le même dossier que FluxOMT. Réinstallez FluxOMT pour le retrouver.", { L"OK" });
    }

    // ---- preview

    PreviewSettings previewSettings() {
        PreviewSettings p;
        p.camera = sourceIsCamera();
        p.id = sourceValue();
        const ResOption& res = kRes[std::clamp(res_->current, 0, (int)std::size(kRes) - 1)];
        p.outW = res.w; p.outH = res.h;
        p.cursor = cursor_->on && !p.camera;
        p.live = live_ && p.camera ? &video_ : nullptr;
        p.overlay = p.camera ? nullptr : overlay_.get();
        std::wstring size;
        if (res.w) size = std::to_wstring(res.w) + L" × " + std::to_wstring(res.h);
        else if (!p.camera) {
            for (const auto& d : displays_) if (d.deviceName == p.id) size = std::to_wstring(d.width) + L" × " + std::to_wstring(d.height);
        } else size = L"taille de la caméra";
        const FpsOption& fps = kFps[std::clamp(fps_->current, 0, (int)std::size(kFps) - 1)];
        p.caption = (live_ ? L"Envoyé : " : L"Sera envoyé : ") + size + L"  ·  " + fps.label + L" images/s";
        return p;
    }
    void showPreview() {
        if (sourceId_.empty()) return;
        if (!preview_) {
            preview_ = std::make_unique<PreviewWindow>(this, [this] { PostMessageW(hwnd(), kMsgPreviewClosed, 0, 0); });
            preview_->placed = [this] { saveSettings(); };      // the overlay camera was moved
            preview_->placeBeside(this);
            preview_->show(SW_SHOWNOACTIVATE);
        }
        video_.WantThumbnails(true);
        updateOverlayActive();
        preview_->configure(previewSettings());
        eye_->on = true;
        eye_->repaint();
    }
    void refreshPreview() {
        updateQualityLabels();          // the size or the rate changed: so did the data rates
        if (preview_) preview_->configure(previewSettings());
    }

    // The qualities with the data rate each would take at the chosen size and frame rate.
    void updateQualityLabels() {
        if (!quality_ || !res_ || !fps_) return;
        const ResOption& res = kRes[std::clamp(res_->current, 0, (int)std::size(kRes) - 1)];
        int w = res.w, h = res.h;
        if (!w) {
            // "Native": the display as it is; a camera is counted as 1920 x 1080
            w = 1920; h = 1080;
            if (!sourceIsCamera())
                for (const auto& d : displays_) if (d.deviceName == sourceValue()) { w = d.width; h = d.height; }
        }
        const FpsOption& f = kFps[std::clamp(fps_->current, 0, (int)std::size(kFps) - 1)];
        const double fps = (double)f.n / f.d;
        const std::wstring low = RoundMbps(EstimatedMbps(w, h, fps, 0)), high = RoundMbps(EstimatedMbps(w, h, fps, 2));
        quality_->items[0] = std::wstring(kQualities[0]) + L"  ·  " + low + L" à " + high + L" Mb/s";
        for (int level = 0; level < 3; level++)
            quality_->items[level + 1] = std::wstring(kQualities[level + 1]) + L"  ·  ≈ " + RoundMbps(EstimatedMbps(w, h, fps, level)) + L" Mb/s";
        quality_->fit();
        repaint();
    }
    void closePreview() {
        if (!preview_) return;
        preview_.reset();
        video_.WantThumbnails(false);
        updateOverlayActive();
        eye_->on = false;
        eye_->repaint();
    }

    void applyLiveState() {
        name_->enabled = !live_;
        for (ui::PopUp* p : { source_, fps_, quality_ }) p->enabled = !live_;
        updateSourceState();
        start_->text = live_ ? L"Arrêter le flux" : L"Démarrer le flux";
        start_->kind = live_ ? ui::Button::Destructive : ui::Button::Primary;
        for (ui::Label* l : stat_) {
            if (!live_) l->text = L"—";
            l->secondary = !live_;
        }
        if (focused() && !focused()->enabled) setFocus(nullptr);
        refreshPreview();       // a camera passes from the preview to the stream and back
        updateTrayTip();
        updateStatus();
        repaint();
    }

    // The state beside "État du flux", and the stream's full name at the bottom left.
    void updateStatus() {
        const std::wstring before = status_->head + status_->tail, whereBefore = where_->text;
        status_->live = live_;
        status_->warning = false;
        if (!live_) {
            // a newer version found without interrupting anyone: said here, installed from Options
            status_->head = updateKnown_ ? L"Hors ligne · " : L"Hors ligne";
            status_->tail = updateKnown_ ? L"mise à jour " + updater_.info().version + L" dans Options" : L"";
        } else {
            const int64_t sec = (QpcNow() - liveSince_) / QpcFreq();
            // when the source is not delivering, why; else when pictures cannot all be sent (a
            // receiver's connection full: the network is saturated, the application is fine)
            std::wstring why = captureProblem();
            if (why.empty() && QpcNow() < saturatedUntil_) why = L"réseau saturé";
            wchar_t buf[64];
            swprintf_s(buf, L"En direct · %02lld:%02lld:%02lld%s", sec / 3600, (sec / 60) % 60, sec % 60, why.empty() ? L"" : L" · ");
            status_->head = buf;
            status_->warning = !why.empty();
            status_->tail = why;
        }
        // offline, the name receivers will list it under, as libomt makes it ("PC-ELEMENT (FluxOMT)")
        where_->text = live_ && !address_.empty() ? address_ : ComputerName() + L" (" + Trim(name_->text()) + L")";
        if (status_->head + status_->tail != before) status_->repaint();
        if (where_->text != whereBefore) where_->repaint();
    }

    // A laptop with two graphics cards refuses to capture its screen through the one that does
    // not drive it. Windows' setting for FluxOMT is put on the right one, and FluxOMT starts again
    // (the setting only counts from the start), live again if it was. Once only: if the setting
    // was already right, the problem is told instead.
    void fixGraphicsCard() {
        // seen during a measurement: done once its window is closed, the stream it started stopped
        if (!crossGpuSeen_ || g_restart || ui::ModalDepth() > 0) return;
        crossGpuSeen_ = false;
        if (sourceIsCamera() || !FixGpuPreference(sourceValue())) return;
        const std::wstring card = DisplayCardName(sourceValue());
        ui::Alert(this, L"FluxOMT va redémarrer",
                  L"Cet écran est affiché par la carte graphique « " + (card.empty() ? std::wstring(L"de l'écran") : card) +
                  L" », et Windows refuse qu'une autre carte le capture. FluxOMT redémarre pour l'utiliser" +
                  (live_ ? L", puis reprend la diffusion." : L"."), { L"Redémarrer" });
        g_restart = true;
        g_restartArgs = std::wstring(live_ ? L" --start" : L"") + (showInCapture_ ? L" --show-in-capture" : L"");
        if (live_) stopStream();
        close();
    }

    // Why the source delivers no picture, in words; empty when it does.
    std::wstring captureProblem() const {
        const std::wstring error = video_.CaptureError();
        if (error.empty()) return {};
        return error == L"display" ? L"écran introuvable"
            : error == L"gpu" ? L"carte graphique indisponible"
            : error == L"cross-gpu" ? L"capture refusée : FluxOMT tourne sur une carte graphique qui n'affiche pas cet écran"
            : error == L"format" ? L"taille d'image non prise en charge par le codec"
            : error == L"silent" ? L"la source n'envoie plus d'images"
            : (error.find(L"800705AA") != std::wstring::npos || error.find(L"80070005") != std::wstring::npos)
                ? L"source déjà utilisée par une autre application"
            : error.find(L"périphérique absent") != std::wstring::npos ? L"périphérique vidéo débranché"
            : L"source indisponible";
    }

    void updateMeters() {
        // nobody is looking: no meters, a slow timer, no periodic refresh of the device lists
        const bool shown = !minimized() && IsWindowVisible(hwnd());
        if (shown != metersShown_) {
            metersShown_ = shown;
            setTimer(kMeterTimer, shown ? 33 : 1000);
            devices_.SetIdle(!shown);
        }
        if (!shown) return;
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
        // FluxOMT's libomt adds to the video statistics: the receivers, not the connections (each
        // receiver opens a video and an audio connection) in Reserved1, those in preview in
        // Reserved2, and in Reserved3 the bytes sent to other computers. The data rate shown is
        // that one, what crosses the network card: a receiver on this PC costs the network nothing.
        OMTStatistics vs{};
        omt_send_getvideostatistics(sender_, &vs);
        const uint64_t frames = video_.stats.framesSent.load(), bytes = (uint64_t)std::max<int64_t>(0, vs.Reserved3);
        // a counter that went back (another sender) gives no rate for this once, not a huge one
        const double fps = frames >= lastFrames_ ? (frames - lastFrames_) / dt : 0.0;
        const double mbps = bytes >= lastBytes_ ? (bytes - lastBytes_) * 8.0 / dt / 1'000'000.0 : 0.0;
        lastFrames_ = frames; lastBytes_ = bytes; lastStatsAt_ = now;
        const int connections = omt_send_connections(sender_);
        const int receivers = vs.Reserved1 > 0 ? (int)vs.Reserved1 : (connections + 1) / 2;
        // Reserved4: pictures not sent because a receiver's connection was still full. Saturated
        // when that is 3 pictures and 3 % at least of what all the receivers were due since the
        // last look, said for three seconds.
        const int64_t drops = std::max<int64_t>(0, vs.Reserved4);
        const double due = fps * dt * std::max(1, receivers);
        if (drops - lastSendDrops_ >= 3 && drops - lastSendDrops_ >= due * 0.03) saturatedUntil_ = now + 3 * QpcFreq();
        lastSendDrops_ = drops;
        const int previews = (int)std::clamp<int64_t>(vs.Reserved2, 0, receivers);
        const int w = video_.stats.width.load(), h = video_.stats.height.load();
        // Nobody connected: nothing is encoded nor sent (FluxOMT waits for a receiver), and the
        // cells say so rather than showing a dash.
        const bool waiting = connections <= 0;
        const std::wstring values[6] = {
            waiting ? L"en pause" : Fr(fps, 2),
            waiting ? L"0 Mb/s" : Fr(mbps, 0) + L" Mb/s",
            waiting ? L"en pause" : Fr(video_.stats.encodeMicros.load() / 1000.0, 1) + L" ms",
            waiting ? L"aucun" : std::to_wstring(receivers) + (previews > 0 ? L" · " + std::to_wstring(previews) + L" en aperçu" : L""),
            std::to_wstring(video_.stats.framesDropped.load() + video_.stats.ticksLate.load()),
            w > 0 ? std::to_wstring(w) + L" × " + std::to_wstring(h) : L"—",
        };
        for (int i = 0; i < 6; i++) {
            const bool grey = waiting && i < 4;         // a state, not a measure
            if (stat_[i]->text != values[i] || stat_[i]->secondary != grey) {
                stat_[i]->text = values[i];
                stat_[i]->secondary = grey;
                stat_[i]->repaint();
            }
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

    // How many full-quality streams a network card carries, for the usual computer sizes at 60
    // frames/s: from the same estimate as the "Qualité" line, with a quarter kept in reserve
    // (each picture leaves in one burst, and the network carries other things too).
    void showNetworkHelp() {
        const float width = 450.0f, margin = 24.0f, textW = width - 2 * margin;
        ui::View dlg(this, L"Capacité du réseau", width, 100, false);
        float y = kBar + 6;
        dlg.label(L"Combien de flux passent sur votre réseau", { margin, y, textW, 24 }, Font{ 17.0f, Weight::Semibold });
        y += 26;
        dlg.label(L"Qualité Standard · 60 images par seconde · un flux par récepteur", { margin, y, textW, 18 }, Font{ 12.0f }, true);
        y += 30;

        // one number per cell: the full-quality streams at 60 frames/s, Standard quality
        const double links[3] = { 1000, 2500, 5000 };
        const wchar_t* linkNames[3] = { L"1 Gb/s", L"2,5 Gb/s", L"5 Gb/s" };
        struct Size { const wchar_t* label; const wchar_t* tag; int w, h; };
        const Size sizes[3] = { { L"1920 × 1080", L"Full HD", 1920, 1080 }, { L"2560 × 1440", L"QHD", 2560, 1440 },
                                { L"3840 × 2160", L"4K", 3840, 2160 } };
        const float headH = 30.0f, rowH = 40.0f, firstW = 160.0f, colW = (textW - firstW) / 3;
        ui::Panel* table = dlg.panel({ margin, y, textW, headH + rowH * 3 });
        for (int i = 0; i < 3; i++) table->separators.push_back(y + headH + rowH * i);
        for (int c = 0; c < 3; c++)
            dlg.label(linkNames[c], { margin + firstW + colW * c, y, colW, headH }, Font{ 12.0f, Weight::Semibold }, true, ui::Align::Center);
        auto streams = [](double link, double mbps) { return (int)std::floor(link * 0.75 / std::max(1.0, mbps)); };
        for (int r = 0; r < 3; r++) {
            const float ry = y + headH + rowH * r;
            const Font name{ 14.0f, Weight::Medium, true };
            dlg.label(sizes[r].label, { margin + 14, ry, 100, rowH }, name);
            dlg.label(sizes[r].tag, { margin + 14 + ui::TextWidth(sizes[r].label, name) + 6, ry, 60, rowH }, Font{ 12.0f }, true);
            for (int c = 0; c < 3; c++) {
                const int n = streams(links[c], EstimatedMbps(sizes[r].w, sizes[r].h, 60.0, 1));
                ui::Label* l = dlg.label(std::to_wstring(n), { margin + firstW + colW * c, ry, colW, rowH },
                                         Font{ 18.0f, Weight::Semibold, true }, false, ui::Align::Center);
                l->accName = std::wstring(sizes[r].label) + L", " + linkNames[c] + L", flux";
            }
        }
        y += headH + rowH * 3 + 18;

        // how to adapt it: two rules, and the Multiviewer
        const float ruleH = 34.0f;
        const wchar_t* rules[3][2] = {
            { L"En 30 images par seconde", L"2 × plus de flux" },
            { L"En qualité Haute", L"environ 1,5 × moins" },
            { L"Multiviewer en aperçu", L"16 vignettes, même en 1 Gb/s" },
        };
        ui::Panel* adapt = dlg.panel({ margin, y, textW, ruleH * 3 });
        for (int i = 1; i < 3; i++) adapt->separators.push_back(y + ruleH * i);
        for (int i = 0; i < 3; i++) {
            const float ry = y + ruleH * i;
            dlg.label(rules[i][0], { margin + 14, ry, 200, ruleH });
            ui::Label* v = dlg.label(rules[i][1], { margin + 200, ry, textW - 214, ruleH }, Font{ 13.0f, Weight::Semibold }, false, ui::Align::Right);
            v->accName = rules[i][0];
        }
        y += ruleH * 3 + 14;

        auto* note = dlg.add(new Paragraph);
        note->markup = L"Chaque récepteur reçoit sa propre copie ; un récepteur sur ce PC ne passe pas par le réseau. "
                       L"Image typique (jeu, caméra), un quart de marge gardé. Wi-Fi déconseillé.";
        note->accName = ui::StripMarkup(note->markup);
        note->font = Font{ 12.0f };
        note->secondary = true;
        const float noteH = ui::RichHeight(note->markup, note->font, textW);
        note->r = { margin, y, textW, noteH };
        y += noteH + 18;

        auto* close = dlg.add(new ui::Button);
        close->text = L"Fermer";
        close->accName = close->text;
        close->kind = ui::Button::Primary;
        close->r = { width - margin - 90, y, 90, 28 };
        close->clicked = [&dlg] { dlg.endModal(0); };
        dlg.defaultAction = close->clicked;
        dlg.resize(width, y + 28 + 18);
        dlg.setFocus(close, false);
        dlg.runModal();
    }

    void showReceiveDialog() {
        const float width = 580.0f, margin = 24.0f, textW = width - 2 * margin;
        const std::wstring paragraphs[] = {
            L"<b>Recevoir ce flux</b>",
            L"<b>vMix</b> (29 ou plus) : Add Input › NDI / OMT / Desktop Capture › la source.\n"
            L"<b>OBS</b> (31 ou plus) : plugin OMT (ci-dessous), puis Sources › <b>+</b> › OMT Source.",
            L"<b>Envoyer en OMT</b> — pour le Multiviewer, ou un autre PC",
            L"<b>vMix</b> : Settings › Outputs / NDI / OMT / SRT › bouton OMT d'Output 1.\n"
            L"<b>OBS</b> : plugin OMT, puis Outils › OMT Output Settings › Output Enabled. "
            L"Le son envoyé est celui de la piste 1 (Propriétés audio avancées).",
        };
        const float gaps[] = { 0, 4, 14, 4 };

        ui::View dlg(this, L"OBS et vMix", width, 100, false);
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
                status->markup = L"OBS Studio n'a pas été trouvé sur ce PC. Le plugin peut quand même être préinstallé.";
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
    bool crossGpuSeen_ = false;             // the capture was refused for the graphics card (fixGraphicsCard)
    bool offerPending_ = false, startPending_ = false;
    bool metersShown_ = true;
    Updater updater_;
    bool updatePending_ = false;    // an automatic find, to offer at the next quiet moment
    bool devicesPending_ = false;   // the device lists changed while a menu was open: refill once it closes
    bool updateKnown_ = false;      // a newer version is known (and not skipped): said in the status line and Options
    bool installing_ = false;       // the installer was started: closing, without asking
    std::function<void(UpdateResult, bool)> optionsCheck_;     // set while Options is open: the answer goes there
    bool trayMinimize_ = IniInt(L"app", L"trayMinimize", 1) != 0;
    const UINT taskbarCreated_ = RegisterWindowMessageW(L"TaskbarCreated");
    ui::Button* options_ = nullptr;
    EyeButton* eye_ = nullptr;
    ui::Button* multiviewer_ = nullptr;
    std::unique_ptr<PreviewWindow> preview_;
    DeviceCache devices_;

    ui::TextField* name_ = nullptr;
    ui::PopUp*  source_ = nullptr;
    ui::PopUp*  res_ = nullptr;
    ui::PopUp*  fps_ = nullptr;
    ui::PopUp*  quality_ = nullptr;
    ui::PopUp*  pipCam_ = nullptr;
    std::shared_ptr<OverlayCamera> overlay_ = std::make_shared<OverlayCamera>();
    ui::PopUp*  syncUnit_ = nullptr;
    int syncUnitShown_ = UnitMs;            // the unit syncValue_ is expressed in
    ui::TextField* syncField_ = nullptr;
    ui::Label*  syncLabel_ = nullptr;
    ui::Label*  syncHint_ = nullptr;
    int syncValue_ = 0;
    ui::Switch* cursor_ = nullptr;
    ui::Button* start_ = nullptr;
    ui::Button* measure_ = nullptr;
    struct SyncDialog;
    void showSyncDialog();
    ui::Button* help_ = nullptr;
    ui::Label*  stat_[6] = {};
    ui::Panel*  mixer_ = nullptr;
    ui::Label*  mixLabel_ = nullptr;
    float       syncTop_ = 0;           // the top of the picture's delay line (layoutAudio)
    Status*     status_ = nullptr;
    ui::Label*  where_ = nullptr;
    Strip       strip_[kAudioStrips];
    Meter*      masterMeter_ = nullptr;
    ui::Label*  limiter_ = nullptr;

    std::vector<DisplayInfo> displays_;
    std::wstring sourceId_;             // "screen|<display>" or "camera|<device>"
    std::wstring displayFriendly_;      // the monitor's name, to find it again after a renumbering
    bool loading_ = false;

    AudioEngine audio_;
    VideoEngine video_;
    omt_send_t* sender_ = nullptr;
    int64_t streamOrigin_ = 0;          // the stream's clock origin, on the QPC clock
    bool live_ = false;
    std::wstring address_;
    int64_t liveSince_ = 0, lastMeterAt_ = 0, lastStatsAt_ = 0;
    float limiterDb_ = 0.0f;
    uint64_t lastFrames_ = 0, lastBytes_ = 0;
    int64_t  lastSendDrops_ = 0, saturatedUntil_ = 0;   // pictures a full connection kept from being sent
};

// ------------------------------------------------------------------ synchronisation check

// "Vérifier la synchro": measures how far apart picture and sound leave in the stream, with a
// test pattern (the screen and the PC's sound) or hand claps (a camera and the microphone
// chosen), then proposes the delays that bring them together. (A camera filming the pattern was
// tried for the microphones: they hear the beeps through the loudspeakers, whose own lateness
// was then counted as theirs.)
struct MainView::SyncDialog : ui::View {
    MainView* m;
    enum class Job { None, Screen, CameraClaps } job = Job::None;
    enum class Step { Idle, Warming, Running, Settling } step = Step::Idle;
    int64_t stepAt = 0;
    bool startedStream = false, external = false, region = false;
    std::shared_ptr<SyncProbe> probe;
    std::unique_ptr<Mire> mire;
    int pcStrip = -1;
    std::wstring pcRestore;                 // the strip's own setting, while it captures the pattern's beeps
    std::vector<int> mics;                  // the input strips in use, as listed in the menu
    // results
    bool haveScreen = false, haveCam = false;
    double dPc = 0;                         // ms: positive, the sound comes later
    double dMic = 0;                        // ms: the microphone after the camera
    int micStrip = -1;                      // the microphone measured
    bool cameraIsSource = false, overlay = false;
    // proposal
    bool proposal = false;
    int pS = 0, pStrip[kAudioStrips] = {};

    ui::Button* screenGo = nullptr;
    ui::Button* camGo = nullptr;
    ui::PopUp* micPick = nullptr;
    Paragraph* screenText = nullptr;
    Paragraph* camText = nullptr;
    Paragraph* summary = nullptr;
    ui::Button* apply = nullptr;
    ui::Button* close = nullptr;
    static constexpr float kW = 560.0f, kMargin = 20.0f;

    explicit SyncDialog(MainView* owner) : ui::View(owner, L"Vérifier la synchro", kW, 100, false), m(owner) {
        const float pw = kW - 2 * kMargin, row = 40.0f;
        float y = kBar + 6;

        // ---- screen and the PC's sound
        panel({ kMargin, y, pw, row + 52 })->separators.push_back(y + row);
        label(L"Écran et son du PC", { kMargin + 14, y, 300, row }, Font{ 13.0f, Weight::Semibold });
        screenGo = add(new ui::Button);
        screenGo->text = L"Mesurer";
        screenGo->accName = L"Mesurer l'écran et le son du PC";
        screenGo->r = { kMargin + pw - 10 - 96, y + 8, 96, 24 };
        screenGo->clicked = [this] { begin(Job::Screen); };
        screenText = add(new Paragraph);
        screenText->secondary = true;
        screenText->font = Font{ 12.0f };
        screenText->r = { kMargin + 14, y + row + 6, pw - 28, 40 };
        y += row + 52 + 14;

        // ---- a camera and its microphone
        panel({ kMargin, y, pw, row * 2 + 60 });
        label(L"Caméra et micro", { kMargin + 14, y, 300, row }, Font{ 13.0f, Weight::Semibold });
        camGo = add(new ui::Button);
        camGo->text = L"Mesurer";
        camGo->accName = L"Mesurer la caméra et le micro";
        camGo->r = { kMargin + pw - 10 - 96, y + 8, 96, 24 };
        camGo->clicked = [this] { begin(Job::CameraClaps); };
        label(L"Micro", { kMargin + 14, y + row, 200, row });
        micPick = add(new ui::PopUp);
        micPick->right = kMargin + pw - 10; micPick->maxText = 300;
        micPick->r = { micPick->right - 60, y + row + 8, 60, 24 };
        micPick->accName = L"Micro de la caméra";
        camText = add(new Paragraph);
        camText->secondary = true;
        camText->font = Font{ 12.0f };
        camText->r = { kMargin + 14, y + row * 2 + 6, pw - 28, 48 };
        y += row * 2 + 60 + 14;

        // ---- what to change
        summary = add(new Paragraph);
        summary->font = Font{ 12.5f };
        summary->r = { kMargin + 6, y, pw - 12, 64 };
        y += 64 + 10;
        apply = add(new ui::Button);
        apply->text = L"Appliquer";
        apply->accName = apply->text;
        apply->kind = ui::Button::Primary;
        apply->r = { kW - kMargin - 110, y, 110, 28 };
        apply->clicked = [this] { applyProposal(); };
        close = add(new ui::Button);
        close->text = L"Fermer";
        close->accName = close->text;
        close->r = { apply->r.x - 10 - 90, y, 90, 28 };
        close->clicked = [this] { endModal(0); };
        resize(kW, y + 28 + 20);
        canClose = [this] { stop(); return true; };
        refresh();
        setTimer(1, 100);
    }

    // which strips and cameras there are, and what can be measured
    void refresh() {
        cameraIsSource = m->sourceIsCamera();
        overlay = !cameraIsSource && !m->overlay_->Device().empty();
        pcStrip = -1;
        for (int i = 0; i < kAudioStrips; i++)
            if (StripKind(i) == AudioKind::Output && m->strip_[i].devId != L"off" && pcStrip < 0) pcStrip = i;
        const int previous = micPick->current >= 0 && micPick->current < (int)mics.size() ? mics[micPick->current] : -1;
        mics.clear();
        micPick->clear();
        for (int pass = 0; pass < 2; pass++)            // the microphones not cut first (a cut one can still be measured)
            for (int i = 0; i < kAudioStrips; i++) {
                if (StripKind(i) != AudioKind::Input || m->strip_[i].devId == L"off" || m->strip_[i].mute->on != (pass == 1)) continue;
                mics.push_back(i);
                micPick->add(std::wstring(kStripNames[i]) + L" — " + m->strip_[i].device->label() + (pass ? L" (coupé)" : L""));
            }
        if (!micPick->items.empty()) {
            int sel = 0;
            for (size_t k = 0; k < mics.size(); k++) if (mics[k] == previous) sel = (int)k;
            micPick->select(sel);
        }
        const bool busy = step != Step::Idle;
        screenGo->enabled = !busy && !cameraIsSource && pcStrip >= 0;
        camGo->enabled = !busy && (cameraIsSource || overlay) && !mics.empty();
        micPick->enabled = camGo->enabled;
        if (!busy && !haveScreen && screenText->markup.empty())
            screenText->markup = cameraIsSource ? L"La source est une caméra : mesurez plutôt la caméra et son micro."
                : pcStrip < 0 ? L"Aucune piste « Son du PC » n'est active."
                : L"Une mire clignote et bipe 10 fois sur l'écran diffusé, pendant une quinzaine de secondes.";
        if (!busy && !haveCam && camText->markup.empty())
            camText->markup = !(cameraIsSource || overlay) ? L"Aucune caméra : choisissez une source caméra ou une caméra incrustée."
                : mics.empty() ? L"Aucune piste de micro n'est active."
                : L"Claps : 8 claps, un par seconde, mains bien visibles et jointes un instant après chaque clap.";
        updateSummary();
        repaint();
    }

    void begin(Job j) {
        if (step != Step::Idle) return;
        job = j;
        micStrip = (j != Job::Screen && micPick->current >= 0 && micPick->current < (int)mics.size()) ? mics[micPick->current] : -1;
        if (j != Job::Screen && micStrip < 0) return;
        Paragraph* text = j == Job::Screen ? screenText : camText;
        startedStream = false;
        if (!m->live_) {
            m->startStream();
            if (!m->live_) { text->markup = L"Le flux n'a pas pu démarrer : la mesure en a besoin."; repaint(); return; }
            startedStream = true;
        }
        // the beeps of the pattern must reach the strip: one that captures another program
        // captures FluxOMT for the time of the measurement
        pcRestore.clear();
        // FLUXOMT_SYNC_EXTERNAL (development): no pattern of ours; something else on the screen
        // flashes and beeps (a test tool, the Multiviewer playing a test source)
        wchar_t ext[8] = {};
        external = j == Job::Screen && GetEnvironmentVariableW(L"FLUXOMT_SYNC_EXTERNAL", ext, 8) > 0;
        if (j == Job::Screen && !external && m->strip_[pcStrip].devId.rfind(L"app:", 0) == 0) {
            pcRestore = m->strip_[pcStrip].devId;
            wchar_t path[MAX_PATH];
            GetModuleFileNameW(nullptr, path, MAX_PATH);
            std::wstring exe = path;
            exe = exe.substr(exe.find_last_of(L"\\/") + 1);
            for (auto& c : exe) c = (wchar_t)towlower(c);
            m->audio_.SetDevice(pcStrip, L"app:" + exe + L"|FluxOMT");
        }
        text->markup = startedStream ? L"Le flux démarre pour la mesure…" : L"Préparation…";
        // measuring from now on: the engines make pictures even without a receiver
        probe = std::make_shared<SyncProbe>();
        m->video_.SetProbe(probe);
        m->audio_.SetProbe(probe);
        step = Step::Warming;
        stepAt = QpcNow();
        refresh();
    }

    void startRunning() {
        RECT cam{};
        const int ow = m->video_.stats.width.load(), oh = m->video_.stats.height.load();
        if (overlay && ow > 0 && oh > 0) cam = m->overlay_->RectIn(ow, oh);
        // FLUXOMT_SYNC_REGION=left,top,right,bottom (development; thousandths of the picture):
        // that part of the screen is timed apart, as a camera's would be (a window replaying the
        // stream, against the pattern it replays)
        wchar_t reg[64] = {};
        int rl = 0, rt = 0, rr = 0, rb = 0;
        region = job == Job::Screen && ow > 0 && oh > 0 && GetEnvironmentVariableW(L"FLUXOMT_SYNC_REGION", reg, 64) > 0 &&
                 swscanf(reg, L"%d,%d,%d,%d", &rl, &rt, &rr, &rb) == 4 && rr > rl && rb > rt;
        if (region) cam = { ow * rl / 1000, oh * rt / 1000, ow * rr / 1000, oh * rb / 1000 };
        probe->SetCameraRect(cam);
        probe->Clear();
        if (external) {
            screenText->markup = L"Mesure d'une mire externe…";
        } else if (job == Job::CameraClaps) {
            camText->markup = L"<b>Tapez 8 fois dans vos mains face à la caméra</b>, une fois par seconde, mains bien visibles, en les gardant jointes un instant.";
        } else {
            // the pattern, on the screen sent
            RECT where{};
            MONITORINFO mi{ sizeof(mi) };
            bool found = false;
            for (const auto& d : m->displays_)
                if (d.deviceName == m->sourceValue()) { where = { d.left, d.top, d.left + d.width, d.top + d.height }; found = true; }
            if (!found && GetMonitorInfoW(MonitorFromWindow(m->hwnd(), MONITOR_DEFAULTTONEAREST), &mi)) where = mi.rcMonitor;
            std::wstring device;
            const std::wstring& id = m->strip_[pcStrip >= 0 ? pcStrip : 0].devId;
            if (!id.empty() && id.rfind(L"app", 0) != 0) device = id;   // a playback device: the beeps go there
            // 1007 ms apart, not one second: the diagnostics also time a camera laid over the
            // screen and filming it, and a camera's pictures come at a fixed pace (25, 30, 50, 60
            // a second): flashes a whole second apart would all fall at the same point between
            // two of its pictures. 7 ms more each time walks them across the camera's pace.
            mire = std::make_unique<Mire>(where, device, 10, 1007, 2500, L"Mesure de la synchronisation : ne touchez à rien");
            screenText->markup = L"Mesure en cours…";
        }
        step = Step::Running;
        stepAt = QpcNow();
        repaint();
    }

    void onTimer(UINT_PTR) override {
        if (step == Step::Idle) return;
        const double since = (double)(QpcNow() - stepAt) / QpcFreq();
        Paragraph* text = job == Job::Screen ? screenText : camText;
        if (step == Step::Warming) {
            // the engines running, the strip on its new capture, the pictures sized
            if (since >= (startedStream || !pcRestore.empty() ? 2.0 : 0.3) && m->video_.stats.width.load() > 0) { startRunning(); return; }
            // no picture comes out of the source: say so instead of waiting for ever
            const std::wstring why = m->captureProblem();
            if (since >= 10.0 || (since >= 4.0 && !why.empty())) {
                if (m->video_.CaptureError() == L"cross-gpu")
                    text->markup = L"Mesure impossible pour l'instant : Windows refuse que cette carte graphique capture l'écran. "
                                   L"Fermez cette fenêtre : FluxOMT redémarre sur la bonne carte, puis recommencez la mesure.";
                else
                    text->markup = L"Mesure impossible : la source n'envoie aucune image" + (why.empty() ? std::wstring() : L" (" + why + L")") +
                                   L". Vérifiez la source choisie dans la fenêtre principale.";
                stop();
                refresh();
            }
            return;
        }
        if (step == Step::Running) {
            if (job == Job::CameraClaps) {
                const size_t claps = ClapOnsets(probe->Sounds(micStrip), 4'000'000).size();
                text->markup = L"<b>Tapez dans vos mains face à la caméra</b> : " + std::to_wstring(std::min<size_t>(claps, 8)) + L" sur 8";
                repaint();
                if (claps < 8 && since < 20.0) return;
            } else {
                if (mire) {
                    const int n = mire->Flashes();
                    if (n > 0) { text->markup = L"Mesure en cours… " + std::to_wstring(n) + L" sur 10"; repaint(); }
                    if (!mire->Done()) return;
                }
                if (external && since < 12.5) return;
            }
            // what was sent last is still on its way through the delays: wait for it
            step = Step::Settling;
            stepAt = QpcNow();
            return;
        }
        if (step == Step::Settling) {
            int longest = (int)std::lround(m->syncMs());
            for (int i = 0; i < kAudioStrips; i++) longest = std::max(longest, m->strip_[i].delay->ms);
            if (since * 1000 < longest + 800) return;
            finish();
        }
    }

    // pictures matched with the pattern's events, in order: how far apart each pair really was
    std::vector<int64_t> RealDeltas(size_t pictures) {
        std::vector<int64_t> out;
        if (!mire) return out;
        const auto ev = mire->Events();
        std::vector<int64_t> d;
        for (const auto& e : ev) if (e.beep) d.push_back(e.beep - e.flash);
        if (d.empty()) return out;
        if (d.size() == pictures) return d;
        std::vector<int64_t> s = d;                // not one for one: their median for all
        std::nth_element(s.begin(), s.begin() + s.size() / 2, s.end());
        return std::vector<int64_t>(pictures, s[s.size() / 2]);
    }

    void finish() {
        Paragraph* text = job == Job::Screen ? screenText : camText;
        const auto pictures = probe->Pictures();
        constexpr int64_t gap = 6'000'000, window = 4'000'000;    // 600 ms, 400 ms
        if (job == Job::Screen) {
            const auto flashes = FlashOnsets(pictures, false, gap);
            const auto beeps = BeepOnsets(probe->Sounds(pcStrip), gap);
            const SyncResult r = PairEvents(flashes, beeps, RealDeltas(flashes.size()), window, 10);
            // FLUXOMT_SYNC_LOG=<file>: every strip's figure, to compare the capture paths
            wchar_t logPath[MAX_PATH] = {};
            if (GetEnvironmentVariableW(L"FLUXOMT_SYNC_LOG", logPath, MAX_PATH)) {
                if (FILE* log = _wfopen(logPath, L"a")) {
                    // what a receiver sees from the stamps alone, and the pattern's own gap (taken out above):
                    // a receiver measuring the stream should find the first, the second explaining the rest
                    {
                        const SyncResult raw = PairEvents(flashes, beeps, {}, window, 10);
                        std::vector<int64_t> gaps = RealDeltas(flashes.size());
                        std::sort(gaps.begin(), gaps.end());
                        fprintf(log, "stream: sound after picture by the stamps alone %.1f ms (spread %.1f, %d pairs); pattern's beep after its flash %.1f ms (median)\n",
                                raw.offsetMs, raw.spreadMs, raw.pairs, gaps.empty() ? 0.0 : gaps[gaps.size() / 2] / 10'000.0);
                    }
                    // the same flashes, timed by when Windows presented the picture they are in
                    std::vector<int64_t> shownAt;
                    std::vector<double> stampLag;
                    for (int64_t t : flashes)
                        for (const auto& pic : pictures)
                            if (pic.ts == t && pic.shown) { shownAt.push_back(pic.shown); stampLag.push_back((t - pic.shown) / 10'000.0); }
                    fprintf(log, "screen stamps: %.1f ms before the tick; last window of new pictures: age min %.1f, mean %.1f ms (%d windows)\n",
                            m->video_.stats.stampBackMicros.load() / 1000.0, m->video_.stats.ageMinMicros.load() / 1000.0,
                            m->video_.stats.ageMeanMicros.load() / 1000.0, m->video_.stats.ageWindows.load());
                    if (!stampLag.empty()) {
                        for (double v : stampLag) fprintf(log, " %.1f", v);
                        fprintf(log, "  <- each flash: stamp minus presentation\n");
                        std::sort(stampLag.begin(), stampLag.end());
                        fprintf(log, "picture: stamped %.1f ms after Windows presented it (median of %zu; min %.1f, max %.1f)\n",
                                stampLag[stampLag.size() / 2], stampLag.size(), stampLag.front(), stampLag.back());
                        const SyncResult y = PairEvents(shownAt, beeps, RealDeltas(shownAt.size()), window, 10);
                        fprintf(log, "strip %d against the presentation time instead of the stamp: sound after picture %.1f ms, spread %.1f, %d pairs\n",
                                pcStrip, y.offsetMs, y.spreadMs, y.pairs);
                    }
                    // a camera filming the pattern: how late it sees the flash, and each strip against it
                    const auto seen = FlashOnsets(pictures, true, gap);
                    for (int64_t t : flashes) fprintf(log, " %.1f", (t - kTimestampBase) / 10'000.0 + m->streamOrigin_ * 1000.0 / QpcFreq());
                    fprintf(log, "  <- each flash: when Windows presented it (ms on the system clock)\n");
                    {
                        float lo = 1, hi = 0;
                        int known = 0;
                        for (const auto& pic : pictures) { lo = std::min(lo, pic.screen); hi = std::max(hi, pic.screen); if (pic.shown) known++; }
                        fprintf(log, "found: %zu flashes on the screen, %zu by the camera, %zu beeps on strip %d; %zu pictures (%d with a presentation time), screen brightness %.3f to %.3f\n",
                                flashes.size(), seen.size(), beeps.size(), pcStrip, pictures.size(), known, lo, hi);
                    }
                    if (overlay || region) {
                        for (int64_t t : flashes) {
                            int64_t best = 0;
                            for (int64_t u : seen) if (!best || std::llabs(u - t) < std::llabs(best - t)) best = u;
                            if (best) fprintf(log, " %.1f", (best - t) / 10'000.0);
                        }
                        fprintf(log, "  <- each flash: camera after screen\n");
                        const SyncResult c = PairEvents(flashes, seen, {}, window, 10);
                        fprintf(log, "camera: sees the flash %.1f ms after the screen shows it, spread %.1f, %d pairs\n", c.offsetMs, c.spreadMs, c.pairs);
                        for (int i = 0; i < kAudioStrips; i++) {
                            if (m->strip_[i].devId == L"off") continue;
                            const SyncResult x = PairEvents(seen, BeepOnsets(probe->Sounds(i), gap), RealDeltas(seen.size()), window, 10);
                            fprintf(log, "strip %d against the camera: sound after picture %.1f ms, spread %.1f, %d pairs\n", i, x.offsetMs, x.spreadMs, x.pairs);
                        }
                    }
                    for (int i = 0; i < kAudioStrips; i++) {
                        if (m->strip_[i].devId == L"off") continue;
                        const auto snd = probe->Sounds(i);
                        const SyncResult x = PairEvents(flashes, BeepOnsets(snd, gap), RealDeltas(flashes.size()), window, 10);
                        std::vector<float> tone;
                        for (const auto& e : snd) tone.push_back(e.tone);
                        std::sort(tone.begin(), tone.end());
                        fprintf(log, "strip %d (%ls): sound after picture %.1f ms, spread %.1f, %d pairs; device clock %.1f ms ahead of arrival; strip delay %d ms; 3150 Hz median %.5f, peak %.5f\n",
                                i, m->strip_[i].devId.substr(0, 12).c_str(), x.offsetMs, x.spreadMs, x.pairs, m->audio_.StripClockAheadMs(i), m->strip_[i].delay->ms,
                                tone.empty() ? 0.f : tone[tone.size() / 2], tone.empty() ? 0.f : tone.back());
                    }
                    fclose(log);
                }
            }
            if (r.ok) {
                haveScreen = true; dPc = r.offsetMs;
                text->markup = Describe(L"Le son du PC", r.offsetMs, L"l'image") + Detail(r);
            } else {
                text->markup = L"Mesure impossible : " + r.why + (mire && !mire->Error().empty() ? L" (" + mire->Error() + L")" : L"") + L". Recommencez.";
            }
        } else {
            const auto claps = ClapOnsets(probe->Sounds(micStrip), 4'000'000);
            std::vector<int64_t> seen, heard;
            for (int64_t t : claps) {
                const int64_t c = ClapContact(pictures, t);
                if (c) { seen.push_back(c); heard.push_back(t); }
            }
            const SyncResult r = PairEvents(seen, heard, {}, 3'000'000, (int)std::max<size_t>(claps.size(), 4));
            // FLUXOMT_SYNC_LOG=<file>: what the measurement saw and heard, to <file>.claps-<n>.txt
            // (K: a clap heard; C: a clap heard and the hands meeting; P: a picture, its camera
            // part's brightness and motion; S<strip>: 2.5 ms of a strip, its level and 3150 Hz)
            wchar_t clapLog[MAX_PATH] = {};
            if (GetEnvironmentVariableW(L"FLUXOMT_SYNC_LOG", clapLog, MAX_PATH)) {
                static int run = 0;
                const std::wstring file = std::wstring(clapLog) + L".claps-" + std::to_wstring(++run) + L".txt";
                if (FILE* f = _wfopen(file.c_str(), L"w")) {
                    fprintf(f, "# picture delay %d ms, overlay %d ms; clock origin %.1f ms\n", (int)std::lround(m->syncMs()), m->overlay_->Delay(),
                            m->streamOrigin_ * 1000.0 / QpcFreq());
                    for (int i : mics)       // the delays in place, to replay any of them
                        fprintf(f, "# strip %d (delay %d ms)%s\n", i, m->strip_[i].delay->ms, i == micStrip ? ": measured" : "");
                    fprintf(f, "# result: %.1f ms, spread %.1f, %d pairs, ok %d\n", r.offsetMs, r.spreadMs, r.pairs, r.ok ? 1 : 0);
                    for (const auto& pic : pictures) fprintf(f, "P %lld %.5f %.5f\n", (long long)pic.ts, pic.camera, pic.motion);
                    for (int i = 0; i < kAudioStrips; i++)
                        for (const auto& e : probe->Sounds(i)) fprintf(f, "S%d %lld %.5f %.5f\n", i, (long long)e.ts, e.level, e.tone);
                    fclose(f);
                }
            }
            haveCam = r.ok;
            if (r.ok) {
                dMic = r.offsetMs;
                text->markup = Describe(L"Le micro", r.offsetMs, L"la caméra") + Detail(r);
            } else {
                text->markup = L"Mesure impossible : " + r.why +
                    (claps.size() < 4 ? L". Les claps doivent être nets et le micro assez proche." : L". Mains bien visibles, assez de lumière ?");
            }
        }
        stop();
        refresh();
    }

    static std::wstring Describe(const std::wstring& who, double ms, const std::wstring& what) {
        const int v = (int)std::lround(std::fabs(ms));
        const std::wstring when = ms >= 0 ? L" après " : L" avant ";
        const bool fine = std::fabs(ms) <= 15.0;
        return who + L" arrive <b>" + std::to_wstring(v) + L" ms</b>" + when + what + (fine ? L" : c'est synchro." : L".");
    }
    static std::wstring Detail(const SyncResult& r) {
        return L" (" + std::to_wstring(r.pairs) + L" repères sur " + std::to_wstring(r.wanted) + L", à ±" + std::to_wstring((int)std::lround(r.spreadMs)) + L" ms)";
    }

    // Puts everything back as it was before the measurement (the stream, the strip's capture).
    void stop() {
        if (step == Step::Idle) return;
        m->video_.SetProbe(nullptr);
        m->audio_.SetProbe(nullptr);
        mire.reset();
        if (!pcRestore.empty()) { m->audio_.SetDevice(pcStrip, pcRestore); pcRestore.clear(); }
        if (startedStream && m->live_) m->stopStream();
        startedStream = false;
        step = Step::Idle;
        job = Job::None;
    }

    // From what was measured (with the current delays in place), the delays that line
    // everything up: what is early waits for what is late, nothing is ever moved earlier.
    void updateSummary() {
        proposal = false;
        SyncState st;
        st.picture = (int)std::lround(m->syncMs());
        st.overlay = m->overlay_->Delay();
        for (int i = 0; i < kAudioStrips; i++) {
            st.strip[i] = m->strip_[i].delay->ms;
            st.enabled[i] = m->strip_[i].devId != L"off";
            st.pcSound[i] = StripKind(i) == AudioKind::Output;
        }
        st.overlayCamera = overlay;
        st.pcStrip = pcStrip; st.micStrip = micStrip;
        st.havePc = haveScreen; st.haveMic = haveCam;
        st.pc = dPc; st.mic = dMic;
        if (!st.havePc && !haveCam) {
            summary->markup.clear();        // the proposal appears here after a measurement
            apply->enabled = false;
            return;
        }
        const SyncPlan plan = PlanSync(st);
        pS = plan.picture;
        for (int i = 0; i < kAudioStrips; i++) pStrip[i] = plan.strip[i];
        // the microphones in use that were not measured: said, never guessed
        std::wstring pending;
        for (int i = 0; i < kAudioStrips; i++)
            if (plan.why[i] == StripPlan::NotMeasured && !st.pcSound[i])
                pending += (pending.empty() ? L"" : L", ") + std::wstring(kStripNames[i]);
        const std::wstring note = pending.empty() ? L"" : L" " + pending + L" : non mesuré, garde sa place par rapport à l'image.";
        bool same = plan.picture == st.picture;
        for (int i = 0; i < kAudioStrips; i++) same = same && plan.strip[i] == st.strip[i];
        if (plan.fine || same) {
            summary->markup = L"<b>Tout est synchro</b> : rien à changer." + note;
            apply->enabled = false;
            return;
        }
        std::wstring t = L"<b>Réglages proposés</b> — décalage de l'image : " + std::to_wstring(plan.picture) + L" ms";
        for (int i = 0; i < kAudioStrips; i++)
            if (plan.why[i] == StripPlan::Measured || plan.why[i] == StripPlan::SamePath)
                t += L" ; " + std::wstring(kStripNames[i]) + L" : " + std::to_wstring(plan.strip[i]) + L" ms";
        summary->markup = t + L"." + note;
        proposal = true;
        apply->enabled = true;
    }

    void applyProposal() {
        if (!proposal) return;
        m->syncUnit_->select(UnitMs);
        m->syncUnitShown_ = UnitMs;
        m->syncValue_ = pS;
        m->updateSync();
        for (int i = 0; i < kAudioStrips; i++) {
            m->strip_[i].delay->ms = pStrip[i];
            m->strip_[i].delay->repaint();
            m->audio_.SetStripDelay(i, pStrip[i]);
        }
        m->saveSettings();
        // measured with the old delays: shown as such, and a new measure starts from the new ones
        auto before = [](Paragraph* p) { if (!p->markup.empty() && p->markup.rfind(L"Avant le réglage", 0) != 0) p->markup = L"Avant le réglage : " + p->markup; };
        if (haveScreen) before(screenText);
        if (haveCam) before(camText);
        haveScreen = haveCam = false;
        refresh();
        summary->markup = L"<b>Appliqué.</b> Une nouvelle mesure doit maintenant trouver « synchro ».";
        apply->enabled = false;
        repaint();
    }
};

void MainView::showSyncDialog() {
    SyncDialog dlg(this);
    dlg.runModal();
}


// The process keeps its cadence even when minimised or hidden in the notification area (where
// it usually streams from): Windows must not throttle it in the background, neither its speed nor,
// since Windows 11, the timer resolution it asks for while live. Priorities are left at normal:
// the capture and audio threads get theirs from MMCSS.
void TuneProcess() {
    PROCESS_POWER_THROTTLING_STATE throttle{};
    throttle.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    throttle.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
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
    // CheckGraphicsCardOnce's helper process: before the single-instance check, which it is not
    if (cmd.find(L"--gpu-check") != std::wstring::npos) {
        const size_t at = cmd.find(L"--gpu-check") + 12;
        return CheckScreenCapture(at < cmd.size() ? cmd.substr(at) : std::wstring());
    }
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (cmd.find(L"--list-sources") != std::wstring::npos) {
        // the ids usable as video/source in settings.ini
        for (const auto& d : EnumerateDisplays()) PrintLine(L"screen|" + d.deviceName + L"\t" + d.label);
        for (const auto& c : EnumerateCameras()) PrintLine(L"camera|" + c.id + L"\t" + c.name);
        return 0;
    }
    // launched by Windows at sign-in (Options): settings decide whether to stay hidden and go live
    const bool autorun = cmd.find(L"--autorun") != std::wstring::npos;
    const bool start = cmd.find(L"--start") != std::wstring::npos || (autorun && IniInt(L"app", L"autoStream", 0) != 0);
    const bool hidden = cmd.find(L"--minimized") != std::wstring::npos || (autorun && IniInt(L"app", L"startMinimized", 1) != 0);

    HANDLE single = CreateMutexW(nullptr, TRUE, L"FluxOMT.SingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (HWND other = FindWindowW(L"FluxOMTMain", nullptr)) {
            ShowWindow(other, SW_SHOW);
            ShowWindow(other, SW_RESTORE);
            SetForegroundWindow(other);
            if (start) PostMessageW(other, kMsgStart, 0, 0);
            return 0;
        }
        // no window: the other instance is closing (it may wait on a device): take over when it is gone
        const DWORD waited = WaitForSingleObject(single, 6000);
        if (waited != WAIT_OBJECT_0 && waited != WAIT_ABANDONED) return 0;
    }
    CheckGraphicsCardOnce();
    if (!LoadOmtLibraries()) {
        MessageBoxW(nullptr, L"libomt.dll et libvmx.dll doivent se trouver à côté de FluxOMT.exe.", L"FluxOMT", MB_ICONERROR);
        return 1;
    }
    TuneProcess();
    ApplyAdapter();
    if (!ui::Init()) {
        MessageBoxW(nullptr, L"Direct2D est indisponible sur ce système.", L"FluxOMT", MB_ICONERROR);
        return 1;
    }

    int code = 0;
    {
        MainView window(start, cmd.find(L"--show-in-capture") != std::wstring::npos);
        if (!hidden) window.show(show);         // hidden: only the notification-area icon
        // "FluxOMT.exe --start" goes live immediately (handy for a shortcut in the Startup folder).
        if (start) window.startStream();
        code = ui::Run();
    }
    omt_shutdown();
    if (single) CloseHandle(single);
    if (g_restart) {
        // the new instance reads Windows' graphics setting afresh (see MainView::fixGraphicsCard)
        wchar_t exe[MAX_PATH];
        if (GetModuleFileNameW(nullptr, exe, MAX_PATH)) {
            std::wstring command = L"\"" + std::wstring(exe) + L"\"" + g_restartArgs;
            STARTUPINFOW si{ sizeof(si) };
            PROCESS_INFORMATION pi{};
            if (CreateProcessW(exe, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
            }
        }
    }
    CoUninitialize();
    return code;
}
