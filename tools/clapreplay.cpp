// Development tool - replays a clap measurement recorded by FluxOMT (FLUXOMT_SYNC_LOG=<file>
// writes <file>.claps-<n>.txt) through the detectors of src/syncprobe.cpp, for every strip.
// Usage: clapreplay recording.txt [more recordings]
#include "syncprobe.h"
#include <cstdio>
#include <cstring>

int main(int argc, char** argv) {
    int failed = 0;
    for (int a = 1; a < argc; a++) {
        FILE* f = fopen(argv[a], "r");
        if (!f) { printf("%s: cannot open\n", argv[a]); failed++; continue; }
        std::vector<SyncProbe::Picture> pictures;
        std::vector<SyncProbe::Sound> sounds[kProbeStrips];
        char line[256];
        while (fgets(line, sizeof(line), f)) {
            long long ts = 0;
            float x = 0, y = 0;
            int strip = 0;
            if (sscanf(line, "P %lld %f %f", &ts, &x, &y) == 3) pictures.push_back({ ts, 0.0f, x, y, 0 });
            else if (sscanf(line, "S%d %lld %f %f", &strip, &ts, &x, &y) == 4 && strip >= 0 && strip < kProbeStrips)
                sounds[strip].push_back({ ts, y, x });
        }
        fclose(f);
        printf("%s: %zu pictures\n", argv[a], pictures.size());
        for (int i = 0; i < kProbeStrips; i++) {
            if (sounds[i].empty()) continue;
            const auto claps = ClapOnsets(sounds[i], 4'000'000);
            std::vector<int64_t> seen, heard;
            for (int64_t t : claps) {
                const int64_t c = ClapContact(pictures, t);
                if (c) { seen.push_back(c); heard.push_back(t); }
            }
            const SyncResult r = PairEvents(seen, heard, {}, 3'000'000, (int)std::max<size_t>(claps.size(), 4));
            printf("  strip %d: %zu claps heard, %zu seen: ", i, claps.size(), seen.size());
            if (r.ok) printf("microphone %.1f ms after the camera, spread %.1f, %d pairs\n", r.offsetMs, r.spreadMs, r.pairs);
            else printf("no result (%d pairs, spread %.1f)\n", r.pairs, r.spreadMs);
        }
    }
    return failed;
}
