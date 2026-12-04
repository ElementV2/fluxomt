#include "scale.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <functional>
#include <mutex>
#include <thread>

namespace {

// Splits rows [0, rows) into bands and runs them on a few persistent worker threads. The caller
// takes bands too, so the work never waits for a worker to be scheduled; small jobs (less than
// two bands' worth of elements) run on the caller alone and wake nobody.
class RowPool {
public:
    static RowPool& Get() { static RowPool pool; return pool; }
    void Run(int rows, size_t elements, const std::function<void(int, int)>& fn) {
        const int bands = (int)std::min<size_t>({ (size_t)workers_ + 1, elements / kBandElements, (size_t)std::max(1, rows) });
        if (bands <= 1) { fn(0, rows); return; }
        std::lock_guard<std::mutex> one(run_);      // one job at a time
        std::unique_lock<std::mutex> lock(mx_);
        job_ = &fn; rows_ = rows; bands_ = bands; next_ = 0; left_ = bands;
        lock.unlock();
        for (int i = 1; i < bands; i++) cv_.notify_one();
        lock.lock();
        Pull(lock);
        done_.wait(lock, [&] { return left_ == 0; });
        job_ = nullptr;
    }
private:
    static constexpr size_t kBandElements = 200'000;
    RowPool() {
        workers_ = (int)std::clamp(std::thread::hardware_concurrency() / 2, 1u, 7u);
        for (int i = 0; i < workers_; i++) std::thread([this] { Loop(); }).detach();
    }
    // Takes bands until none is left. Called and returns with the lock held.
    void Pull(std::unique_lock<std::mutex>& lock) {
        while (job_ && next_ < bands_) {
            const int band = next_++;
            const std::function<void(int, int)>* job = job_;
            const int y0 = (int)((int64_t)rows_ * band / bands_), y1 = (int)((int64_t)rows_ * (band + 1) / bands_);
            lock.unlock();
            (*job)(y0, y1);
            lock.lock();
            if (--left_ == 0) done_.notify_all();
        }
    }
    void Loop() {
        SetThreadDescription(GetCurrentThread(), L"FluxOMT scaler");
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);    // same as the thread it helps
        std::unique_lock<std::mutex> lock(mx_);
        for (;;) {
            cv_.wait(lock, [&] { return job_ && next_ < bands_; });
            Pull(lock);
        }
    }
    std::mutex mx_, run_;
    std::condition_variable cv_, done_;
    const std::function<void(int, int)>* job_ = nullptr;
    int workers_ = 1, rows_ = 0, bands_ = 0, next_ = 0, left_ = 0;
};
void ForRows(int rows, size_t elements, const std::function<void(int, int)>& fn) { RowPool::Get().Run(rows, elements, fn); }

// Halves the width: each output element is the average of two neighbours.
void HalveWidth(const uint8_t* src, int sw, int sh, int sstride, int comps, std::vector<uint8_t>& out, int& ow, int& ostride) {
    ow = sw / 2;
    ostride = ow * comps;
    out.resize((size_t)ostride * sh);
    uint8_t* base = out.data();
    const int w = ow, os = ostride;
    ForRows(sh, (size_t)sh * ow * comps, [&](int y0, int y1) {
        for (int y = y0; y < y1; y++) {
            const uint8_t* s = src + (size_t)y * sstride;
            uint8_t* d = base + (size_t)y * os;
            for (int x = 0; x < w; x++)
                for (int c = 0; c < comps; c++)
                    d[x * comps + c] = (uint8_t)((s[(2 * x) * comps + c] + s[(2 * x + 1) * comps + c] + 1) >> 1);
        }
    });
}

// Halves the height: each output row is the average of two rows.
void HalveHeight(const uint8_t* src, int sw, int sh, int sstride, int comps, std::vector<uint8_t>& out, int& oh, int& ostride) {
    oh = sh / 2;
    ostride = sw * comps;
    out.resize((size_t)ostride * oh);
    uint8_t* base = out.data();
    const int os = ostride;
    ForRows(oh, (size_t)oh * ostride, [&](int y0, int y1) {
        for (int y = y0; y < y1; y++) {
            const uint8_t* a = src + (size_t)(2 * y) * sstride;
            const uint8_t* b = a + sstride;
            uint8_t* d = base + (size_t)y * os;
            for (int i = 0; i < os; i++) d[i] = (uint8_t)((a[i] + b[i] + 1) >> 1);
        }
    });
}

