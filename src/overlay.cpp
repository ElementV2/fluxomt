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
    if (seq_ == 0 || seq_ == seq || latest_.empty()) return false;
    buf = latest_;
    frame = format_;
    seq = seq_;
    return true;
}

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
                latest_.clear();
                seq_ = 0;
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
                std::swap(latest_, buf);
                format_ = f;
                if (f.width > 0 && f.height > 0) aspect_ = (float)f.width / f.height;
                seq_++;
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
