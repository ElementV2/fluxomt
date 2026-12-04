// Development tool - replays a clap measurement recorded by FluxOMT (FLUXOMT_SYNC_LOG=<file>
// writes <file>.claps-<n>.txt) through the detectors of src/syncprobe.cpp, for each microphone
// strip as if it were the one chosen, then through the rule that proposes the settings.
// Usage: clapreplay [picture=<ms>] [delay<strip>=<ms>]... recording.txt [more recordings]
//        (the delays in place when recorded; a recording that states them needs none)
//        clapreplay selftest      checks the rule that proposes the settings on known cases
#include "syncprobe.h"
#include <cstdio>
#include <cstring>

static int g_failed = 0;
static void Expect(const char* what, const SyncPlan& p, int picture, int s0, int s2, int s3) {
    const bool ok = p.picture == picture && p.strip[0] == s0 && p.strip[2] == s2 && p.strip[3] == s3;
    printf("%s %s: picture %d, PC %d, mic %d, mic 2 %d", ok ? "ok  " : "FAIL", what, p.picture, p.strip[0], p.strip[2], p.strip[3]);
    if (!ok) { printf("   (expected %d, %d, %d, %d)", picture, s0, s2, s3); g_failed++; }
    printf("\n");
}
static SyncState State(int picture, int s0, int s2, int s3) {
    SyncState st;
    st.picture = picture;
    st.strip[0] = s0; st.strip[2] = s2; st.strip[3] = s3;
    st.enabled[0] = st.enabled[2] = st.enabled[3] = true;
    st.pcSound[0] = st.pcSound[1] = true;
    st.overlayCamera = true;
    return st;
}
static int SelfTest() {
    // a microphone 50 ms behind the camera, nothing set yet: the picture waits, the rest follows it
    SyncState a = State(0, 0, 0, 0);
    a.micStrip = 2; a.haveMic = true; a.mic = 50;
    Expect("late microphone", PlanSync(a), 50, 50, 0, 50);
    // then the other microphone, 52 ms ahead of the camera, measured with those settings: it alone
    // is delayed, and the first one keeps the picture delay it needs
    SyncState b = State(50, 50, 0, 50);
    b.micStrip = 3; b.haveMic = true; b.mic = -52;
    Expect("second microphone, early", PlanSync(b), 50, 50, 0, 102);
    // a picture delay no strip needs any more comes down, the PC's sound with it
    SyncState c = State(100, 100, 0, 0);
    c.enabled[2] = false;
    c.micStrip = 3; c.haveMic = true; c.mic = -152;
    Expect("picture delay no longer needed", PlanSync(c), 0, 0, 0, 52);
    // within 15 ms: nothing moves
    SyncState d = State(60, 80, 0, 110);
    d.micStrip = 3; d.haveMic = true; d.mic = 9;
    Expect("already in sync", PlanSync(d), 60, 80, 0, 110);
    // the PC's sound 30 ms behind the screen: the picture waits, the microphones keep their place
    SyncState e = State(0, 0, 0, 40);
    e.pcStrip = 0; e.havePc = true; e.pc = 30;
    Expect("late PC sound", PlanSync(e), 30, 0, 30, 70);
    // screen and microphone both measured
    SyncState f = State(0, 0, 0, 0);
    f.pcStrip = 0; f.havePc = true; f.pc = -20;
    f.micStrip = 3; f.haveMic = true; f.mic = 45;
    Expect("PC sound early, microphone late", PlanSync(f), 45, 65, 45, 0);
    return g_failed;
}

int main(int argc, char** argv) {
    if (argc == 2 && !strcmp(argv[1], "selftest")) return SelfTest();
    int failed = 0;
    int argPicture = -1, argDelay[kProbeStrips] = { -1, -1, -1, -1 };
    for (int a = 1; a < argc; a++) {
        int v = 0, strip = 0;
        if (sscanf(argv[a], "picture=%d", &v) == 1) { argPicture = v; continue; }
        if (sscanf(argv[a], "delay%d=%d", &strip, &v) == 2) { if (strip >= 0 && strip < kProbeStrips) argDelay[strip] = v; continue; }
        FILE* f = fopen(argv[a], "r");
        if (!f) { printf("%s: cannot open\n", argv[a]); failed++; continue; }
        std::vector<SyncProbe::Picture> pictures;
        std::vector<SyncProbe::Sound> sounds[kProbeStrips];
        SyncState st;
        char line[256];
        while (fgets(line, sizeof(line), f)) {
            long long ts = 0;
            float x = 0, y = 0;
            int strip = 0, d = 0, e = 0;
            if (sscanf(line, "P %lld %f %f", &ts, &x, &y) == 3) pictures.push_back({ ts, 0.0f, x, y, 0 });
            else if (sscanf(line, "S%d %lld %f %f", &strip, &ts, &x, &y) == 4 && strip >= 0 && strip < kProbeStrips)
                sounds[strip].push_back({ ts, y, x });
            else if (sscanf(line, "# picture delay %d ms, overlay %d ms", &d, &e) == 2) { st.picture = d; st.overlay = e; }
            else if (sscanf(line, "# strip %d (delay %d ms)", &strip, &d) == 2 && strip >= 0 && strip < kProbeStrips) st.strip[strip] = d;
        }
        fclose(f);
        if (argPicture >= 0) st.picture = argPicture;
        for (int i = 0; i < kProbeStrips; i++) if (argDelay[i] >= 0) st.strip[i] = argDelay[i];
        st.overlayCamera = true;
        for (int i = 2; i < kProbeStrips; i++) st.enabled[i] = !sounds[i].empty();      // the input strips
        printf("%s: %zu pictures; picture delay %d ms\n", argv[a], pictures.size(), st.picture);
        for (int i = 2; i < kProbeStrips; i++) {
            if (sounds[i].empty()) continue;
            const auto claps = ClapOnsets(sounds[i], 4'000'000);
            std::vector<int64_t> seen, heard;
            for (int64_t t : claps) {
                const int64_t c = ClapContact(pictures, t);
                if (c) { seen.push_back(c); heard.push_back(t); }
            }
            const SyncResult r = PairEvents(seen, heard, {}, 3'000'000, (int)std::max<size_t>(claps.size(), 4));
            printf("  strip %d chosen (delay %d ms): %zu claps heard, %zu seen: ", i, st.strip[i], claps.size(), seen.size());
            if (!r.ok) { printf("no result (%d pairs, spread %.1f)\n", r.pairs, r.spreadMs); continue; }
            printf("microphone %.1f ms after the camera, spread %.1f, %d pairs\n", r.offsetMs, r.spreadMs, r.pairs);
            SyncState one = st;
            one.micStrip = i; one.haveMic = true; one.mic = r.offsetMs;
            const SyncPlan plan = PlanSync(one);
            printf("    proposed:%s picture %d ms", plan.fine ? " (nothing to change)" : "", plan.picture);
            for (int k = 2; k < kProbeStrips; k++) if (st.enabled[k]) printf(", strip %d %d ms", k, plan.strip[k]);
            printf("\n");
        }
    }
    return failed;
}
