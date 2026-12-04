// Development tool - replays a clap measurement recorded by FluxOMT (FLUXOMT_SYNC_LOG=<file>
// writes <file>.claps-<n>.txt) through the detectors of src/syncprobe.cpp, for every strip,
// then through the rule that proposes the settings.
// Usage: clapreplay [picture=<ms>] [delay<strip>=<ms>]... recording.txt [more recordings]
//        (the delays in place when recorded; a recording that states them needs none)
#include "syncprobe.h"
#include <cstdio>
#include <cstring>

int main(int argc, char** argv) {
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
        printf("%s: %zu pictures; picture delay %d ms\n", argv[a], pictures.size(), st.picture);
        for (int i = 2; i < kProbeStrips; i++) {            // the input strips
            if (sounds[i].empty()) continue;
            st.enabled[i] = true;
            const auto claps = ClapOnsets(sounds[i], 4'000'000);
            std::vector<int64_t> seen, heard;
            for (int64_t t : claps) {
                const int64_t c = ClapContact(pictures, t);
                if (c) { seen.push_back(c); heard.push_back(t); }
            }
            const SyncResult r = PairEvents(seen, heard, {}, 3'000'000, (int)std::max<size_t>(claps.size(), 4));
            printf("  strip %d (delay %d ms): %zu claps heard, %zu seen: ", i, st.strip[i], claps.size(), seen.size());
            if (r.ok) printf("microphone %.1f ms after the camera, spread %.1f, %d pairs\n", r.offsetMs, r.spreadMs, r.pairs);
            else printf("no result (%d pairs, spread %.1f)\n", r.pairs, r.spreadMs);
            st.haveMic[i] = r.ok;
            st.mic[i] = r.offsetMs;
        }
        const SyncPlan plan = PlanSync(st);
        printf("  proposed:%s picture %d ms", plan.fine ? " (nothing to change)" : "", plan.picture);
        for (int i = 2; i < kProbeStrips; i++) if (st.enabled[i]) printf(", strip %d %d ms", i, plan.strip[i]);
        printf("\n");
    }
    return failed;
}
