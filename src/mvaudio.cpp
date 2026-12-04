#include "mvaudio.h"

#include <mmdeviceapi.h>
#include <audioclient.h>
#include <algorithm>
#include <cstring>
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

    std::atomic<float> volume{ 1.0f };
    std::atomic<bool> quit{ false };
    HANDLE wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);     // the device wants data / sound arrived / quit
    std::thread thread;

    size_t capacity() const { return ring.size() / 2; }

    void Push(const float* planar, int channels, int samples, int newRate) {
        std::lock_guard<std::mutex> lock(mx);
        if (newRate != rate || ring.empty()) {
            rate = newRate;
            ring.assign((size_t)rate * 2, 0.0f);    // one second
            head = count = 0;
            primed = false;
        }
        const float* l = planar;
        const float* r = channels > 1 ? planar + samples : planar;
        const size_t cap = capacity();
        for (int i = 0; i < samples; i++) {
            if (count == cap) { head = (head + 1) % cap; count--; }     // full: the oldest goes
            const size_t at = (head + count) % cap;
            ring[at * 2] = l[i];
            ring[at * 2 + 1] = r[i];
            count++;
        }
        lastFeed = QpcNow();
    }

    // Fills `out` (interleaved stereo) with what is buffered, silence where there is nothing.
    void Pull(float* out, UINT32 frames) {
        std::lock_guard<std::mutex> lock(mx);
        const size_t cushion = (size_t)rate / 25;           // 40 ms before starting
        if (!primed && count >= cushion) primed = true;
        // the source's clock runs a little faster than the sound card's: what piles up is dropped
        // in one go, back to the cushion (once every several minutes at most)
        if (primed && count > (size_t)rate / 4) { const size_t drop = count - cushion; head = (head + drop) % capacity(); count -= drop; }
        UINT32 n = 0;
        if (primed) {
            n = (UINT32)std::min<size_t>(frames, count);
            const size_t cap = capacity();
            for (UINT32 i = 0; i < n; i++) {
                const size_t at = (head + i) % cap;
                out[2 * i] = ring[at * 2];
                out[2 * i + 1] = ring[at * 2 + 1];
            }
            head = (head + n) % cap;
            count -= n;
            if (count == 0) primed = false;                 // ran dry: build the cushion again
        }
        if (n < frames) std::memset(out + 2 * (size_t)n, 0, (size_t)(frames - n) * 2 * sizeof(float));
    }

    void Run() {
        SetThreadDescription(GetCurrentThread(), L"Multiviewer audio");
        const bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
        ComPtr<IMMDeviceEnumerator> en;
        CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en));
        ComPtr<IAudioClient> client;
        ComPtr<IAudioRenderClient> render;
        std::wstring openId;
        UINT32 bufferFrames = 0;
        int openRate = 0;
        float gain = 0.0f;
        int64_t lastCheck = 0;
        const int64_t freq = QpcFreq();

        auto close = [&] {
            if (client) client->Stop();
            render.Reset(); client.Reset();
            openId.clear();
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
            if (FAILED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 400'000, 0, &wf.Format, nullptr)) ||     // 40 ms
                FAILED(client->SetEventHandle(wake)) || FAILED(client->GetBufferSize(&bufferFrames)) ||
                FAILED(client->GetService(IID_PPV_ARGS(&render))) || FAILED(client->Start())) { close(); return false; }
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
            Pull(out, room);
            // the volume moves towards its target over a few milliseconds: no zipper noise
            const float target = volume.load(std::memory_order_relaxed);
            const float step = 1.0f / (0.01f * openRate);
            for (UINT32 i = 0; i < room; i++) {
                if (gain < target) gain = std::min(target, gain + step); else if (gain > target) gain = std::max(target, gain - step);
                out[2 * i] *= gain; out[2 * i + 1] *= gain;
            }
            if (FAILED(render->ReleaseBuffer(room, 0))) close();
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

void AudioMonitor::feed(const float* planar, int channels, int samples, int rate) {
    if (!planar || channels < 1 || samples < 1 || rate < 8000 || rate > 192000) return;
    d_->Push(planar, channels, samples, rate);
    SetEvent(d_->wake);
}

void AudioMonitor::clear() {
    std::lock_guard<std::mutex> lock(d_->mx);
    d_->head = d_->count = 0;
    d_->primed = false;
}

void AudioMonitor::setVolume(float linear) { d_->volume = std::clamp(linear, 0.0f, 1.0f); }
