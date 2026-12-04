#include "mvaudio.h"

#include <mmdeviceapi.h>
#include <audioclient.h>
#include <algorithm>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>

namespace {

const GUID kFloatSubtype = { 0x00000003, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } };

} // namespace

struct AudioMonitor::Impl {
    std::mutex mx;                      // guards the ring
    std::vector<float> ring;            // interleaved stereo, at `rate`
    size_t head = 0, count = 0;         // frames
    int rate = 48000;
    bool primed = false;                // enough is buffered to start playing
    int64_t lastFeed = 0;
    // the timestamps of what is in the ring: runs of contiguous sound, oldest first
    struct Piece { int64_t ts; size_t frames; };
    std::deque<Piece> runs;
    // what the device was given, and the timestamp of what it plays now
    struct Given { int64_t start, frames, ts; };      // ts 0: silence
    std::deque<Given> given;
    int64_t heardTs = 0, heardAt = 0;                 // 100 ns units; heardAt 0: unknown

    static int64_t Now100() {
        const int64_t c = QpcNow(), f = QpcFreq();
        return (c / f) * 10'000'000 + (c % f) * 10'000'000 / f;
    }
    int64_t Span(size_t frames) const { return (int64_t)frames * 10'000'000 / rate; }
    // drops `n` frames from the front of the timestamps (the ring's head moves with them)
    void Consume(size_t n) {
        while (n && !runs.empty()) {
            Piece& r = runs.front();
            const size_t k = std::min(n, r.frames);
            r.ts += Span(k); r.frames -= k; n -= k;
            if (!r.frames) runs.pop_front();
        }
    }

