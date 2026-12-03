// omtprobe - command line OMT receiver used to validate a FluxOMT stream.
// Usage: omtprobe [address] [seconds] [frame.bmp]
// Prints frame cadence, timestamp regularity, audio levels, and can dump one decoded frame.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <string>
#include <vector>
#include "libomt.h"

static int64_t Now() { LARGE_INTEGER l; QueryPerformanceCounter(&l); return l.QuadPart; }
static int64_t Freq() { LARGE_INTEGER l; QueryPerformanceFrequency(&l); return l.QuadPart; }

static void SaveBmp(const char* path, const uint8_t* bgra, int w, int h, int stride) {
    FILE* f = fopen(path, "wb");
    if (!f) return;
    BITMAPFILEHEADER fh{}; BITMAPINFOHEADER ih{};
    fh.bfType = 0x4D42; fh.bfOffBits = sizeof(fh) + sizeof(ih); fh.bfSize = fh.bfOffBits + w * h * 4;
    ih.biSize = sizeof(ih); ih.biWidth = w; ih.biHeight = -h; ih.biPlanes = 1; ih.biBitCount = 32;
    fwrite(&fh, sizeof(fh), 1, f); fwrite(&ih, sizeof(ih), 1, f);
    for (int y = 0; y < h; y++) fwrite(bgra + (size_t)y * stride, 1, (size_t)w * 4, f);
    fclose(f);
}

