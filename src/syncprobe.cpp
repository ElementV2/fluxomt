#include "syncprobe.h"
#include <algorithm>
#include <cmath>

namespace {

constexpr int kGridW = 32, kGridH = 18;
constexpr int kSub = 120;                       // 2.5 ms at 48 kHz
constexpr int64_t kTicks = 10'000'000;
constexpr size_t kMaxPictures = 60 * 120, kMaxSounds = 400 * 120;    // two minutes

float Luma(const uint8_t* d, int x, int y, int pitch, PixFmt f) {
    const uint8_t* row = d + (size_t)y * pitch;
    switch (f) {
    case PixFmt::UYVY: return row[x * 2 + 1] / 255.0f;
    case PixFmt::YUY2: return row[x * 2] / 255.0f;
    case PixFmt::BGRX: return (0.0722f * row[x * 4] + 0.7152f * row[x * 4 + 1] + 0.2126f * row[x * 4 + 2]) / 255.0f;
    default:           return row[x] / 255.0f;              // planar: the Y plane comes first
    }
}

float Percentile(std::vector<float> v, double q) {
    if (v.empty()) return 0;
    const size_t k = std::min(v.size() - 1, (size_t)(q * (v.size() - 1)));
    std::nth_element(v.begin(), v.begin() + k, v.end());
    return v[k];
}

} // namespace

void SyncProbe::SetCameraRect(const RECT& r) { std::lock_guard<std::mutex> lock(mx_); camera_ = r; }

void SyncProbe::Clear() {
    std::lock_guard<std::mutex> lock(mx_);
    pictures_.clear();
    for (auto& s : sounds_) s.clear();
    lastGrid_.clear();
}

void SyncProbe::Video(const uint8_t* data, int w, int h, int pitch, PixFmt fmt, int64_t ts, int64_t shown) {
    if (!data || w < kGridW || h < kGridH) return;
    // a 32 x 18 grid of brightness, 9 samples per cell
    std::vector<float> g(kGridW * kGridH);
    for (int cy = 0; cy < kGridH; cy++)
        for (int cx = 0; cx < kGridW; cx++) {
            float sum = 0;
            for (int sy = 0; sy < 3; sy++)
                for (int sx = 0; sx < 3; sx++) {
                    const int x = std::min(w - 1, (int)((cx + (sx + 0.5f) / 3) * w / kGridW));
                    const int y = std::min(h - 1, (int)((cy + (sy + 0.5f) / 3) * h / kGridH));
                    sum += Luma(data, x, y, pitch, fmt);
                }
            g[cy * kGridW + cx] = sum / 9;
        }
    std::lock_guard<std::mutex> lock(mx_);
    const bool split = camera_.right > camera_.left && camera_.bottom > camera_.top;
    float screen = 0, camera = 0, motion = 0, change = 0;
    int ns = 0, nc = 0;
    for (int cy = 0; cy < kGridH; cy++)
        for (int cx = 0; cx < kGridW; cx++) {
            const int i = cy * kGridW + cx;
            const float px = (cx + 0.5f) * w / kGridW, py = (cy + 0.5f) * h / kGridH;
            const bool inCamera = !split || (px >= camera_.left && px < camera_.right && py >= camera_.top && py < camera_.bottom);
            const float d = lastGrid_.empty() ? 0.0f : std::fabs(g[i] - lastGrid_[i]);
            change += d;
            if (!split || !inCamera) { screen += g[i]; ns++; }
            if (inCamera) { camera += g[i]; motion += d; nc++; }
        }
    // the same picture sent again (a still screen, a camera slower than the stream): not a new one
    if (!lastGrid_.empty() && change < 0.25f / 255.0f * g.size()) return;
    // The camera part unchanged (the camera slower than the stream, the screen alone moved):
    // the same camera picture, its motion unknown rather than zero. Its last picture is kept
    // for the comparison with the next new one.
    const bool cameraRepeat = !lastGrid_.empty() && nc > 0 && motion < 0.25f / 255.0f * nc;
    if (cameraRepeat) {
        for (int i = 0; i < (int)g.size(); i++) {
            const float px = (i % kGridW + 0.5f) * w / kGridW, py = (i / kGridW + 0.5f) * h / kGridH;
            const bool inCamera = !split || (px >= camera_.left && px < camera_.right && py >= camera_.top && py < camera_.bottom);
            if (inCamera) g[i] = lastGrid_[i];
        }
    }
    lastGrid_ = std::move(g);
    if (pictures_.size() >= kMaxPictures) return;
    pictures_.push_back({ ts, ns ? screen / ns : 0.0f, nc ? camera / nc : 0.0f, cameraRepeat ? -1.0f : (nc ? motion / nc : 0.0f), shown });
}

