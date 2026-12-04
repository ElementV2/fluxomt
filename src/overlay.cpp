#include "overlay.h"
#include <objbase.h>
#include <algorithm>
#include <cmath>

OverlayCamera::OverlayCamera() {
    wake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    abort_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    thread_ = std::thread([this] { Run(); });
}

OverlayCamera::~OverlayCamera() {
    { std::lock_guard<std::mutex> lock(mx_); quit_ = true; }
    SetEvent(abort_);
    SetEvent(wake_);
    if (thread_.joinable()) thread_.join();
    CloseHandle(wake_);
    CloseHandle(abort_);
}

void OverlayCamera::SetDevice(const std::wstring& id) {
    { std::lock_guard<std::mutex> lock(mx_); if (id_ == id) return; id_ = id; }
    SetEvent(abort_);           // an Open() under way for the previous device gives up
    SetEvent(wake_);
}
std::wstring OverlayCamera::Device() const { std::lock_guard<std::mutex> lock(mx_); return id_; }

void OverlayCamera::SetActive(bool active) {
    { std::lock_guard<std::mutex> lock(mx_); if (active_ == active) return; active_ = active; }
    if (!active) SetEvent(abort_);
    SetEvent(wake_);
}

bool OverlayCamera::Frame(uint64_t& seq, std::vector<uint8_t>& buf, CameraFrame& frame) {
    std::lock_guard<std::mutex> lock(mx_);
    // the newest picture old enough (all of them, without a delay)
    const int64_t due = QpcNow() - (int64_t)delayMs_ * QpcFreq() / 1000;
    for (auto it = held_.rbegin(); it != held_.rend(); ++it) {
        if (it->at > due) continue;
        if (it->seq == seq) return false;
        buf = it->pixels;
        frame = it->format;
        seq = it->seq;
        return true;
    }
    return false;
}

void OverlayCamera::SetDelay(int ms) { std::lock_guard<std::mutex> lock(mx_); delayMs_ = std::clamp(ms, 0, 500); }
int OverlayCamera::Delay() const { std::lock_guard<std::mutex> lock(mx_); return delayMs_; }

std::wstring OverlayCamera::Status() const { std::lock_guard<std::mutex> lock(mx_); return status_; }

void OverlayCamera::SetPlace(float x, float y, float w) {
    std::lock_guard<std::mutex> lock(mx_);
    w_ = std::clamp(w, 0.08f, 1.0f);
    x_ = std::clamp(x, 0.0f, 1.0f - w_);
    y_ = std::clamp(y, 0.0f, 1.0f);
}
void OverlayCamera::Place(float& x, float& y, float& w) const {
    std::lock_guard<std::mutex> lock(mx_);
    x = x_; y = y_; w = w_;
}
float OverlayCamera::Aspect() const { std::lock_guard<std::mutex> lock(mx_); return aspect_; }

RECT OverlayCamera::RectIn(int w, int h) const {
    float x, y, cw;
    Place(x, y, cw);
    const float aspect = Aspect();
    int pw = std::max(2, (int)std::lround(cw * w)) & ~1;
    int ph = std::max(2, (int)std::lround(pw / aspect)) & ~1;
    if (ph > h) { ph = h & ~1; pw = std::max(2, (int)std::lround(ph * aspect)) & ~1; }
    int px = std::clamp((int)std::lround(x * w), 0, std::max(0, w - pw)) & ~1;
    int py = std::clamp((int)std::lround(y * h), 0, std::max(0, h - ph));
    return { px, py, px + pw, py + ph };
}

void OverlayCamera::Run() {
    SetThreadDescription(GetCurrentThread(), L"FluxOMT camera overlay");
    const bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    {
        CameraCapture cam;
        cam.SetAbort(abort_);
        std::wstring openId;
        std::vector<uint8_t> buf;
        int64_t lastFrame = 0;
        for (;;) {
            std::wstring id;
            bool active, quit;
            {
                std::lock_guard<std::mutex> lock(mx_);
                id = id_; active = active_; quit = quit_;
            }
            if (quit) break;
            const bool want = active && !id.empty();
            if (cam.IsOpen() && (!want || id != openId)) {
                cam.Close();
                openId.clear();
                std::lock_guard<std::mutex> lock(mx_);
                held_.clear();
            }
            if (want && !cam.IsOpen()) {
                ResetEvent(abort_);
                { std::lock_guard<std::mutex> lock(mx_); status_ = L"Ouverture de la caméra…"; }
                // a picture in picture rarely needs more than 1280 x 720
                if (cam.Open(id, 30, 1, 1280, 720)) {
                    openId = id;
                    lastFrame = QpcNow();
                    std::lock_guard<std::mutex> lock(mx_);
                    status_.clear();
                } else {
                    const std::wstring why = cam.Error();
                    std::lock_guard<std::mutex> lock(mx_);
                    status_ = why.find(L"800705AA") != std::wstring::npos || why.find(L"80070005") != std::wstring::npos
                        ? L"Caméra utilisée par une autre application" : L"Caméra indisponible";
                }
                if (!cam.IsOpen()) { WaitForSingleObject(wake_, 3000); continue; }    // retried every few seconds
            }
            if (!cam.IsOpen()) { WaitForSingleObject(wake_, INFINITE); continue; }
            CameraFrame f;
            if (cam.Latest(buf, f)) {
                lastFrame = QpcNow();
                std::lock_guard<std::mutex> lock(mx_);
                // kept until a newer one is also old enough to be handed out
                const int64_t due = lastFrame - (int64_t)delayMs_ * QpcFreq() / 1000;
                while (held_.size() >= 2 && held_[1].at <= due) held_.pop_front();
                Held h{ lastFrame, ++seq_, {}, f };
                h.pixels.swap(buf);
                held_.push_back(std::move(h));
                if (f.width > 0 && f.height > 0) aspect_ = (float)f.width / f.height;
                status_.clear();
            } else if (QpcNow() - lastFrame > QpcFreq() * 3) {
                std::lock_guard<std::mutex> lock(mx_);
                status_ = L"La caméra n'envoie pas d'image";
            }
            WaitForSingleObject(wake_, 10);
        }
        cam.Close();
    }
    if (com) CoUninitialize();
}
