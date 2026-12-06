// omtgen - test sources: publishes N OMT senders ("Test 1" ... "Test N"), each with colour bars,
// a bar that moves on every frame (so any repeated or dropped frame shows as a jerk), a per-source
// tint, and a tone whose level swings (so the meters move).
// Usage: omtgen [count=4] [width=1280] [height=720] [fps=60] [seconds=0 (until killed)] [names]
//        names: comma-separated source names (default "Test 1", "Test 2"...)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>
#include "libomt.h"

static std::atomic<bool> g_quit{ false };
static BOOL WINAPI OnCtrl(DWORD) { g_quit = true; return TRUE; }

static int64_t Now() { LARGE_INTEGER l; QueryPerformanceCounter(&l); return l.QuadPart; }
static int64_t Freq() { LARGE_INTEGER l; QueryPerformanceFrequency(&l); return l.QuadPart; }

static std::vector<std::string> g_names;

static void Source(int index, int w, int h, int fps, int64_t origin) {
    const std::string name = index < (int)g_names.size() ? g_names[index] : "Test " + std::to_string(index + 1);
    omt_send_t* tx = omt_send_create(name.c_str(), OMTQuality_Default);
    if (!tx) { printf("%s: omt_send_create failed\n", name.c_str()); return; }

    // background: eight bars in UYVY, tinted per source
    static const uint8_t bars[8][3] = { { 180, 128, 128 }, { 162, 44, 142 }, { 131, 156, 44 }, { 112, 72, 58 },
                                        { 84, 184, 198 }, { 65, 100, 212 }, { 35, 212, 114 }, { 16, 128, 128 } };
    std::vector<uint8_t> back((size_t)w * h * 2), frame;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x += 2) {
            const uint8_t* b = bars[(x * 8 / w + index) % 8];
            uint8_t* p = back.data() + ((size_t)y * w + x) * 2;
            p[0] = b[1]; p[1] = b[0]; p[2] = b[2]; p[3] = b[0];
        }
    frame = back;
    const int barW = std::max(8, w / 40) & ~1;
    int prevX = -1;

    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002, TIMER_ALL_ACCESS);
    const int64_t freq = Freq();
    const int samples = 48000 / fps;
    std::vector<float> audio((size_t)samples * 2);
    double phase = 0;
    const double tone = 220.0 * (1 + index % 8);

    for (int64_t n = 0; !g_quit; n++) {
        // wait for tick n on the shared clock
        const int64_t target = origin + n * freq / fps;
        const int64_t wait = target - Now();
        if (wait > 0) {
            LARGE_INTEGER due;
            due.QuadPart = -(wait * 10'000'000 / freq);
            if (due.QuadPart == 0) due.QuadPart = -1;
            SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
            WaitForSingleObject(timer, 1000);
        }
        if (omt_send_connections(tx) <= 0) continue;

        // OMTGEN_SYNC=1: a lip-sync pattern instead: every second, 100 ms of white picture and of a
        // 3150 Hz beep, with exactly the same timestamps (black and silence in between)
        // OMTGEN_SYNC=<frames> (2 or more): that many frames from one flash to the next, so that
        // a camera filming the screen does not catch every flash at the same point of its own pace
        static const bool syncPattern = getenv("OMTGEN_SYNC") != nullptr;
        static const int64_t syncEvery = syncPattern && atoi(getenv("OMTGEN_SYNC")) >= 2 ? atoi(getenv("OMTGEN_SYNC")) : fps;
        const bool flash = syncPattern && (n % syncEvery) < std::max<int64_t>(1, fps / 10);
        if (syncPattern) {
            const uint8_t yv = flash ? 235 : 16;
            for (size_t i = 0; i < frame.size(); i += 4) { frame[i] = 128; frame[i + 1] = yv; frame[i + 2] = 128; frame[i + 3] = yv; }
        } else {
        // moving white bar: restore where it was, draw where it is
        const int x0 = (int)((n * 8) % (w - barW)) & ~1;
        for (int y = 0; y < h; y++) {
            uint8_t* row = frame.data() + (size_t)y * w * 2;
            if (prevX >= 0) memcpy(row + (size_t)prevX * 2, back.data() + ((size_t)y * w + prevX) * 2, (size_t)barW * 2);
            for (int x = x0; x < x0 + barW; x += 2) { row[x * 2] = 128; row[x * 2 + 1] = 235; row[x * 2 + 2] = 128; row[x * 2 + 3] = 235; }
        }
        prevX = x0;
        }

        OMTMediaFrame v{};
        v.Type = OMTFrameType_Video;
        v.Timestamp = n * 10'000'000 / fps;
        // OMTGEN_JITTER=<percent>: each timestamp moved by up to that share of a frame, as a screen
        // stamped when Windows showed each picture (nothing missing: the Multiviewer must not
        // report pictures lost)
        static const int jitter = getenv("OMTGEN_JITTER") ? std::clamp(atoi(getenv("OMTGEN_JITTER")), 0, 45) : 0;
        if (jitter > 0) {
            static uint32_t seed = 12345;
            seed = seed * 1664525u + 1013904223u;
            const double unit = ((seed >> 8) / 16777216.0) * 2.0 - 1.0;     // -1 .. 1
            v.Timestamp += (int64_t)(unit * jitter / 100.0 * 10'000'000 / fps);
        }
        v.Codec = OMTCodec_UYVY;
        v.Width = w; v.Height = h; v.Stride = w * 2;
        v.FrameRateN = fps; v.FrameRateD = 1;
        v.AspectRatio = (float)w / h;
        v.ColorSpace = OMTColorSpace_BT709;
        v.Data = frame.data();
        v.DataLength = (int)frame.size();
        // OMTGEN_SKIP=<n>: one picture in n is not sent, its time slot left empty, as a saturated
        // network does (to test the Multiviewer's "Réseau saturé")
        static const int64_t skipEvery = getenv("OMTGEN_SKIP") ? atoi(getenv("OMTGEN_SKIP")) : 0;
        if (skipEvery < 2 || n % skipEvery != 0) omt_send(tx, &v);
        // OMTGEN_STATS=1: once a second, what libomt counts as sent to all video receivers
        static const bool printStats = getenv("OMTGEN_STATS") != nullptr;
        if (printStats && n % fps == 0) {
            OMTStatistics st{};
            omt_send_getvideostatistics(tx, &st);
            static thread_local int64_t lastBytes = 0;
            printf("%s: %d receiver(s), %.1f Mb/s sent (total %lld bytes)\n", name.c_str(), omt_send_connections(tx),
                   (st.BytesSent - lastBytes) * 8.0 / 1e6, (long long)st.BytesSent);
            fflush(stdout);
            lastBytes = st.BytesSent;
        }

        // tone whose level swings between about -30 and -6 dBFS (the sync pattern: the beep or silence)
        const float level = 0.03f + 0.47f * (float)std::fabs(std::sin(n * 0.02 + index));
        for (int i = 0; i < samples; i++) {
            float s = level * (float)std::sin(phase);
            phase += 2.0 * 3.14159265358979 * tone / 48000.0;
            if (syncPattern) s = flash ? 0.3f * (float)std::sin(2.0 * 3.14159265358979 * 3150.0 * (n * samples + i) / 48000.0) : 0.0f;
            audio[i] = s;
            audio[(size_t)samples + i] = syncPattern ? s : s * 0.7f;
        }
        OMTMediaFrame a{};
        a.Type = OMTFrameType_Audio;
        a.Timestamp = v.Timestamp;
        a.Codec = OMTCodec_FPA1;
        a.SampleRate = 48000; a.Channels = 2; a.SamplesPerChannel = samples;
        a.Data = audio.data();
        a.DataLength = (int)(audio.size() * sizeof(float));
        omt_send(tx, &a);
    }
    CloseHandle(timer);
    omt_send_destroy(tx);
}