void SyncProbe::Audio(int strip, const float* x, int frames, int64_t ts) {
    if (strip < 0 || strip >= kProbeStrips || !x) return;
    const double coeff = 2.0 * std::cos(2.0 * 3.14159265358979 * 3150.0 / 48000.0);
    std::lock_guard<std::mutex> lock(mx_);
    auto& out = sounds_[strip];
    for (int b = 0; b + kSub <= frames; b += kSub) {
        double s1 = 0, s2 = 0, e = 0;
        for (int i = 0; i < kSub; i++) {
            const double m = 0.5 * (x[2 * (b + i)] + x[2 * (b + i) + 1]);
            const double s0 = m + coeff * s1 - s2;
            s2 = s1; s1 = s0;
            e += m * m;
        }
        const double amp = 2.0 * std::sqrt(std::max(0.0, s1 * s1 + s2 * s2 - coeff * s1 * s2)) / kSub;
        if (out.size() < kMaxSounds) out.push_back({ ts + (int64_t)b * kTicks / 48000, (float)amp, (float)std::sqrt(e / kSub) });
    }
}

std::vector<SyncProbe::Picture> SyncProbe::Pictures() const { std::lock_guard<std::mutex> lock(mx_); return pictures_; }
std::vector<SyncProbe::Sound> SyncProbe::Sounds(int strip) const {
    std::lock_guard<std::mutex> lock(mx_);
    return strip >= 0 && strip < kProbeStrips ? sounds_[strip] : std::vector<Sound>();
}

// ---------------------------------------------------------------- analysis

namespace {
// Rising crossings of `thr`, re-armed below `rearm`, at least `gap` apart.
template <class T, class Get>
std::vector<int64_t> Crossings(const std::vector<T>& v, Get get, float thr, float rearm, int64_t gap) {
    std::vector<int64_t> out;
    bool armed = false;
    int64_t last = INT64_MIN / 2;
    for (const T& e : v) {
        const float x = get(e);
        if (x < rearm) armed = true;
        if (armed && x >= thr && e.ts - last >= gap) { out.push_back(e.ts); last = e.ts; armed = false; }
    }
    return out;
}
} // namespace

std::vector<int64_t> FlashOnsets(const std::vector<SyncProbe::Picture>& p, bool cameraPart, int64_t gap) {
    if (p.size() < 10) return {};
    std::vector<float> v;
    for (const auto& e : p) v.push_back(cameraPart ? e.camera : e.screen);
    const float lo = Percentile(v, 0.2), hi = Percentile(v, 0.98);
    // a filmed screen flashes less than the screen itself, but still clearly
    if (hi - lo < (cameraPart ? 0.06f : 0.15f)) return {};
    const float thr = (lo + hi) / 2, rearm = lo + (hi - lo) * 0.3f;
    // The screen's flashes are timed by when Windows presented the picture, when known: that is
    // the picture's timestamp, except for a lone change behind pictures already sent, stamped a
    // little late so that timestamps keep moving forward (what the stream carries on a screen in
    // motion is the presentation time).
    std::vector<int64_t> out;
    bool armed = false;
    int64_t last = INT64_MIN / 2;
    for (const auto& e : p) {
        const float x = cameraPart ? e.camera : e.screen;
        if (x < rearm) armed = true;
        if (armed && x >= thr && e.ts - last >= gap) { out.push_back(!cameraPart && e.shown ? e.shown : e.ts); last = e.ts; armed = false; }
    }
    return out;
}

std::vector<int64_t> BeepOnsets(const std::vector<SyncProbe::Sound>& s, int64_t gap) {
    if (s.size() < 100) return {};
    std::vector<float> v;
    for (const auto& e : s) v.push_back(e.tone);
    const float floor = Percentile(v, 0.5), peak = Percentile(v, 0.995);
    // a microphone far from the loudspeakers hears the beeps faintly: what counts is that they
    // stand well clear of what it hears the rest of the time
    if (peak < std::max(0.0004f, floor * 10)) return {};
    const float thr = std::max({ 0.0003f, floor * 6, peak * 0.25f });
    return Crossings(s, [](const SyncProbe::Sound& e) { return e.tone; }, thr, thr * 0.5f, gap);
}

std::vector<int64_t> ClapOnsets(const std::vector<SyncProbe::Sound>& s, int64_t gap) {
    if (s.size() < 100) return {};
    std::vector<float> v;
    for (const auto& e : s) v.push_back(e.level);
    const float floor = Percentile(v, 0.5), peak = Percentile(v, 0.998);
    if (peak < std::max(0.01f, floor * 12)) return {};
    const float thr = std::max({ 0.005f, floor * 10, peak * 0.2f });
    return Crossings(s, [](const SyncProbe::Sound& e) { return e.level; }, thr, thr * 0.4f, gap);
}

