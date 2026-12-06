#include "receiver.h"
#include "libomt.h"
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>         // GetIfTable2 (needs the two above first)
#include <map>

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstring>

namespace {

std::wstring ThreadName(const std::string& address) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, address.data(), (int)address.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, address.data(), (int)address.size(), w.data(), n);
    return L"OMT receive " + w;
}

// Receivers on their way out. Destroying one joins its thread and closes its connections, which
// can take tens of milliseconds each: this thread does it, one after the other.
struct Reaper {
    std::mutex mx;
    std::condition_variable cv;
    std::vector<std::shared_ptr<Receiver>> list;
    std::thread thread;
    bool quit = false;

    ~Reaper() { if (thread.joinable()) thread.detach(); }      // WaitRetired() was not called: do not block exit

    void Add(std::shared_ptr<Receiver> r) {
        std::lock_guard<std::mutex> lock(mx);
        list.push_back(std::move(r));
        if (!thread.joinable()) thread = std::thread([this] { Loop(); });
        cv.notify_all();
    }
    void Loop() {
        SetThreadDescription(GetCurrentThread(), L"OMT receiver disposal");
        std::unique_lock<std::mutex> lock(mx);
        for (;;) {
            cv.wait(lock, [&] { return quit || !list.empty(); });
            if (list.empty()) { if (quit) return; continue; }
            // only those nobody else still holds (the renderer drops its reference at its next frame)
            std::shared_ptr<Receiver> one;
            for (auto it = list.begin(); it != list.end(); ++it)
                if (it->use_count() == 1) { one = std::move(*it); list.erase(it); break; }
            lock.unlock();
            if (one) one.reset();           // joins and closes, outside the lock
            else Sleep(5);
            lock.lock();
            cv.notify_all();
        }
    }
    void Wait() {
        std::unique_lock<std::mutex> lock(mx);
        if (!thread.joinable()) return;
        cv.wait(lock, [&] { return list.empty(); });
        quit = true;
        cv.notify_all();
        lock.unlock();
        thread.join();
        lock.lock();
        quit = false;
    }
};
Reaper& TheReaper() { static Reaper r; return r; }

} // namespace

// This computer's network cards on the receiving side, over the last second: how full the
// fullest is (0 to 1: received data against the card's speed), and whether most of what arrives
// comes through Wi-Fi. Shared by all the receivers, measured at most once a second. Only the
// physical cards count (not the virtual ones nor the loopback).
struct LocalNet { float load = 0; bool wifi = false; };
static LocalNet LocalReceive() {
    static std::mutex mx;
    static int64_t lastAt = 0;
    static LocalNet state;
    static std::map<uint64_t, uint64_t> previous;      // by interface: bytes received at the last look
    std::lock_guard<std::mutex> lock(mx);
    const int64_t now = QpcNow(), freq = QpcFreq();
    if (lastAt && now - lastAt < freq * 9 / 10) return state;
    MIB_IF_TABLE2* table = nullptr;
    if (GetIfTable2(&table) != NO_ERROR || !table) return state;
    const double dt = lastAt ? (double)(now - lastAt) / freq : 0.0;
    LocalNet found;
    uint64_t most = 0;          // bytes received by the card that received the most
    for (ULONG i = 0; i < table->NumEntries; i++) {
        const MIB_IF_ROW2& r = table->Table[i];
        if (r.OperStatus != IfOperStatusUp || !r.InterfaceAndOperStatusFlags.HardwareInterface || r.ReceiveLinkSpeed == 0) continue;
        const uint64_t key = r.InterfaceLuid.Value;
        const auto it = previous.find(key);
        if (it != previous.end() && dt > 0 && r.InOctets >= it->second) {
            const uint64_t got = r.InOctets - it->second;
            found.load = std::max(found.load, (float)(got * 8.0 / dt / (double)r.ReceiveLinkSpeed));
            if (got > most) { most = got; found.wifi = r.Type == IF_TYPE_IEEE80211; }
        }
        previous[key] = r.InOctets;
    }
    FreeMibTable(table);
    lastAt = now;
    state = found;
    return state;
}

Receiver::Receiver(const std::string& address, bool preview, std::function<void()> wake)
    : address_(address), wake_(std::move(wake)) {
    preview_ = preview;
    info_.preview = preview;
    thread_ = std::thread([this] { loop(); });
}

Receiver::~Receiver() {
    quit_ = true;
    if (thread_.joinable()) thread_.join();
}

void Receiver::Retire(std::shared_ptr<Receiver> receiver) {
    if (!receiver) return;
    receiver->quit_ = true;         // stops receiving now; the rest happens in the background
    TheReaper().Add(std::move(receiver));
}
void Receiver::WaitRetired() { TheReaper().Wait(); }