int main(int argc, char** argv) {
    std::string address = argc > 1 ? argv[1] : "";
    const double seconds = argc > 2 ? atof(argv[2]) : 5.0;
    const char* bmp = argc > 3 ? argv[3] : nullptr;

    if (address.empty() || address == "auto") {
        address.clear();
        for (int tries = 0; tries < 50 && address.empty(); tries++) {
            int count = 0;
            char** list = omt_discovery_getaddresses(&count);
            for (int i = 0; i < count; i++) { printf("found: %s\n", list[i]); if (address.empty()) address = list[i]; }
            if (address.empty()) Sleep(200);
        }
        if (address.empty()) { printf("no OMT source discovered\n"); return 2; }
    }
    printf("connecting to: %s\n", address.c_str());
    omt_receive_t* rx = omt_receive_create(address.c_str(), (OMTFrameType)(OMTFrameType_Video | OMTFrameType_Audio),
                                           OMTPreferredVideoFormat_BGRA, OMTReceiveFlags_None);
    if (!rx) { printf("omt_receive_create failed\n"); return 3; }

    const int64_t freq = Freq();
    int64_t start = 0;
    int vFrames = 0, aFrames = 0, w = 0, h = 0, fpsN = 0, fpsD = 0, sr = 0, ch = 0;
    int64_t lastVTs = -1, lastATs = -1, firstVTs = -1, firstATs = -1;
    int64_t vTsMin = INT64_MAX, vTsMax = 0, aTsMin = INT64_MAX, aTsMax = 0;
    int64_t lastArrive = 0; double arrMin = 1e9, arrMax = 0, arrSum = 0, arrSq = 0;
    long long aSamples = 0; float aPeak = 0; double aSq = 0;
    bool dumped = false;
    uint64_t lastHash = 0;
    int distinct = 0;
    const int dumpAt = argc > 4 ? atoi(argv[4]) : 30;      // which frame to save
    const int64_t deadline0 = Now() + (int64_t)(15 * freq);

    for (;;) {
        const int64_t now = Now();
        if (start == 0 && now > deadline0) { printf("timeout: no frame received\n"); break; }
        if (start && (double)(now - start) / freq >= seconds) break;
        OMTMediaFrame* f = omt_receive(rx, (OMTFrameType)(OMTFrameType_Video | OMTFrameType_Audio), 100);
        if (!f) continue;
        const int64_t t = Now();
        if (!start) start = t;
        if (f->Type == OMTFrameType_Video) {
            w = f->Width; h = f->Height; fpsN = f->FrameRateN; fpsD = f->FrameRateD;
            if (firstVTs < 0) firstVTs = f->Timestamp;
            if (lastVTs >= 0) { const int64_t d = f->Timestamp - lastVTs; vTsMin = std::min(vTsMin, d); vTsMax = std::max(vTsMax, d); }
            lastVTs = f->Timestamp;
            if (lastArrive) {
                const double ms = (double)(t - lastArrive) * 1000.0 / freq;
                arrMin = std::min(arrMin, ms); arrMax = std::max(arrMax, ms); arrSum += ms; arrSq += ms * ms;
            }
            lastArrive = t;
            vFrames++;
            if (f->Data && f->Codec == OMTCodec_BGRA) {
                // cheap fingerprint of the picture: tells repeated frames from new ones
                uint64_t hash = 1469598103934665603ull;
                const uint8_t* px = (const uint8_t*)f->Data;
                for (int y = 0; y < h; y += 37)
                    for (int x = (y / 37) % 13; x < w; x += 41) {
                        const uint32_t v = *(const uint32_t*)(px + (size_t)y * f->Stride + (size_t)x * 4) & 0x00FFFFFF;
                        hash = (hash ^ v) * 1099511628211ull;
                    }
                if (hash != lastHash) distinct++;
                lastHash = hash;
            }
            if (bmp && !dumped && vFrames == dumpAt && f->Data && f->Codec == OMTCodec_BGRA) {
                SaveBmp(bmp, (const uint8_t*)f->Data, w, h, f->Stride);
                dumped = true;
            }
        } else if (f->Type == OMTFrameType_Audio) {
            sr = f->SampleRate; ch = f->Channels;
            if (firstATs < 0) firstATs = f->Timestamp;
            if (lastATs >= 0) { const int64_t d = f->Timestamp - lastATs; aTsMin = std::min(aTsMin, d); aTsMax = std::max(aTsMax, d); }
            lastATs = f->Timestamp;
            const float* s = (const float*)f->Data;
            const int n = f->SamplesPerChannel * f->Channels;
            for (int i = 0; i < n; i++) { aPeak = std::max(aPeak, std::fabs(s[i])); aSq += (double)s[i] * s[i]; }
            aSamples += n;
            aFrames++;
        }
    }
    const double elapsed = start ? (double)(Now() - start) / freq : 0;
    OMTStatistics vs{};
    omt_receive_getvideostatistics(rx, &vs);
    printf("\n--- video ---\n");
    printf("frames: %d in %.2f s  => %.3f fps (declared %d/%d = %.3f)\n", vFrames, elapsed, vFrames > 1 ? (vFrames - 1) / elapsed : 0.0,
           fpsN, fpsD, fpsD ? (double)fpsN / fpsD : 0.0);
    printf("distinct pictures: %d of %d\n", distinct, vFrames);
    printf("size: %dx%d\n", w, h);
    if (vFrames > 1) {
        const int n = vFrames - 1;
        const double mean = arrSum / n, sd = std::sqrt(std::max(0.0, arrSq / n - mean * mean));
        printf("timestamp step: min %.3f ms  max %.3f ms\n", vTsMin / 10000.0, vTsMax / 10000.0);
        printf("arrival interval: mean %.3f ms  stddev %.3f ms  min %.3f  max %.3f\n", mean, sd, arrMin, arrMax);
    }
    printf("bytes received: %lld  => %.1f Mb/s   dropped (receiver): %lld\n", (long long)vs.BytesReceived,
           elapsed > 0 ? vs.BytesReceived * 8.0 / elapsed / 1e6 : 0.0, (long long)vs.FramesDropped);
    printf("--- audio ---\n");
    printf("frames: %d  format: %d Hz, %d ch\n", aFrames, sr, ch);
    if (aFrames > 1) {
        printf("timestamp step: min %.3f ms  max %.3f ms\n", aTsMin / 10000.0, aTsMax / 10000.0);
        printf("peak: %.1f dBFS   rms: %.1f dBFS\n", aPeak > 0 ? 20 * log10(aPeak) : -999.0,
               aSq > 0 ? 10 * log10(aSq / aSamples) : -999.0);
        printf("audio duration received: %.3f s over %.3f s\n", (double)aSamples / ch / sr, elapsed);
    }
    if (firstVTs >= 0 && firstATs >= 0) printf("first timestamps: video %.1f ms, audio %.1f ms\n", firstVTs / 10000.0, firstATs / 10000.0);
    if (dumped) printf("frame saved to %s\n", bmp);
    omt_receive_destroy(rx);
    return 0;
}