int64_t ClapContact(const std::vector<SyncProbe::Picture>& p, int64_t soundTs) {
    const int64_t from = soundTs - 400 * 10'000, to = soundTs + 300 * 10'000;
    // only the new camera pictures (a repeat says nothing about motion)
    std::vector<int> fresh;
    std::vector<float> all;
    for (int i = 0; i < (int)p.size(); i++)
        if (p[i].motion >= 0) { fresh.push_back(i); all.push_back(p[i].motion); }
    const float typical = Percentile(all, 0.5);
    // the hands coming together: the strongest motion just before (or at) the sound
    int peak = -1;
    for (int k = 0; k < (int)fresh.size(); k++) {
        const auto& e = p[fresh[k]];
        if (e.ts < from || e.ts > soundTs + 50 * 10'000) continue;
        if (peak < 0 || e.motion > p[fresh[peak]].motion) peak = k;
    }
    if (peak < 0 || p[fresh[peak]].motion < std::max(0.004f, typical * 2.5f)) return 0;
    // then the first picture where they have stopped: the meeting is between it and the one before
    const auto& top = p[fresh[peak]];
    for (int k = peak + 1; k < (int)fresh.size(); k++) {
        const auto& e = p[fresh[k]];
        if (e.ts > to || e.ts - top.ts > 250 * 10'000) break;
        if (e.motion < top.motion * 0.5f) return (p[fresh[k - 1]].ts + e.ts) / 2;
    }
    return 0;
}

SyncResult PairEvents(const std::vector<int64_t>& pictures, const std::vector<int64_t>& sounds,
                      const std::vector<int64_t>& realDelta, int64_t window, int wanted) {
    SyncResult r;
    r.wanted = wanted;
    std::vector<double> d;
    for (size_t k = 0; k < pictures.size(); k++) {
        int64_t best = 0;
        bool found = false;
        for (int64_t s : sounds) {
            const int64_t diff = s - pictures[k] - (k < realDelta.size() ? realDelta[k] : 0);
            if (std::llabs(diff) > window) continue;
            if (!found || std::llabs(diff) < std::llabs(best)) { best = diff; found = true; }
        }
        if (found) d.push_back(best / 10'000.0);
    }
    r.pairs = (int)d.size();
    if (r.pairs < std::max(3, (wanted * 6 + 9) / 10)) {
        r.why = r.pairs == 0 ? L"aucun repère trouvé" : L"trop peu de repères trouvés (" + std::to_wstring(r.pairs) + L" sur " + std::to_wstring(wanted) + L")";
        return r;
    }
    std::vector<double> s = d;
    std::nth_element(s.begin(), s.begin() + s.size() / 2, s.end());
    r.offsetMs = s[s.size() / 2];
    std::vector<double> dev;
    for (double x : d) dev.push_back(std::fabs(x - r.offsetMs));
    std::nth_element(dev.begin(), dev.begin() + dev.size() / 2, dev.end());
    r.spreadMs = dev[dev.size() / 2];
    r.ok = r.spreadMs <= 25.0;
    if (!r.ok) r.why = L"mesures trop dispersées";
    return r;
}

SyncPlan PlanSync(const SyncState& s) {
    SyncPlan p;
    p.picture = s.picture;
    p.overlay = s.overlay;
    for (int i = 0; i < kProbeStrips; i++) { p.strip[i] = s.strip[i]; p.why[i] = s.enabled[i] ? StripPlan::NotMeasured : StripPlan::Off; }
    const bool usePc = s.havePc && s.pcStrip >= 0, useMic = s.haveMic && s.micStrip >= 0;
    if (!usePc && !useMic) return p;
    p.fine = (!usePc || std::fabs(s.pc) <= 15) && (!useMic || std::fabs(s.mic) <= 15) && (!s.haveOverlay || std::fabs(s.overlayVsScreen) <= 15);
    if (p.fine) return p;
    // lateness of each against the picture as captured, the current delays taken out
    const double Lp = usePc ? s.pc - s.strip[s.pcStrip] + s.picture : 0;
    const double Lc = s.haveOverlay ? s.overlayVsScreen - s.overlay : 0;
    const double Lm = useMic ? s.mic - s.strip[s.micStrip] + s.picture + (s.overlayCamera ? s.overlay : 0) : 0;
    const int ov = s.overlayCamera ? (s.haveOverlay ? (int)std::lround(std::max(0.0, -Lc)) : s.overlay) : 0;
    double S = 0;
    if (usePc) S = std::max(S, Lp);
    if (useMic) S = std::max(S, Lm - ov);
    p.picture = std::clamp((int)std::lround(S), 0, 500);
    p.overlay = std::clamp(ov, 0, 500);
    if (usePc) { p.strip[s.pcStrip] = std::clamp((int)std::lround(p.picture - Lp), 0, 500); p.why[s.pcStrip] = StripPlan::Measured; }
    if (useMic) { p.strip[s.micStrip] = std::clamp((int)std::lround(ov + p.picture - Lm), 0, 500); p.why[s.micStrip] = StripPlan::Measured; }
    for (int i = 0; i < kProbeStrips; i++) {
        if (!s.enabled[i] || p.why[i] == StripPlan::Measured) continue;
        if (s.pcSound[i] && usePc) { p.strip[i] = p.strip[s.pcStrip]; p.why[i] = StripPlan::SamePath; continue; }
        // not measured: it keeps its place against the picture (what was in sync stays so)
        p.strip[i] = std::clamp(s.strip[i] + (p.picture - s.picture), 0, 500);
    }
    return p;
}