void Receiver::setPreview(bool preview) {
    if (preview_.exchange(preview) != preview) flagsChanged_ = true;
}

std::shared_ptr<const ReceivedPicture> Receiver::displayPicture(int64_t lead, int64_t* dueIn) {
    if (dueIn) *dueIn = -1;
    std::shared_ptr<AudioMonitor> monitor;
    {
        std::lock_guard<std::mutex> lock(mx_);
        if (!monitor_ || history_.empty()) return ready_;
        monitor = monitor_;
    }
    int64_t heard = 0;
    if (!monitor->heardTimestamp(heard)) { followAge = INT64_MIN; return latest(); }      // no sound playing: as it comes
    heard += lead;
    std::lock_guard<std::mutex> lock(mx_);
    if (history_.empty()) return ready_;
    // sound and picture stamped on unrelated clocks (not a sender we can follow): as it comes
    if (heard < history_.front()->ts - 10'000'000 || heard > history_.back()->ts + 10'000'000) return ready_;
    // the newest picture not later than the sound heard (the oldest kept if the sound lags more)
    std::shared_ptr<ReceivedPicture> pick = history_.front();
    for (const auto& p : history_) {
        if (p->ts > heard) { if (dueIn) *dueIn = p->ts - heard; break; }
        pick = p;
    }
    followAge = heard - lead - pick->ts;
    followBehind = history_.back()->ts - (heard - lead);
    return pick;
}

std::shared_ptr<const ReceivedPicture> Receiver::latest() {
    std::lock_guard<std::mutex> lock(mx_);
    return ready_;
}

void Receiver::setMonitor(std::shared_ptr<AudioMonitor> monitor) {
    std::lock_guard<std::mutex> lock(mx_);
    monitor_ = std::move(monitor);
    if (!monitor_) history_.clear();        // not listened to any more: the pictures as they come
}

ReceiverInfo Receiver::info() {
    std::lock_guard<std::mutex> lock(mx_);
    return info_;
}

