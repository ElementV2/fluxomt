#include "receiver.h"
#include "libomt.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace {

std::wstring ThreadName(const std::string& address) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, address.data(), (int)address.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, address.data(), (int)address.size(), w.data(), n);
    return L"OMT receive " + w;
}

} // namespace

Receiver::Receiver(const std::string& address, bool preview, std::function<void()> wake)
    : address_(address), wake_(std::move(wake)) {
    preview_ = preview;
    thread_ = std::thread([this] { loop(); });
}

Receiver::~Receiver() {
    quit_ = true;
    if (thread_.joinable()) thread_.join();
}

void Receiver::setPreview(bool preview) {
    if (preview_.exchange(preview) != preview) flagsChanged_ = true;
}

bool Receiver::latest(ReceivedPicture& out) {
    std::lock_guard<std::mutex> lock(mx_);
    if (picture_.seq == out.seq || picture_.bgra.empty()) return false;
    out.width = picture_.width; out.height = picture_.height; out.stride = picture_.stride; out.seq = picture_.seq;
    out.bgra.assign(picture_.bgra.begin(), picture_.bgra.end());
    return true;
}

ReceiverInfo Receiver::info() {
    std::lock_guard<std::mutex> lock(mx_);
    return info_;
}

void Receiver::loop() {
    SetThreadDescription(GetCurrentThread(), ThreadName(address_).c_str());
    const int64_t freq = QpcFreq();
    omt_receive_t* rx = nullptr;
    int64_t lastVideo = 0, lastAudio = 0, windowStart = QpcNow(), lastAttempt = 0;
    int framesInWindow = 0;
    int64_t bytesAtWindow = 0;
    bool fullKnown = false;

    while (!quit_) {
        const int64_t now = QpcNow();
        if (!rx) {
            if (lastAttempt && now - lastAttempt < freq * 2) { Sleep(100); continue; }
            lastAttempt = now;
            rx = omt_receive_create(address_.c_str(), (OMTFrameType)(OMTFrameType_Video | OMTFrameType_Audio),
                                    OMTPreferredVideoFormat_BGRA, preview_ ? OMTReceiveFlags_Preview : OMTReceiveFlags_None);
            flagsChanged_ = false;
            if (!rx) {
                { std::lock_guard<std::mutex> lock(mx_); info_.state = ReceiverInfo::NoSignal; }
                if (wake_) wake_();
                continue;
            }
        }
        if (flagsChanged_.exchange(false)) omt_receive_setflags(rx, preview_ ? OMTReceiveFlags_Preview : OMTReceiveFlags_None);

        OMTMediaFrame* f = omt_receive(rx, (OMTFrameType)(OMTFrameType_Video | OMTFrameType_Audio), 50);
        const int64_t t = QpcNow();

        // once a second: received rate and data
        if (t - windowStart >= freq) {
            OMTStatistics vs{}, as{};
            omt_receive_getvideostatistics(rx, &vs);
            omt_receive_getaudiostatistics(rx, &as);
            const int64_t bytes = vs.BytesReceived + as.BytesReceived;
            const double dt = (double)(t - windowStart) / freq;
            std::lock_guard<std::mutex> lock(mx_);
            info_.fps = (float)(framesInWindow / dt);
            info_.mbps = (float)((bytes - bytesAtWindow) * 8.0 / dt / 1e6);
            bytesAtWindow = bytes;
            framesInWindow = 0;
            windowStart = t;
        }

        if (!f) {
            // no picture for two seconds: say so on the tile; let the sound meters fall back
            bool changed = false;
            {
                std::lock_guard<std::mutex> lock(mx_);
                if (info_.state == ReceiverInfo::Live && lastVideo && t - lastVideo > freq * 2) { info_.state = ReceiverInfo::NoSignal; changed = true; }
                if (lastAudio && t - lastAudio > freq / 2 && (info_.peak[0] > 0 || info_.peak[1] > 0)) {
                    info_.peak[0] = info_.peak[1] = 0;
                    info_.audio = false;
                    changed = true;
                }
            }
            if (changed && wake_) wake_();
            continue;
        }

        if (f->Type == OMTFrameType_Video && f->Data && f->Width > 0 && f->Height > 0 && f->Codec == OMTCodec_BGRA) {
            const int w = f->Width, h = f->Height, row = w * 4;
            const bool isPreview = (f->Flags & OMTVideoFlags_Preview) != 0;
            {
                std::lock_guard<std::mutex> lock(mx_);
                picture_.bgra.resize((size_t)row * h);
                const uint8_t* src = static_cast<const uint8_t*>(f->Data);
                for (int y = 0; y < h; y++) std::memcpy(picture_.bgra.data() + (size_t)row * y, src + (size_t)f->Stride * y, row);
                picture_.width = w; picture_.height = h; picture_.stride = row;
                picture_.seq++;
                info_.state = ReceiverInfo::Live;
                info_.frameRate = f->FrameRateD > 0 ? (float)f->FrameRateN / f->FrameRateD : 0.0f;
                // the preview is the 1/8 layer: its size only approximates the stream's
                if (!isPreview) { info_.sourceWidth = w; info_.sourceHeight = h; fullKnown = true; }
                else if (!fullKnown || info_.sourceWidth / 8 != w) { info_.sourceWidth = w * 8; info_.sourceHeight = h * 8; fullKnown = false; }
            }
            lastVideo = t;
            framesInWindow++;
            if (wake_) wake_();
        } else if (f->Type == OMTFrameType_Audio && f->Data && f->SamplesPerChannel > 0 && f->Channels > 0) {
            // planar 32-bit float: one block of SamplesPerChannel per channel
            const float* s = static_cast<const float*>(f->Data);
            float p[2] = {};
            for (int ch = 0; ch < std::min(2, f->Channels); ch++) {
                const float* c = s + (size_t)ch * f->SamplesPerChannel;
                for (int i = 0; i < f->SamplesPerChannel; i++) p[ch] = std::max(p[ch], std::fabs(c[i]));
            }
            if (f->Channels == 1) p[1] = p[0];
            const double dt = lastAudio ? (double)(t - lastAudio) / freq : 0.0;
            const float fall = (float)std::pow(10.0, -dt * 20.0 / 20.0);    // 20 dB per second
            {
                std::lock_guard<std::mutex> lock(mx_);
                for (int i = 0; i < 2; i++) info_.peak[i] = std::max(p[i], info_.peak[i] * fall);
                info_.audio = true;
            }
            lastAudio = t;
            if (wake_) wake_();
        }
    }
    if (rx) omt_receive_destroy(rx);
}

// ------------------------------------------------------------------ discovery

Discovery::Discovery(std::function<void()> changed) : changed_(std::move(changed)) {
    wakeEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    thread_ = std::thread([this] {
        SetThreadDescription(GetCurrentThread(), L"OMT discovery");
        while (!quit_) {
            int count = 0;
            char** addresses = omt_discovery_getaddresses(&count);
            std::vector<std::string> found;
            for (int i = 0; i < count; i++)
                if (addresses && addresses[i]) found.emplace_back(addresses[i]);
            std::sort(found.begin(), found.end());
            found.erase(std::unique(found.begin(), found.end()), found.end());
            bool changed = false;
            {
                std::lock_guard<std::mutex> lock(mx_);
                if (found != list_) { list_ = std::move(found); changed = true; }
            }
            if (changed && changed_) changed_();
            WaitForSingleObject(wakeEvent_, 1000);
        }
    });
}

Discovery::~Discovery() {
    quit_ = true;
    SetEvent(wakeEvent_);
    if (thread_.joinable()) thread_.join();
    CloseHandle(wakeEvent_);
}

std::vector<std::string> Discovery::sources() {
    std::lock_guard<std::mutex> lock(mx_);
    return list_;
}