// Arguments are read as UTF-16 and the names passed on in UTF-8, so that accented names survive.
static std::string Utf8(const wchar_t* w) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n - 1 : 0, 0);
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}

int wmain(int argc, wchar_t** wargv) {
    std::vector<std::string> args;
    for (int i = 0; i < argc; i++) args.push_back(Utf8(wargv[i]));
    std::vector<char*> argvList;
    for (auto& a : args) argvList.push_back(a.data());
    char** argv = argvList.data();
    const int count = std::clamp(argc > 1 ? atoi(argv[1]) : 4, 1, 32);
    const int w = (argc > 2 ? atoi(argv[2]) : 1280) & ~1, h = (argc > 3 ? atoi(argv[3]) : 720) & ~1;
    const int fps = std::clamp(argc > 4 ? atoi(argv[4]) : 60, 1, 240);
    const int seconds = argc > 5 ? atoi(argv[5]) : 0;
    if (argc > 6) {
        std::string list = argv[6];
        for (size_t start = 0; start <= list.size();) {
            const size_t comma = list.find(',', start);
            g_names.push_back(list.substr(start, comma == std::string::npos ? std::string::npos : comma - start));
            if (comma == std::string::npos) break;
            start = comma + 1;
        }
    }
    // OMT_NETWORK_INTERFACE=<adapter GUID>: use only that network interface (FluxOMT's build of libomt)
    if (const char* nic = getenv("OMT_NETWORK_INTERFACE")) omt_settings_set_string("NetworkInterface", nic);
    SetConsoleCtrlHandler(OnCtrl, TRUE);
    printf("%d sources, %dx%d at %d fps%s\n", count, w, h, fps, seconds ? "" : " (Ctrl+C to stop)");
    const int64_t origin = Now() + Freq() / 2;
    std::vector<std::thread> threads;
    for (int i = 0; i < count; i++) threads.emplace_back(Source, i, w, h, fps, origin);
    const int64_t end = seconds ? Now() + (int64_t)seconds * Freq() : INT64_MAX;
    while (!g_quit && Now() < end) Sleep(100);
    g_quit = true;
    for (auto& t : threads) t.join();
    omt_shutdown();
    return 0;
}