    std::atomic<float> volume{ 1.0f };
    std::atomic<bool> quit{ false };
    HANDLE wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);     // the device wants data / sound arrived / quit
    std::thread thread;

    size_t capacity() const { return ring.size() / 2; }

    void Push(const float* planar, int channels, int samples, int newRate, int64_t ts) {
        std::lock_guard<std::mutex> lock(mx);
        if (newRate != rate || ring.empty()) {
            rate = newRate;
            ring.assign((size_t)rate * 2, 0.0f);    // one second
            head = count = 0;
            primed = false;
            pos = 1.0;
            runs.clear();
        }
        // the timestamps: the same run while the sound follows on (within 5 ms), else a new one
        if (!runs.empty() && std::llabs(runs.back().ts + Span(runs.back().frames) - ts) < 50'000) runs.back().frames += samples;
        else runs.push_back({ ts, (size_t)samples });
        const float* l = planar;
        const float* r = channels > 1 ? planar + samples : planar;
        const size_t cap = capacity();
        for (int i = 0; i < samples; i++) {
            if (count == cap) { head = (head + 1) % cap; count--; Consume(1); }     // full: the oldest goes
            const size_t at = (head + count) % cap;
            ring[at * 2] = l[i];
            ring[at * 2 + 1] = r[i];
            count++;
        }
        lastFeed = QpcNow();
    }

    double pos = 1.0;                   // read position, in frames past `head` (one frame stays behind it)
    double fillAvg = 0;                 // what is buffered, smoothed

    // The timestamp of the frame `k` past the head.
    int64_t TsAt(size_t k) const {
        for (const Piece& r : runs) { if (k < r.frames) return r.ts + Span(k); k -= r.frames; }
        return runs.empty() ? 0 : runs.back().ts + Span(runs.back().frames + k);
    }

    // Fills `out` (interleaved stereo) with what is buffered, silence where there is nothing;
    // notes the timestamps of what was given, the device's frames from `start` on.
    //
    // The source's clock and the sound card's never run at exactly the same rate. The sound is
    // read very slightly faster or slower (0.5 % at most, a 4-point interpolation: inaudible) so
    // that about 30 ms stay buffered: no drop, no gap, and a delay that does not wander.
    void Pull(float* out, UINT32 frames, int64_t start) {
        std::lock_guard<std::mutex> lock(mx);
        const size_t cap = capacity();
        const size_t cushion = (size_t)rate / 50;           // 20 ms before starting
        const double target = cushion * 1.5;
        if (!primed && count >= cushion + 4) { primed = true; pos = 1.0; fillAvg = (double)count; }
        // far too much (the network held the sound back, then sent it all at once): back to nominal
        if (primed && count > (size_t)rate * 15 / 100) {
            const size_t drop = count - (size_t)target;
            head = (head + drop) % cap; count -= drop; Consume(drop);
            pos = 1.0; fillAvg = (double)count;
        }
        UINT32 n = 0;
        if (primed) {
            fillAvg += ((double)count - fillAvg) * 0.02;
            const double ratio = 1.0 + std::clamp((fillAvg - target) / (rate * 2.0), -0.005, 0.005);
            const int64_t firstTs = TsAt((size_t)pos);
            auto at = [&](size_t i, int ch) { return ring[((head + i) % cap) * 2 + ch]; };
            while (n < frames) {
                const size_t i = (size_t)pos;
                if (i + 2 >= count) break;
                const float t = (float)(pos - (double)i);
                for (int ch = 0; ch < 2; ch++) {
                    const float y0 = at(i - 1, ch), y1 = at(i, ch), y2 = at(i + 1, ch), y3 = at(i + 2, ch);
                    const float c1 = 0.5f * (y2 - y0), c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3, c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
                    out[2 * n + ch] = ((c3 * t + c2) * t + c1) * t + y1;
                }
                pos += ratio;
                n++;
            }
            if (n) given.push_back({ start, (int64_t)n, firstTs });
            const size_t used = (size_t)pos - 1;            // one frame stays behind the position
            head = (head + used) % cap; count -= used; Consume(used);
            pos -= (double)used;
            if (n < frames) primed = false;                 // ran dry: build the cushion again
        }
        if (n < frames) {
            std::memset(out + 2 * (size_t)n, 0, (size_t)(frames - n) * 2 * sizeof(float));
            given.push_back({ start + n, (int64_t)(frames - n), 0 });
        }
    }
    // From the device's clock: which timestamp is playing now.
    void Heard(int64_t played, int64_t at100) {
        std::lock_guard<std::mutex> lock(mx);
        while (given.size() > 1 && given.front().start + given.front().frames <= played) given.pop_front();
        if (given.empty() || played < given.front().start || given.front().ts == 0) { heardAt = 0; return; }
        heardTs = given.front().ts + Span((size_t)(played - given.front().start));
        heardAt = at100;
    }

    void Run() {
        SetThreadDescription(GetCurrentThread(), L"Multiviewer audio");
        const bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
        ComPtr<IMMDeviceEnumerator> en;
        CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en));
        ComPtr<IAudioClient> client;
        ComPtr<IAudioRenderClient> render;
        ComPtr<IAudioClock> clock;
        UINT64 clockFreq = 0;
        int64_t written = 0;            // frames given to the device since it was opened
        std::wstring openId;
        UINT32 bufferFrames = 0;
        int openRate = 0;
        float gain = 0.0f;
        int64_t lastCheck = 0;
        const int64_t freq = QpcFreq();

        auto close = [&] {
            if (client) client->Stop();
            render.Reset(); clock.Reset(); client.Reset();
            openId.clear();
            std::lock_guard<std::mutex> lock(mx);
            given.clear();
            heardAt = 0;
        };
        auto defaultId = [&] {
            std::wstring id;
            ComPtr<IMMDevice> dev;
            LPWSTR w = nullptr;
            if (en && SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) && dev && SUCCEEDED(dev->GetId(&w)) && w) { id = w; CoTaskMemFree(w); }
            return id;
        };
        auto open = [&](int rate) {
            ComPtr<IMMDevice> dev;
            if (!en || FAILED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) || !dev) return false;
            LPWSTR w = nullptr;
            if (SUCCEEDED(dev->GetId(&w)) && w) { openId = w; CoTaskMemFree(w); }
            if (FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.GetAddressOf())))) return false;
            // stereo float at the source's rate: Windows converts to whatever the device uses
            WAVEFORMATEXTENSIBLE wf{};
            wf.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
            wf.Format.nChannels = 2;
            wf.Format.nSamplesPerSec = rate;
            wf.Format.wBitsPerSample = 32;
            wf.Format.nBlockAlign = 8;
            wf.Format.nAvgBytesPerSec = rate * 8;
            wf.Format.cbSize = 22;
            wf.Samples.wValidBitsPerSample = 32;
            wf.dwChannelMask = 0x3;
            wf.SubFormat = kFloatSubtype;
            const DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
            if (FAILED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 200'000, 0, &wf.Format, nullptr)) ||     // 20 ms
                FAILED(client->SetEventHandle(wake)) || FAILED(client->GetBufferSize(&bufferFrames)) ||
                FAILED(client->GetService(IID_PPV_ARGS(&render))) || FAILED(client->GetService(IID_PPV_ARGS(&clock))) ||
                FAILED(clock->GetFrequency(&clockFreq)) || !clockFreq || FAILED(client->Start())) { close(); return false; }
            written = 0;
            openRate = rate;
            gain = 0.0f;        // fades in
            return true;
        };

        while (!quit) {
            WaitForSingleObject(wake, client ? 100 : 500);
            if (quit) break;
            const int64_t now = QpcNow();
            int rate; bool fed;
            { std::lock_guard<std::mutex> lock(mx); rate = this->rate; fed = lastFeed && now - lastFeed < freq * 2; }

            // nothing to play for two seconds: let go of the device (no idle audio session)
            if (!fed) { close(); continue; }
            // the listener changed the default device: follow it
            if (client && now - lastCheck > freq * 2) { lastCheck = now; if (defaultId() != openId) close(); }
            if (client && openRate != rate) close();
            if (!client && !open(rate)) { close(); continue; }

            UINT32 padding = 0;
            if (FAILED(client->GetCurrentPadding(&padding))) { close(); continue; }      // unplugged, invalidated: reopened on the next pass
            const UINT32 room = bufferFrames > padding ? bufferFrames - padding : 0;
            if (!room) continue;
            BYTE* data = nullptr;
            if (FAILED(render->GetBuffer(room, &data)) || !data) { close(); continue; }
            float* out = reinterpret_cast<float*>(data);
            Pull(out, room, written);
            written += room;
            // the volume moves towards its target over a few milliseconds: no zipper noise
            const float target = volume.load(std::memory_order_relaxed);
            const float step = 1.0f / (0.01f * openRate);
            for (UINT32 i = 0; i < room; i++) {
                if (gain < target) gain = std::min(target, gain + step); else if (gain > target) gain = std::max(target, gain - step);
                out[2 * i] *= gain; out[2 * i + 1] *= gain;
            }
            if (FAILED(render->ReleaseBuffer(room, 0))) { close(); continue; }
            // what the speakers play now, from the device's own clock
            UINT64 pos = 0, qpc = 0;
            if (SUCCEEDED(clock->GetPosition(&pos, &qpc))) Heard((int64_t)(pos * (UINT64)openRate / clockFreq), (int64_t)qpc);
        }
        close();
        en.Reset();
        if (com) CoUninitialize();
    }
};