void Fill(uint8_t* dst, int w, int h, int stride, int comps, const uint8_t* value) {
    for (int y = 0; y < h; y++) {
        uint8_t* d = dst + (size_t)y * stride;
        for (int x = 0; x < w; x++) std::memcpy(d + (size_t)x * comps, value, comps);
    }
}

} // namespace

void ScalePlane(const uint8_t* src, int sw, int sh, int sstride, int comps,
                uint8_t* dst, int dw, int dh, int dstride) {
    if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;
    // exact 2:1 reductions first, per axis
    thread_local std::vector<uint8_t> a, b;
    const uint8_t* cur = src;
    int cw = sw, ch = sh, cs = sstride;
    bool useA = true;
    while (cw >= 2 * dw) {
        std::vector<uint8_t>& t = useA ? a : b;
        int ow = 0, os = 0;
        HalveWidth(cur, cw, ch, cs, comps, t, ow, os);
        cur = t.data(); cw = ow; cs = os; useA = !useA;
    }
    while (ch >= 2 * dh) {
        std::vector<uint8_t>& t = useA ? a : b;
        int oh = 0, os = 0;
        HalveHeight(cur, cw, ch, cs, comps, t, oh, os);
        cur = t.data(); ch = oh; cs = os; useA = !useA;
    }
    if (cw == dw && ch == dh) {
        for (int y = 0; y < dh; y++) std::memcpy(dst + (size_t)y * dstride, cur + (size_t)y * cs, (size_t)dw * comps);
        return;
    }
    // then bilinear, 8-bit fixed-point weights, sampling at pixel centres
    thread_local std::vector<int> xi, xf;
    xi.resize(dw); xf.resize(dw);
    for (int x = 0; x < dw; x++) {
        const double sx = std::clamp((x + 0.5) * cw / dw - 0.5, 0.0, (double)(cw - 1));
        int x0 = (int)sx;
        if (x0 >= cw - 1) x0 = std::max(0, cw - 2);
        xi[x] = x0;
        xf[x] = cw > 1 ? (int)((sx - x0) * 256.0 + 0.5) : 0;
    }
    const int x1off = cw > 1 ? comps : 0;
    const int* xiP = xi.data();
    const int* xfP = xf.data();
    ForRows(dh, (size_t)dh * dw * comps, [&](int ya, int yb) {
    for (int y = ya; y < yb; y++) {
        const double sy = std::clamp((y + 0.5) * ch / dh - 0.5, 0.0, (double)(ch - 1));
        int y0 = (int)sy;
        if (y0 >= ch - 1) y0 = std::max(0, ch - 2);
        const int fy = ch > 1 ? (int)((sy - y0) * 256.0 + 0.5) : 0;
        const uint8_t* r0 = cur + (size_t)y0 * cs;
        const uint8_t* r1 = ch > 1 ? r0 + cs : r0;
        uint8_t* d = dst + (size_t)y * dstride;
        for (int x = 0; x < dw; x++) {
            const int o = xiP[x] * comps, fx = xfP[x];
            for (int c = 0; c < comps; c++) {
                const int top = r0[o + c] * (256 - fx) + r0[o + x1off + c] * fx;
                const int bot = r1[o + c] * (256 - fx) + r1[o + x1off + c] * fx;
                d[x * comps + c] = (uint8_t)((top * (256 - fy) + bot * fy + 32768) >> 16);
            }
        }
    }
    });
}