void Receiver::loop() {
    SetThreadDescription(GetCurrentThread(), ThreadName(address_).c_str());
    const int64_t freq = QpcFreq();
    omt_receive_t* rx = nullptr;
    const int64_t started = QpcNow();
    int64_t lastVideo = 0, lastAudio = 0, windowStart = started, lastAttempt = 0;
    int framesInWindow = 0;
    int64_t bytesAtWindow = 0;
    // Pictures lost on the way, counted once a second: how many pictures the sender's timestamps
    // cover since the last one counted, against how many arrived (and how many libomt dropped
    // here, which is not the network). Counted over a second, not gap by gap: a screen is
    // stamped when Windows showed each picture, so the gaps vary without anything missing.
    int64_t lastTs = 0, tsAtWindow = 0, droppedAtWindow = 0;
    double interval = 0;                // 100 ns units, from the rate the sender declares
    unsigned lossHistory = 0;           // the last three seconds, one bit each: pictures lost
    int holdSeconds = 0, hereSeconds = 0, wifiSeconds = 0;
    int lostRecent[3] = {}, dueRecent[3] = {};      // the last three seconds: pictures lost, pictures due
    bool fullKnown = false;
    // Pictures are filled here without any lock, then published. A buffer is reused once nobody
    // holds it (only this pool refers to it); a reader that keeps one simply makes a new one appear.
    std::vector<std::shared_ptr<ReceivedPicture>> pool;
    uint64_t seq = 0;

    while (!quit_) {
        const int64_t now = QpcNow();
        if (!rx) {
            if (lastAttempt && now - lastAttempt < freq * 2) { Sleep(50); continue; }
            lastAttempt = now;
            // read the flag after clearing the mark: a change made meanwhile is applied below
            flagsChanged_ = false;
            const bool preview = preview_;
            rx = omt_receive_create(address_.c_str(), (OMTFrameType)(OMTFrameType_Video | OMTFrameType_Audio),
                                    OMTPreferredVideoFormat_BGRA, preview ? OMTReceiveFlags_Preview : OMTReceiveFlags_None);
            if (!rx) {
                { std::lock_guard<std::mutex> lock(mx_); info_.state = ReceiverInfo::NoSignal; }
                if (wake_) wake_();
                continue;
            }
        }
        if (flagsChanged_.exchange(false)) omt_receive_setflags(rx, preview_ ? OMTReceiveFlags_Preview : OMTReceiveFlags_None);

        OMTMediaFrame* f = omt_receive(rx, (OMTFrameType)(OMTFrameType_Video | OMTFrameType_Audio), 40);
        if (quit_) break;
        const int64_t t = QpcNow();
        bool changed = false;

        if (f && f->Type == OMTFrameType_Video && f->Data && f->Width > 0 && f->Height > 0 && f->Codec == OMTCodec_BGRA) {
            const int w = f->Width, h = f->Height, row = w * 4;
            const bool isPreview = (f->Flags & OMTVideoFlags_Preview) != 0;
            const size_t bytes = (size_t)row * h;
            std::shared_ptr<ReceivedPicture> back;
            for (auto& p : pool) if (p.use_count() == 1) { back = p; break; }
            if (!back) {
                if (pool.size() >= 18) pool.erase(pool.begin());      // readers hold on to old ones: let those go with them
                pool.push_back(std::make_shared<ReceivedPicture>());
                back = pool.back();
            }
            // a buffer left over from full quality is not kept for the small preview
            if (back->bgra.capacity() > bytes * 4 + 65536) std::vector<uint8_t>().swap(back->bgra);
            back->bgra.resize(bytes);
            const uint8_t* src = static_cast<const uint8_t*>(f->Data);
            if (f->Stride == row) std::memcpy(back->bgra.data(), src, bytes);
            else for (int y = 0; y < h; y++) std::memcpy(back->bgra.data() + (size_t)row * y, src + (size_t)f->Stride * y, row);
            back->width = w; back->height = h; back->stride = row;
            back->seq = ++seq;
            back->ts = f->Timestamp;
            interval = f->FrameRateN > 0 && f->FrameRateD > 0 ? 10'000'000.0 * f->FrameRateD / f->FrameRateN : 0.0;
            if (f->Timestamp < lastTs) tsAtWindow = 0;      // the sender started again: count afresh
            lastTs = f->Timestamp;
            size_t kept = 0;            // pictures the history holds after this one
            {
                std::lock_guard<std::mutex> lock(mx_);
                // listened to: the pictures of the last 200 ms are kept, to follow the sound (the
                // sound is heard 40 to 80 ms after it arrives; 12 full-quality pictures at most)
                if (monitor_) {
                    if (!history_.empty() && back->ts < history_.back()->ts) history_.clear();     // the sender started again
                    history_.push_back(back);
                    while (history_.size() > 1 && (history_.size() > 12 || back->ts - history_.front()->ts > 2'000'000)) history_.pop_front();
                } else if (!history_.empty()) {
                    history_.clear();
                }
                kept = history_.size();
                ready_ = back;
                info_.state = ReceiverInfo::Live;
                info_.preview = isPreview;
                info_.frameRate = f->FrameRateD > 0 ? (float)f->FrameRateN / f->FrameRateD : 0.0f;
                // the preview is the 1/8 layer: its size only approximates the stream's
                if (!isPreview) { info_.sourceWidth = w; info_.sourceHeight = h; fullKnown = true; }
                else if (!fullKnown || info_.sourceWidth / 8 != w) { info_.sourceWidth = w * 8; info_.sourceHeight = h * 8; fullKnown = false; }
            }
            // Buffers nobody needs any more (the history of a source no longer listened to: 12
            // full-quality pictures, 100 MB in 1080p) go back, one per picture: beyond what the
            // history holds, the newest picture and a few the renderer may still be reading.
            if (pool.size() > kept + 4)
                for (auto it = pool.begin(); it != pool.end(); ++it)
                    if (it->use_count() == 1 && *it != back) { pool.erase(it); break; }
            back.reset();
            lastVideo = t;
            framesInWindow++;
            changed = true;
        } else if (f && f->Type == OMTFrameType_Audio && f->Data && f->SamplesPerChannel > 0 && f->Channels > 0) {
            // planar 32-bit float: one block of SamplesPerChannel per channel
            const float* s = static_cast<const float*>(f->Data);
            float p[2] = {};
            for (int ch = 0; ch < std::min(2, f->Channels); ch++) {
                const float* c = s + (size_t)ch * f->SamplesPerChannel;
                for (int i = 0; i < f->SamplesPerChannel; i++) p[ch] = std::max(p[ch], std::fabs(c[i]));
            }
            if (f->Channels == 1) p[1] = p[0];
            const double dt = lastAudio ? (double)(t - lastAudio) / freq : 0.0;
            const float fall = (float)std::pow(10.0, -dt);      // falls by 20 dB per second
            std::shared_ptr<AudioMonitor> listener;
            {
                std::lock_guard<std::mutex> lock(mx_);
                for (int i = 0; i < 2; i++) info_.peak[i] = std::max(p[i], info_.peak[i] * fall);
                info_.audio = true;
                listener = monitor_;
            }
            if (listener) listener->feed(s, f->Channels, f->SamplesPerChannel, f->SampleRate, f->Timestamp);
            lastAudio = t;
            changed = true;
        }

        // once a second: received rate and data
        const bool second = t - windowStart >= freq;
        float fps = 0, mbps = 0, lostPercent = 0;
        if (second) {
            OMTStatistics vs{}, as{};
            omt_receive_getvideostatistics(rx, &vs);
            omt_receive_getaudiostatistics(rx, &as);
            const int64_t bytes = vs.BytesReceived + as.BytesReceived;
            const double dt = (double)(t - windowStart) / freq;
            fps = (float)(framesInWindow / dt);
            mbps = (float)((bytes - bytesAtWindow) * 8.0 / dt / 1e6);
            bytesAtWindow = bytes;
            // lost on the way: the pictures the timestamps cover since the last one counted, less
            // those that arrived and those libomt dropped on this side (a pause of more than
            // three seconds is not counted)
            const int droppedHere = (int)std::max<int64_t>(0, vs.FramesDropped - droppedAtWindow);
            droppedAtWindow = vs.FramesDropped;
            int lost = 0;
            if (interval > 0 && tsAtWindow && lastTs > tsAtWindow && lastTs - tsAtWindow < 30'000'000) {
                const int due = (int)std::lround((lastTs - tsAtWindow) / interval);
                lost = std::max(0, due - framesInWindow - droppedHere);
            }
            tsAtWindow = lastTs;
            const float lostNow = framesInWindow + lost > 0 ? 100.0f * lost / (framesInWindow + lost) : 0.0f;
            // A loss only counts when fewer pictures arrive than the sender announces (60 out of 60:
            // nothing is missing, whatever the count says), with 3 pictures and 3 % at least.
            // "Réseau saturé" needs two such seconds out of the last three, and stays three seconds.
            const double declared = interval > 0 ? 10'000'000.0 / interval : 0.0;
            const bool lossy = declared > 0 && fps < declared * 0.97 && lost >= 3 && lostNow >= 3.0f;
            lossHistory = ((lossHistory << 1) | (lossy ? 1u : 0u)) & 7u;
            const int lossyOfThree = (int)(lossHistory & 1) + (int)((lossHistory >> 1) & 1) + (int)((lossHistory >> 2) & 1);
            holdSeconds = lossyOfThree >= 2 ? 3 : std::max(0, holdSeconds - 1);
            // the share shown: over the last three seconds, so that it does not jump from one to the next
            for (int k = 2; k > 0; k--) { lostRecent[k] = lostRecent[k - 1]; dueRecent[k] = dueRecent[k - 1]; }
            lostRecent[0] = lossy ? lost : 0;
            dueRecent[0] = framesInWindow + lost;
            const int lostSum = lostRecent[0] + lostRecent[1] + lostRecent[2], dueSum = dueRecent[0] + dueRecent[1] + dueRecent[2];
            lostPercent = dueSum > 0 ? 100.0f * lostSum / dueSum : 0.0f;
            // Where it saturates. A sender drops pictures connection by connection: the slowest way
            // loses them. Through Wi-Fi, that is the Wi-Fi (its announced speed is far above what it
            // carries, so it is not compared). Wired, this computer's card nearly full (85 % of its
            // speed) is here; else the sender's side (its card sends one copy per receiver).
            const LocalNet net = LocalReceive();
            hereSeconds = net.load >= 0.85f ? 3 : std::max(0, hereSeconds - 1);
            wifiSeconds = net.wifi ? 3 : std::max(0, wifiSeconds - 1);
            framesInWindow = 0;
            windowStart = t;
        }
        // State, checked on every pass (not only when nothing arrives: the sound can go on while
        // the picture has stopped, and the other way round).
        {
            std::lock_guard<std::mutex> lock(mx_);
            ReceiverInfo::State state = info_.state;
            if (lastVideo) state = t - lastVideo <= freq * 2 ? ReceiverInfo::Live : ReceiverInfo::NoSignal;
            else if (t - started > freq * 6) state = ReceiverInfo::NoSignal;       // never delivered a picture
            if (state != info_.state) { info_.state = state; changed = true; }
            if (info_.audio && lastAudio && t - lastAudio > freq / 2) {
                info_.peak[0] = info_.peak[1] = 0;
                info_.audio = false;
                changed = true;
            }
            if (second) {
                info_.fps = fps; info_.mbps = mbps;
                info_.lostPercent = lostPercent;
                info_.networkLoss = holdSeconds > 0 && state == ReceiverInfo::Live;
                info_.saturatedHere = hereSeconds > 0;
                info_.overWifi = wifiSeconds > 0;
                changed = true;
            }
        }
        if (changed && wake_) wake_();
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