AudioMonitor::AudioMonitor() : d_(new Impl) {
    d_->thread = std::thread([this] { d_->Run(); });
}

AudioMonitor::~AudioMonitor() {
    d_->quit = true;
    SetEvent(d_->wake);
    if (d_->thread.joinable()) d_->thread.join();
    CloseHandle(d_->wake);
    delete d_;
}

void AudioMonitor::feed(const float* planar, int channels, int samples, int rate, int64_t ts) {
    if (!planar || channels < 1 || samples < 1 || rate < 8000 || rate > 192000) return;
    d_->Push(planar, channels, samples, rate, ts);
    SetEvent(d_->wake);
}

bool AudioMonitor::heardTimestamp(int64_t& ts) {
    std::lock_guard<std::mutex> lock(d_->mx);
    if (!d_->heardAt) return false;
    const int64_t since = Impl::Now100() - d_->heardAt;
    if (since < 0 || since > 2'000'000) return false;       // not updated for 200 ms: not playing
    ts = d_->heardTs + since;
    return true;
}

void AudioMonitor::clear() {
    std::lock_guard<std::mutex> lock(d_->mx);
    d_->head = d_->count = 0;
    d_->primed = false;
    d_->pos = 1.0;
    d_->runs.clear();
    d_->heardAt = 0;
}

void AudioMonitor::setVolume(float linear) { d_->volume = std::clamp(linear, 0.0f, 1.0f); }