bool ScaleFrame(const uint8_t* src, int sw, int sh, int sstride, PixFmt fmt, int dw, int dh,
                std::vector<uint8_t>& out, int& outStride, PixFmt& outFmt) {
    dw &= ~1; dh &= ~1;
    if (sw < 2 || sh < 2 || dw < 16 || dh < 16) return false;
    // fit, proportions kept, even sizes and offsets (chroma is subsampled)
    const double k = std::min((double)dw / sw, (double)dh / sh);
    const int rw = std::clamp((int)(sw * k + 0.5) & ~1, 2, dw), rh = std::clamp((int)(sh * k + 0.5) & ~1, 2, dh);
    const int ox = ((dw - rw) / 2) & ~1, oy = ((dh - rh) / 2) & ~1;
    static const uint8_t yBlack = 16, cBlack = 128;
    const bool bars = rw != dw || rh != dh;     // the picture does not fill the frame: paint the rest black

    switch (fmt) {
    case PixFmt::NV12:
    case PixFmt::YV12:
    case PixFmt::I420: {
        // planar 4:2:0 in, YV12 out (V plane first, as OMT takes it)
        outFmt = PixFmt::YV12;
        outStride = dw;
        const size_t ySize = (size_t)dw * dh, cSize = (size_t)(dw / 2) * (dh / 2);
        out.resize(ySize + 2 * cSize);
        uint8_t* yDst = out.data();
        uint8_t* vDst = yDst + ySize;
        uint8_t* uDst = vDst + cSize;
        if (bars) {
            std::memset(yDst, yBlack, ySize);
            std::memset(vDst, cBlack, 2 * cSize);
        }
        ScalePlane(src, sw, sh, sstride, 1, yDst + (size_t)oy * dw + ox, rw, rh, dw);
        const uint8_t* chroma = src + (size_t)sstride * sh;
        const int cw = sw / 2, chh = sh / 2;
        uint8_t* uOut = uDst + (size_t)(oy / 2) * (dw / 2) + ox / 2;
        uint8_t* vOut = vDst + (size_t)(oy / 2) * (dw / 2) + ox / 2;
        if (fmt == PixFmt::NV12) {
            thread_local std::vector<uint8_t> uv;
            uv.resize((size_t)(rw / 2) * (rh / 2) * 2);
            ScalePlane(chroma, cw, chh, sstride, 2, uv.data(), rw / 2, rh / 2, rw);
            for (int y = 0; y < rh / 2; y++)
                for (int x = 0; x < rw / 2; x++) {
                    uOut[(size_t)y * (dw / 2) + x] = uv[(size_t)y * rw + 2 * x];
                    vOut[(size_t)y * (dw / 2) + x] = uv[(size_t)y * rw + 2 * x + 1];
                }
        } else {
            const int cs = sstride / 2;
            const uint8_t* p1 = chroma;
            const uint8_t* p2 = chroma + (size_t)cs * chh;
            const uint8_t* uSrc = fmt == PixFmt::YV12 ? p2 : p1;
            const uint8_t* vSrc = fmt == PixFmt::YV12 ? p1 : p2;
            ScalePlane(uSrc, cw, chh, cs, 1, uOut, rw / 2, rh / 2, dw / 2);
            ScalePlane(vSrc, cw, chh, cs, 1, vOut, rw / 2, rh / 2, dw / 2);
        }
        return true;
    }
    case PixFmt::YUY2:
    case PixFmt::UYVY: {
        // packed 4:2:2 in: split into planes, resize each, pack as UYVY
        outFmt = PixFmt::UYVY;
        outStride = dw * 2;
        thread_local std::vector<uint8_t> ys, us, vs, yd, ud, vd;
        ys.resize((size_t)sw * sh); us.resize((size_t)(sw / 2) * sh); vs.resize((size_t)(sw / 2) * sh);
        const bool yuy2 = fmt == PixFmt::YUY2;
        uint8_t* yp = ys.data(); uint8_t* up = us.data(); uint8_t* vp = vs.data();
        ForRows(sh, (size_t)sh * sw * 2, [&](int y0, int y1) {
            for (int y = y0; y < y1; y++) {
                const uint8_t* s = src + (size_t)y * sstride;
                for (int x = 0; x < sw / 2; x++) {
                    const uint8_t* p = s + 4 * x;
                    yp[(size_t)y * sw + 2 * x] = yuy2 ? p[0] : p[1];
                    yp[(size_t)y * sw + 2 * x + 1] = yuy2 ? p[2] : p[3];
                    up[(size_t)y * (sw / 2) + x] = yuy2 ? p[1] : p[0];
                    vp[(size_t)y * (sw / 2) + x] = yuy2 ? p[3] : p[2];
                }
            }
        });
        yd.resize((size_t)rw * rh); ud.resize((size_t)(rw / 2) * rh); vd.resize((size_t)(rw / 2) * rh);
        ScalePlane(ys.data(), sw, sh, sw, 1, yd.data(), rw, rh, rw);
        ScalePlane(us.data(), sw / 2, sh, sw / 2, 1, ud.data(), rw / 2, rh, rw / 2);
        ScalePlane(vs.data(), sw / 2, sh, sw / 2, 1, vd.data(), rw / 2, rh, rw / 2);
        out.resize((size_t)outStride * dh);
        const uint8_t black[4] = { cBlack, yBlack, cBlack, yBlack };
        if (bars) Fill(out.data(), dw / 2, dh, outStride, 4, black);
        uint8_t* ob = out.data();
        const int ostr = outStride;
        const uint8_t* ydp = yd.data(); const uint8_t* udp = ud.data(); const uint8_t* vdp = vd.data();
        ForRows(rh, (size_t)rh * rw * 2, [&](int y0, int y1) {
            for (int y = y0; y < y1; y++) {
                uint8_t* d = ob + (size_t)(y + oy) * ostr + (size_t)ox * 2;
                for (int x = 0; x < rw / 2; x++) {
                    d[4 * x] = udp[(size_t)y * (rw / 2) + x];
                    d[4 * x + 1] = ydp[(size_t)y * rw + 2 * x];
                    d[4 * x + 2] = vdp[(size_t)y * (rw / 2) + x];
                    d[4 * x + 3] = ydp[(size_t)y * rw + 2 * x + 1];
                }
            }
        });
        return true;
    }
    case PixFmt::BGRX: {
        outFmt = PixFmt::BGRX;
        outStride = dw * 4;
        out.resize((size_t)outStride * dh);
        if (bars) std::memset(out.data(), 0, out.size());
        ScalePlane(src, sw, sh, sstride, 4, out.data() + (size_t)oy * outStride + (size_t)ox * 4, rw, rh, outStride);
        return true;
    }
    }
    return false;
}

