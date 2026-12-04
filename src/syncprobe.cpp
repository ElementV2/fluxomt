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
    // only the new camera pictures (a repeat says nothing about motion)
    std::vector<int> fresh;
    for (int i = 0; i < (int)p.size(); i++)
        if (p[i].motion >= 0) fresh.push_back(i);
    if (fresh.size() < 8) return 0;
    // the camera's own pace: the usual time from one of its pictures to the next (their
    // timestamps are those of the stream's pictures they went out in, a few ms off each)
    std::vector<float> gaps;
    for (size_t k = 0; k + 1 < fresh.size(); k++) gaps.push_back((float)(p[fresh[k + 1]].ts - p[fresh[k]].ts));
    const double pace = Percentile(gaps, 0.5);
    if (pace <= 0) return 0;
    // the motion `steps` camera pictures after picture `a`; a picture missing there is one where
    // nothing moved (it was taken for a repeat)
    auto motionAt = [&](int a, int steps) {
        const double want = (double)p[fresh[a]].ts + steps * pace;
        for (int k = a; k < (int)fresh.size() && (double)p[fresh[k]].ts <= want + pace / 2; k++)
            if (std::fabs((double)p[fresh[k]].ts - want) < pace / 2) return p[fresh[k]].motion;
        return 0.0f;
    };
    // The hands meeting: where the motion falls the most, from hands coming together (two
    // pictures) to hands at rest (two pictures), one picture in between. The search does not
    // lean on the sound: a microphone far behind the camera, or ahead of it, finds the same fall.
    const int64_t from = soundTs - 400 * 10'000, to = soundTs + 300 * 10'000;
    int best = -1;
    float bestHigh = 0, bestLow = 0;
    for (int a = 1; a < (int)fresh.size(); a++) {
        const int64_t t = p[fresh[a]].ts;
        if (t < from || t > to) continue;
        if ((double)(t - p[fresh[a - 1]].ts) > pace * 1.5) continue;     // not two pictures in a row
        const float high = (p[fresh[a - 1]].motion + p[fresh[a]].motion) / 2;
        const float low = (motionAt(a, 2) + motionAt(a, 3)) / 2;
        if (high < 0.004f || low > high * 0.5f) continue;
        if (best < 0 || high - low > bestHigh - bestLow) { best = a; bestHigh = high; bestLow = low; }
    }
    if (best < 0) return 0;
    // The picture in between holds what was left of the way: all of it, the hands met at its
    // instant; none, at the instant of the picture before.
    const float part = std::clamp((motionAt(best, 1) - bestLow) / (bestHigh - bestLow), 0.0f, 1.0f);
    // the instant of picture `best` on the camera's pace, from its neighbours
    std::vector<double> at;
    for (int k = std::max(0, best - 4); k < std::min((int)fresh.size(), best + 3); k++) {
        const double d = (double)(p[fresh[k]].ts - p[fresh[best]].ts);
        at.push_back((double)p[fresh[k]].ts - std::round(d / pace) * pace);
    }
    std::sort(at.begin(), at.end());
    return (int64_t)(at[at.size() / 2] + part * pace);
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
    for (int i = 0; i < kProbeStrips; i++) { p.strip[i] = s.strip[i]; p.why[i] = s.enabled[i] ? StripPlan::NotMeasured : StripPlan::Off; }
    const bool usePc = s.havePc && s.pcStrip >= 0;
    bool useMic[kProbeStrips] = {}, anyMic = false;
    for (int i = 0; i < kProbeStrips; i++) { useMic[i] = s.haveMic[i] && s.enabled[i] && !s.pcSound[i]; anyMic = anyMic || useMic[i]; }
    if (!usePc && !anyMic) return p;
    p.fine = !usePc || std::fabs(s.pc) <= 15;
    for (int i = 0; i < kProbeStrips; i++) p.fine = p.fine && (!useMic[i] || std::fabs(s.mic[i]) <= 15);
    if (p.fine) return p;
    // lateness of each against the picture as captured, the current delays taken out
    const double Lp = usePc ? s.pc - s.strip[s.pcStrip] + s.picture : 0;
    double Lm[kProbeStrips] = {};
    for (int i = 0; i < kProbeStrips; i++)
        if (useMic[i]) Lm[i] = s.mic[i] - s.strip[i] + s.picture + (s.overlayCamera ? s.overlay : 0);
    const int ov = s.overlayCamera ? s.overlay : 0;      // the camera's own delay stays as it is
    // the picture waits for the latest of them
    double S = 0;
    if (usePc) S = std::max(S, Lp);
    for (int i = 0; i < kProbeStrips; i++)
        if (useMic[i]) S = std::max(S, Lm[i] - ov);
    p.picture = std::clamp((int)std::lround(S), 0, 500);
    if (usePc) { p.strip[s.pcStrip] = std::clamp((int)std::lround(p.picture - Lp), 0, 500); p.why[s.pcStrip] = StripPlan::Measured; }
    for (int i = 0; i < kProbeStrips; i++)
        if (useMic[i]) { p.strip[i] = std::clamp((int)std::lround(ov + p.picture - Lm[i]), 0, 500); p.why[i] = StripPlan::Measured; }
    for (int i = 0; i < kProbeStrips; i++) {
        if (!s.enabled[i] || p.why[i] == StripPlan::Measured) continue;
        if (s.pcSound[i] && usePc) { p.strip[i] = p.strip[s.pcStrip]; p.why[i] = StripPlan::SamePath; continue; }
        // not measured: it keeps its place against the picture (what was in sync stays so)
        p.strip[i] = std::clamp(s.strip[i] + (p.picture - s.picture), 0, 500);
    }
    return p;
}