namespace {
inline uint8_t Clip(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }
} // namespace

void MakeThumbnail(const uint8_t* src, int w, int h, int pitch, PixFmt fmt, int colorSpace, int outW, int outH,
                   int maxW, int maxH, std::vector<uint8_t>& bgra, int& tw, int& th) {
    tw = th = 0;
    if (!src || w < 2 || h < 2 || maxW < 2 || maxH < 2) return;
    // the box: the output's proportions, as large as fits
    const double box = outW > 0 && outH > 0 ? (double)outW / outH : (double)w / h;
    tw = maxW; th = (int)(maxW / box + 0.5);
    if (th > maxH) { th = maxH; tw = (int)(maxH * box + 0.5); }
    tw = std::max(tw, 2); th = std::max(th, 2);
    bgra.assign((size_t)tw * th * 4, 0);
    // the picture inside it
    const double k = std::min((double)tw / w, (double)th / h);
    const int pw = std::max(1, (int)(w * k + 0.5)), ph = std::max(1, (int)(h * k + 0.5));
    const int ox = (tw - pw) / 2, oy = (th - ph) / 2;
    // limited-range YUV to RGB (16.16 fixed point)
    const bool bt709 = colorSpace != 601;
    const int cRV = bt709 ? 117504 : 104597, cGU = bt709 ? 13954 : 25675, cGV = bt709 ? 34903 : 53279, cBU = bt709 ? 138453 : 132201;
    const uint8_t* planeU = nullptr;
    const uint8_t* planeV = nullptr;
    const size_t ySize = (size_t)pitch * h, cPitch = (size_t)pitch / 2, cSize = cPitch * (h / 2);
    if (fmt == PixFmt::YV12) { planeV = src + ySize; planeU = planeV + cSize; }
    if (fmt == PixFmt::I420) { planeU = src + ySize; planeV = planeU + cSize; }
    for (int y = 0; y < ph; y++) {
        const int sy = std::min(h - 1, (int)((y + 0.5) * h / ph));
        const uint8_t* row = src + (size_t)sy * pitch;
        uint8_t* d = bgra.data() + ((size_t)(y + oy) * tw + ox) * 4;
        for (int x = 0; x < pw; x++, d += 4) {
            const int sx = std::min(w - 1, (int)((x + 0.5) * w / pw));
            int Y = 16, U = 128, V = 128;
            switch (fmt) {
            case PixFmt::BGRX: { const uint8_t* p = row + (size_t)sx * 4; d[0] = p[0]; d[1] = p[1]; d[2] = p[2]; d[3] = 255; continue; }
            case PixFmt::UYVY: { const uint8_t* p = row + (size_t)(sx & ~1) * 2; U = p[0]; V = p[2]; Y = p[(sx & 1) ? 3 : 1]; break; }
            case PixFmt::YUY2: { const uint8_t* p = row + (size_t)(sx & ~1) * 2; U = p[1]; V = p[3]; Y = p[(sx & 1) ? 2 : 0]; break; }
            case PixFmt::NV12: { Y = row[sx]; const uint8_t* c = src + ySize + (size_t)(sy / 2) * pitch + (size_t)(sx / 2) * 2; U = c[0]; V = c[1]; break; }
            case PixFmt::YV12:
            case PixFmt::I420: { Y = row[sx]; const size_t at = (size_t)(sy / 2) * cPitch + sx / 2; U = planeU[at]; V = planeV[at]; break; }
            }
            const int c = (Y - 16) * 76309, u = U - 128, v = V - 128;
            d[2] = Clip((c + cRV * v + 32768) >> 16);
            d[1] = Clip((c - cGU * u - cGV * v + 32768) >> 16);
            d[0] = Clip((c + cBU * u + 32768) >> 16);
            d[3] = 255;
        }
    }
}
