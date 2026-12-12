// FluxOMT - audio engine implementation.
//
// Two threads:
//   * the mix thread (real time, paced on the same clock as the video) only ever does bounded
//     work: read the device buffers -> stereo fold-down -> per-strip drift-compensating sinc
//     resampler -> fader / mute (click-free ramps) -> sum -> look-ahead limiter -> OMT.
//   * the device thread opens, closes and re-opens endpoints and follows the Windows default
//     device. Those calls can block for a long time (Bluetooth...), so they never run on the mix
//     thread; devices are handed over ready to use, and handed back to be released.
//
// Every sound card runs on its own crystal, so each strip is continuously re-timed to the
// stream clock by a few ppm with a 32-tap windowed-sinc interpolator. That keeps audio and
// video locked for hours without ever dropping or repeating samples (the usual source of clicks).
#include "audio.h"
#include "libomt.h"
#include "syncprobe.h"

#include <objbase.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <audiopolicy.h>
#include <tlhelp32.h>
#include <propidl.h>
#include <propsys.h>
#include <avrt.h>
#include <xmmintrin.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Media.Audio.h>

namespace {

constexpr int    kRate = 48000;
constexpr int    kBlock = 480;                  // 10 ms
constexpr int    kBlocksPerSecond = kRate / kBlock;
constexpr int    kMaxBurst = 25;                // blocks produced at once when catching up (250 ms)
constexpr int    kTaps = 32;
constexpr int    kHalf = kTaps / 2;
constexpr int    kHist = kHalf - 1;             // frames kept behind the read position
constexpr int    kPhases = 256;
constexpr int    kRingCap = kRate * 2;          // 2 s: room for the delay, the margin and a backlog
constexpr double kBaseAhead = kBlock + 960;     // one block + 20 ms of safety
constexpr double kLeadRoom = 960;               // 20 ms every strip waits, so that one that arrives late (an input, an
                                                // application's sound) can be played that much earlier than the others
constexpr double kMaxMargin = 4320;             // extra safety a jittery device may earn (90 ms)
constexpr int    kMaxDelay = kRate / 2;         // synchronisation delay, up to 500 ms
constexpr float  kLimiterCeiling = 0.891f;      // -1 dBFS
constexpr int    kLook = 96;                    // 2 ms look-ahead
constexpr int    kWin = kLook + 1;
constexpr int    kFade = 240;                   // 5 ms
constexpr REFERENCE_TIME kDeviceBuffer = 10'000'000;   // 1 s of device buffering (100 ns units)
// Age of the first sample of a block when it is sent: buffering + limiter. Windows hands audio
// over in 10 ms packets: a microphone packet holds the 10 ms before the hand-over, a loopback
// packet the 10 ms that are about to be played. The stamp sits in the middle of the two, so
// either kind is within about 5 ms of its true time.
// The user delay is deliberately not included: it shifts the sound and its timestamps together.
constexpr int64_t kLatencyTicks = (int64_t)(((kBaseAhead + kLeadRoom) / kRate + (double)kLook / kRate) * kTicksPerSecond);

const GUID kSubtypeFloat = { 0x00000003, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } };
const PROPERTYKEY kFriendlyName = { { 0xa45c254e, 0xdf1c, 0x4efd, { 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 } }, 14 };
const PROPERTYKEY kDeviceDesc = { { 0xa45c254e, 0xdf1c, 0x4efd, { 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 } }, 2 };
const PROPERTYKEY kInterfaceName = { { 0x026e516e, 0xb814, 0x414b, { 0x83, 0xcd, 0x85, 0x6d, 0x6f, 0xef, 0x48, 0x22 } }, 2 };

float g_sinc[kPhases + 1][kTaps];

void InitSinc() {
    static bool done = false;
    if (done) return;
    done = true;
    const double pi = 3.14159265358979323846;
    const double beta = 9.0;
    auto bessel = [](double x) {
        double sum = 1.0, term = 1.0;
        for (int k = 1; k < 40; k++) {
            term *= (x / (2.0 * k)) * (x / (2.0 * k));
            sum += term;
        }
        return sum;
    };
    const double norm = bessel(beta);
    for (int p = 0; p <= kPhases; p++) {
        const double frac = (double)p / kPhases;
        double h[kTaps], sum = 0.0;
        for (int j = 0; j < kTaps; j++) {
            const double t = (double)(j - kHist) - frac;
            const double w = std::fabs(t) / kHalf;
            const double win = w < 1.0 ? bessel(beta * std::sqrt(1.0 - w * w)) / norm : 0.0;
            const double s = std::fabs(t) < 1e-12 ? 1.0 : std::sin(pi * t) / (pi * t);
            h[j] = s * win;
            sum += h[j];
        }
        for (int j = 0; j < kTaps; j++) g_sinc[p][j] = (float)(h[j] / sum);
    }
}

void StoreMax(std::atomic<float>& a, float v) {
    float cur = a.load(std::memory_order_relaxed);
    while (v > cur && !a.compare_exchange_weak(cur, v, std::memory_order_relaxed)) {}
}
void StoreMin(std::atomic<float>& a, float v) {
    float cur = a.load(std::memory_order_relaxed);
    while (v < cur && !a.compare_exchange_weak(cur, v, std::memory_order_relaxed)) {}
}

// A device can hand us NaN, infinity or absurd values (seen with buggy drivers); one such sample
// would poison the whole mix. Tested on the bit pattern because fast-math may drop a float test;
// then bounded to ±16 (24 dB above full scale), far beyond anything legitimate.
inline float Sane(float v) {
    uint32_t bits;
    std::memcpy(&bits, &v, sizeof(bits));
    if ((bits & 0x7F800000u) == 0x7F800000u) return 0.0f;
    return std::clamp(v, -16.0f, 16.0f);
}

// The name Windows shows ("DVS Transmit 1-2 (Dante Virtual Soundcard)"). Some drivers create
// their endpoints first and name them a moment later (Dante Virtual Soundcard when it starts):
// without the full name, it is made the way Windows makes it, from the endpoint's own name and
// its card's.
std::wstring DeviceName(IMMDevice* dev) {
    ComPtr<IPropertyStore> props;
    if (FAILED(dev->OpenPropertyStore(STGM_READ, &props))) return {};
    auto read = [&](const PROPERTYKEY& key) {
        std::wstring s;
        PROPVARIANT v;
        PropVariantInit(&v);
        if (SUCCEEDED(props->GetValue(key, &v)) && v.vt == VT_LPWSTR && v.pwszVal) s = v.pwszVal;
        PropVariantClear(&v);
        return s;
    };
    std::wstring name = read(kFriendlyName);
    if (!name.empty()) return name;
    const std::wstring desc = read(kDeviceDesc), card = read(kInterfaceName);
    if (!desc.empty() && !card.empty()) return desc + L" (" + card + L")";
    return !desc.empty() ? desc : card;
}

// An endpoint that has been opened and started, ready to be read.
struct OpenedDevice {
    ComPtr<IAudioClient>        client;
    ComPtr<IAudioCaptureClient> cap;
    int   nch = 0;
    DWORD mask = 0;
    std::wstring openId;
};

// ------------------------------------------------------------------ one application's sound

// A strip may capture one application ("app:chrome.exe|Google Chrome": that program and the
// processes it started, which is how Chrome and many games play their sound) or everything the PC
// plays except one application ("appx:discord.exe|Discord": the voice chat stays out of the
// stream, so nobody hears themselves back). The program is kept by its file name, so that it is
// found again when it is started anew.
bool ParseAppId(const std::wstring& id, bool& exclude, std::wstring& exe) {
    size_t start;
    if (id.rfind(L"app:", 0) == 0) { exclude = false; start = 4; }
    else if (id.rfind(L"appx:", 0) == 0) { exclude = true; start = 5; }
    else return false;
    const size_t bar = id.find(L'|', start);
    exe = id.substr(start, bar == std::wstring::npos ? std::wstring::npos : bar - start);
    return !exe.empty();
}

std::wstring Lower(std::wstring s) {
    for (auto& c : s) c = (wchar_t)towlower(c);
    return s;
}

// The running processes: parent and file name (lower case) of each.
struct ProcessEntry { DWORD parent; std::wstring exe; };
std::unordered_map<DWORD, ProcessEntry> ListProcesses() {
    std::unordered_map<DWORD, ProcessEntry> out;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return out;
    PROCESSENTRY32W pe{ sizeof(pe) };
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
        out[pe.th32ProcessID] = { pe.th32ParentProcessID, Lower(pe.szExeFile) };
    CloseHandle(snap);
    return out;
}

// The process of a program to capture: the first one not started by the same program (the
// main process; its children come with it). 0 when the program is not running.
DWORD FindAppProcess(const std::wstring& exe) {
    const std::wstring want = Lower(exe);
    const auto procs = ListProcesses();
    DWORD any = 0;
    for (const auto& [pid, e] : procs) {
        if (e.exe != want) continue;     // FluxOMT itself too: the synchronisation measurement captures its own beeps
        const auto parent = procs.find(e.parent);
        if (parent == procs.end() || parent->second.exe != want) return pid;
        if (!any) any = pid;
    }
    return any;
}

// Signalled by the capture clients of applications, which must have an event; nobody waits on
// it (the strips are read on a clock), so one for all of them, for the life of the process.
HANDLE AppCaptureEvent() {
    static HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    return event;
}

class ActivationDone : public IActivateAudioInterfaceCompletionHandler, public IAgileObject {
public:
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ~ActivationDone() { CloseHandle(done); }
    STDMETHODIMP QueryInterface(REFIID iid, void** out) override {
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IActivateAudioInterfaceCompletionHandler))
            *out = static_cast<IActivateAudioInterfaceCompletionHandler*>(this);
        else if (iid == __uuidof(IAgileObject)) *out = static_cast<IAgileObject*>(this);
        else { *out = nullptr; return E_NOINTERFACE; }
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return (ULONG)InterlockedIncrement(&refs_); }
    STDMETHODIMP_(ULONG) Release() override {
        const LONG n = InterlockedDecrement(&refs_);
        if (n == 0) delete this;
        return (ULONG)n;
    }
    STDMETHODIMP ActivateCompleted(IActivateAudioInterfaceAsyncOperation*) override { SetEvent(done); return S_OK; }
private:
    LONG refs_ = 1;
};

struct OpenedDevice;
bool OpenAppLoopback(DWORD pid, bool exclude, const std::wstring& id, OpenedDevice& out);

// Runs on the device thread. May block.
bool OpenDevice(IMMDeviceEnumerator* en, AudioKind kind, const std::wstring& id, OpenedDevice& out) {
    ComPtr<IMMDevice> dev;
    const EDataFlow flow = kind == AudioKind::Output ? eRender : eCapture;
    const HRESULT hr = id.empty() ? en->GetDefaultAudioEndpoint(flow, eConsole, &dev) : en->GetDevice(id.c_str(), &dev);
    if (FAILED(hr) || !dev) return false;
    DWORD state = 0;
    if (FAILED(dev->GetState(&state)) || state != DEVICE_STATE_ACTIVE) return false;
    LPWSTR wid = nullptr;
    if (SUCCEEDED(dev->GetId(&wid)) && wid) { out.openId = wid; CoTaskMemFree(wid); }

    ComPtr<IAudioClient> c;
    if (FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(c.GetAddressOf())))) return false;
    WAVEFORMATEX* mix = nullptr;
    if (FAILED(c->GetMixFormat(&mix)) || !mix) return false;
    const int channels = mix->nChannels;
    DWORD mask = 0;
    if (mix->wFormatTag == WAVE_FORMAT_EXTENSIBLE && mix->cbSize >= 22)
        mask = reinterpret_cast<WAVEFORMATEXTENSIBLE*>(mix)->dwChannelMask;
    CoTaskMemFree(mix);
    if (channels < 1 || channels > 64) return false;

    // Ask WASAPI for 48 kHz float with the device's own channel layout; Windows' high quality
    // converter handles the sample rate, we do the fold-down to stereo ourselves.
    WAVEFORMATEXTENSIBLE wf{};
    wf.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    wf.Format.nChannels = (WORD)channels;
    wf.Format.nSamplesPerSec = kRate;
    wf.Format.wBitsPerSample = 32;
    wf.Format.nBlockAlign = (WORD)(channels * 4);
    wf.Format.nAvgBytesPerSec = kRate * channels * 4;
    wf.Format.cbSize = 22;
    wf.Samples.wValidBitsPerSample = 32;
    wf.dwChannelMask = mask ? mask : (channels == 1 ? 0x4u : channels == 2 ? 0x3u : 0u);
    wf.SubFormat = kSubtypeFloat;
    DWORD flags = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    if (kind == AudioKind::Output) flags |= AUDCLNT_STREAMFLAGS_LOOPBACK;
    if (FAILED(c->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, kDeviceBuffer, 0, &wf.Format, nullptr))) return false;
    ComPtr<IAudioCaptureClient> cc;
    if (FAILED(c->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void**>(cc.GetAddressOf())))) return false;
    if (FAILED(c->Start())) return false;

    out.client = c;
    out.cap = cc;
    out.nch = channels;
    out.mask = mask;
    return true;
}

// Windows' capture of one process tree (Windows 10 2004 and later), 48 kHz float stereo.
bool OpenAppLoopback(DWORD pid, bool exclude, const std::wstring& id, OpenedDevice& out) {
    AUDIOCLIENT_ACTIVATION_PARAMS ap{};
    ap.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    ap.ProcessLoopbackParams.TargetProcessId = pid;
    ap.ProcessLoopbackParams.ProcessLoopbackMode = exclude ? PROCESS_LOOPBACK_MODE_EXCLUDE_TARGET_PROCESS_TREE
                                                           : PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;
    PROPVARIANT pv;
    PropVariantInit(&pv);
    pv.vt = VT_BLOB;
    pv.blob.cbSize = sizeof(ap);
    pv.blob.pBlobData = reinterpret_cast<BYTE*>(&ap);
    auto* handler = new ActivationDone;
    ComPtr<IActivateAudioInterfaceAsyncOperation> op;
    HRESULT hr = ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, __uuidof(IAudioClient), &pv, handler, &op);
    const bool done = SUCCEEDED(hr) && WaitForSingleObject(handler->done, 5000) == WAIT_OBJECT_0;
    handler->Release();
    if (!done) return false;
    HRESULT activated = E_FAIL;
    ComPtr<IUnknown> unk;
    if (FAILED(op->GetActivateResult(&activated, &unk)) || FAILED(activated) || !unk) return false;
    ComPtr<IAudioClient> c;
    if (FAILED(unk.As(&c))) return false;
    WAVEFORMATEX wf{};
    wf.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    wf.nChannels = 2;
    wf.nSamplesPerSec = kRate;
    wf.wBitsPerSample = 32;
    wf.nBlockAlign = 8;
    wf.nAvgBytesPerSec = kRate * 8;
    const DWORD flags = AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
    hr = c->Initialize(AUDCLNT_SHAREMODE_SHARED, flags | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM, kDeviceBuffer, 0, &wf, nullptr);
    if (FAILED(hr)) hr = c->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, kDeviceBuffer, 0, &wf, nullptr);
    if (FAILED(hr) || FAILED(c->SetEventHandle(AppCaptureEvent()))) return false;
    ComPtr<IAudioCaptureClient> cc;
    if (FAILED(c->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void**>(cc.GetAddressOf())))) return false;
    if (FAILED(c->Start())) return false;
    out.client = c;
    out.cap = cc;
    out.nch = 2;
    out.mask = 0x3;
    out.openId = id;
    return true;
}

struct Source {
    AudioKind kind = AudioKind::Output;

    // requested by the UI (guarded by Impl::cfgMx)
    std::wstring wantId = L"off";

    // shared
    std::atomic<float> gain{ 1.0f };
    std::atomic<bool>  muted{ false };
    std::atomic<bool>  mono{ false };
    std::atomic<int>   delayFrames{ 0 };        // this strip held back against the others (a late microphone's partners)
    std::atomic<float> clockAhead{ 0.0f };      // ms between a packet's arrival and the device's own time for it (diagnostics)
    std::atomic<float> peakL{ 0.0f }, peakR{ 0.0f };
    std::atomic<bool>  open{ false };
    std::atomic<bool>  lost{ false };       // set by the mix thread when the device stopped answering
    std::atomic<int64_t> adoptedAt{ 0 };    // QPC time the mix thread took the device over

    // device thread -> mix thread hand-over (guarded by Impl::devMx)
    bool hasPending = false, pendingClose = false;
    OpenedDevice pending;

    // mix thread only (no allocation once constructed)
    ComPtr<IAudioClient>        client;
    ComPtr<IAudioCaptureClient> cap;
    int   nch = 0;
    float cl[64] = {}, cr[64] = {};         // fold-down coefficients per input channel
    std::vector<float> ring;                // interleaved stereo
    int    count = 0;                       // frames stored
    double pos = kHist;                     // fractional read position
    bool   primed = false, fadeIn = false;
    double fillAvg = kBaseAhead;
    double margin = 0;                      // extra safety earned by underruns on a jittery device
    double lastTarget = 0;                  // buffering asked for at the previous block
    double lead = 0, leadAvg = 0;           // loopback: frames between the hand-over and the playback
    int    leadCount = 0;
    int64_t lastPacket = -1000;             // block index of the last packet received
    float  faderCur = 1.0f, mixCur = 1.0f;
    float  monoRmsL = 0.0f, monoRmsR = 0.0f;   // smoothed level of each side, for the mono blend
    float  monoWeight = 0.5f;                   // share of the left side in the mono signal

    // Mono: both sides get the same signal. A microphone on one input of a stereo pair (the left
    // of "Analog 7+8") is heard on both sides at its own level, whichever side it is on; the same
    // signal on both sides stays at its level; two different signals are blended. Each side counts
    // in proportion to its level, followed over about 300 ms, so the blend never pumps; on
    // silence the blend stays as it was.
    void MakeMono(float* x, int frames) {
        double eL = 0.0, eR = 0.0;
        for (int i = 0; i < frames; i++) { eL += (double)x[2 * i] * x[2 * i]; eR += (double)x[2 * i + 1] * x[2 * i + 1]; }
        const float rmsL = (float)std::sqrt(eL / frames), rmsR = (float)std::sqrt(eR / frames);
        const float k = 1.0f - std::exp(-(float)frames / (0.3f * kRate));
        monoRmsL += (rmsL - monoRmsL) * k;
        monoRmsR += (rmsR - monoRmsR) * k;
        const float w0 = monoWeight;
        const float total = monoRmsL + monoRmsR;
        if (total > 3.2e-5f) monoWeight = monoRmsL / total;     // above -90 dBFS: someone is there
        const float w1 = monoWeight;
        for (int i = 0; i < frames; i++) {
            const float w = w0 + (w1 - w0) * (float)(i + 1) / frames;
            const float m = x[2 * i] * w + x[2 * i + 1] * (1.0f - w);
            x[2 * i] = m;
            x[2 * i + 1] = m;
        }
    }

    Source() : ring((size_t)kRingCap * 2, 0.0f) { ResetRing(); }

    void ResetRing() {
        std::fill(ring.begin(), ring.begin() + kHist * 2, 0.0f);
        count = kHist;
        pos = kHist;
        primed = false;
        fillAvg = kBaseAhead;
    }

    void BuildFoldDown(DWORD mask) {
        std::fill(std::begin(cl), std::end(cl), 0.0f);
        std::fill(std::begin(cr), std::end(cr), 0.0f);
        if (nch == 1) { cl[0] = cr[0] = 1.0f; return; }
        // No layout information (typical of multi-channel audio interfaces): the first pair is the
        // stereo signal, the other inputs are separate sources and must not bleed into it.
        if (nch == 2 || mask == 0) { cl[0] = 1.0f; cr[1] = 1.0f; return; }
        const float c = 0.70710678f;
        int ch = 0;
        for (int bit = 0; bit < 18 && ch < nch; bit++) {
            if (!(mask & (1u << bit))) continue;
            switch (1u << bit) {
            case 0x1:   cl[ch] = 1.0f; break;               // front left
            case 0x2:   cr[ch] = 1.0f; break;               // front right
            case 0x4:   cl[ch] = cr[ch] = c; break;         // centre
            case 0x8:   break;                              // LFE
            case 0x10:  cl[ch] = c; break;                  // back left
            case 0x20:  cr[ch] = c; break;                  // back right
            case 0x40:  cl[ch] = c; break;                  // front left of centre
            case 0x80:  cr[ch] = c; break;                  // front right of centre
            case 0x100: cl[ch] = cr[ch] = 0.5f; break;      // back centre
            case 0x200: cl[ch] = c; break;                  // side left
            case 0x400: cr[ch] = c; break;                  // side right
            default: break;
            }
            ch++;
        }
    }

    // Drops what was already played from the front of the ring.
    void Compact() {
        const int adv = (int)pos - kHist;
        if (adv <= 0) return;
        std::memmove(ring.data(), ring.data() + (size_t)adv * 2, (size_t)(count - adv) * 2 * sizeof(float));
        count -= adv;
        pos -= adv;
    }

    // Moves the read position `frames` ahead (the sound catches up), cross-fading over 5 ms from
    // what would have played into what plays now, so the cut is inaudible.
    void SkipAhead(int frames) {
        const int from = (int)pos, to = from + frames;
        if (frames < kFade || to + kFade > count) { pos += frames; return; }
        float* x = ring.data();
        for (int i = 0; i < kFade; i++) {
            const float g = (float)(i + 1) / kFade;
            x[2 * (to + i)] = x[2 * (from + i)] * (1.0f - g) + x[2 * (to + i)] * g;
            x[2 * (to + i) + 1] = x[2 * (from + i) + 1] * (1.0f - g) + x[2 * (to + i) + 1] * g;
        }
        pos += frames;
    }

    // Holds the sound back by `frames`: the next 5 ms fade out, silence follows, then the sound
    // comes back from the same point with a fade-in. False when there is no room.
    bool HoldBack(int frames) {
        Compact();
        const int at = (int)pos;
        if (frames < kFade || count + frames > kRingCap || at + kFade > count) return false;
        float* x = ring.data();
        std::memmove(x + (size_t)(at + frames) * 2, x + (size_t)at * 2, (size_t)(count - at) * 2 * sizeof(float));
        for (int i = 0; i < kFade; i++) {
            const float g = (float)(i + 1) / kFade;
            // the moved sound fades in; its copy left behind fades out
            x[2 * (at + frames + i)] *= g;          x[2 * (at + frames + i) + 1] *= g;
            x[2 * (at + i)] *= 1.0f - g;            x[2 * (at + i) + 1] *= 1.0f - g;
        }
        if (frames > kFade) std::memset(x + (size_t)(at + kFade) * 2, 0, (size_t)(frames - kFade) * 2 * sizeof(float));
        count += frames;
        return true;
    }

    void Push(const float* src, int frames) {
        if (frames <= 0) return;
        if (frames > kRingCap / 2) { if (src) src += (size_t)(frames - kRingCap / 2) * nch; frames = kRingCap / 2; }
        if (count + frames > kRingCap) Compact();
        if (count + frames > kRingCap) {
            const int drop = std::min(count, count + frames - kRingCap);
            std::memmove(ring.data(), ring.data() + (size_t)drop * 2, (size_t)(count - drop) * 2 * sizeof(float));
            count -= drop;
            pos = std::max((double)kHist, pos - drop);
        }
        float* dst = ring.data() + (size_t)count * 2;
        if (!src) {
            std::memset(dst, 0, (size_t)frames * 2 * sizeof(float));
        } else if (nch == 2) {
            for (int i = 0; i < frames * 2; i++) dst[i] = Sane(src[i]);
        } else if (nch == 1) {
            for (int i = 0; i < frames; i++) { const float v = Sane(src[i]); dst[2 * i] = v; dst[2 * i + 1] = v; }
        } else {
            for (int i = 0; i < frames; i++) {
                float l = 0.0f, r = 0.0f;
                const float* f = src + (size_t)i * nch;
                for (int c = 0; c < nch; c++) { const float v = Sane(f[c]); l += v * cl[c]; r += v * cr[c]; }
                dst[2 * i] = l; dst[2 * i + 1] = r;
            }
        }
        count += frames;
    }

    // Empties the device buffer. Returns false when the device went away.
    bool Drain(int64_t block) {
        for (;;) {
            UINT32 packet = 0;
            HRESULT hr = cap->GetNextPacketSize(&packet);
            if (FAILED(hr)) return false;
            if (packet == 0) return true;
            BYTE* data = nullptr;
            UINT32 frames = 0;
            DWORD flags = 0;
            UINT64 devicePos = 0, playedAt = 0;
            hr = cap->GetBuffer(&data, &frames, &flags, &devicePos, &playedAt);
            if (FAILED(hr)) return false;
            if (hr == AUDCLNT_S_BUFFER_EMPTY) return true;
            if (frames && !(flags & (AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR | AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY)))
                TrackLead(playedAt, frames);
            Push((flags & AUDCLNT_BUFFERFLAGS_SILENT) ? nullptr : reinterpret_cast<const float*>(data), (int)frames);
            cap->ReleaseBuffer(frames);
            if (frames) lastPacket = block;
            // samples were lost upstream: the fill level jumped, do not let the average chase it
            if ((flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) && primed) fillAvg = count - pos;
        }
    }

    // Loopback hands the sound over when Windows mixes it, which is before the sound card plays
    // it (tens of milliseconds with a large device buffer). `playedAt` is when the first frame of
    // the packet is heard: the strip is held back by that much, so that the stream has the sound
    // where the listener at the PC hears it - in step with what is on the screen at that moment.
    void TrackLead(UINT64 playedAt, UINT32 frames) {
        const int64_t q = QpcNow(), f = QpcFreq();
        const int64_t now = (q / f) * kTicksPerSecond + (q % f) * kTicksPerSecond / f;
        const double ahead = ((int64_t)playedAt - now) * (double)kRate / kTicksPerSecond + frames;     // in frames, end of packet
        if (ahead < -kRate * 0.25 || ahead > kRate * 0.5) return;       // not a usable clock
        leadAvg += (ahead - leadAvg) * (leadCount < 50 ? 1.0 / (leadCount + 1) : 0.02);
        leadCount++;
        clockAhead.store((float)(leadAvg * 1000.0 / kRate), std::memory_order_relaxed);
        // Every strip is lined up on its device's clock: a loopback of the output is held back by
        // its lead (heard after it is handed over); an input was recorded before it arrived (a
        // negative figure) and waits that much less than the others, within the room they all
        // leave. The capture of one application dates its packets too, but not by when they are
        // heard (measured: following it makes that sound 10 ms early): only a lead counts there.
        // Settled on the first 20 packets, then following only real changes (another buffer
        // size): each change is a splice.
        const double floor = kind == AudioKind::Input ? -kLeadRoom : 0.0;
        if (leadCount == 20 || (leadCount > 20 && std::fabs(leadAvg - lead) > kBlock)) lead = std::clamp(std::round(leadAvg), floor, kRate * 0.25);
    }

    // An underrun while packets keep arriving means the device delivers in bursts larger than our
    // safety margin: earn 10 ms more (up to 90 ms). Silence on a loopback device is not that.
    void Underrun(int64_t block) {
        // A loopback device simply stops sending packets when nothing plays: the ring then runs
        // dry two blocks after the last one, which is silence, not jitter.
        if (block - lastPacket <= (kind == AudioKind::Output ? 1 : 2)) margin = std::min(margin + kBlock, kMaxMargin);
        ResetRing();
    }

    // Produces one block of interleaved stereo re-timed to the stream clock. False = nothing to play.
    bool Produce(float* out, double target, bool catchingUp, int64_t block) {
        target += margin + lead;
        double ahead = count - pos;
        if (!primed) {
            if (ahead < target) return false;
            if (ahead > target + 2400) pos = count - target;
            primed = true;
            fadeIn = true;
            fillAvg = count - pos;
        } else if (std::fabs(target - lastTarget) >= kFade) {
            // The synchronisation delay was changed: apply it now, with fades, rather than letting
            // the drift correction creep towards it at 3 ms per second.
            const int change = (int)std::lround(target - lastTarget);
            if (change > 0) { if (HoldBack(change)) fillAvg += change; }
            else if (ahead + change > kHalf + kFade) { SkipAhead(-change); fillAvg += change; }
        } else if (ahead > target + kRate * 0.3) {
            SkipAhead((int)(ahead - target));   // far too much buffered: back to nominal latency
            fillAvg = target;
        }
        lastTarget = target;
        ahead = count - pos;
        if (!catchingUp) fillAvg += (ahead - fillAvg) * 0.005;     // a burst is not a trend
        const double ratio = 1.0 + std::clamp((fillAvg - target) / (kRate * 8.0), -0.003, 0.003);
        bool ranDry = false;
        const int needed = (int)std::ceil(pos + kBlock * ratio) + kHalf + 1;
        if (needed > count) {
            // Ran dry. Normal for loopback when nothing is playing. Play out what is left, padded
            // with silence and faded, rather than cutting the tail of the sound.
            if (count - pos <= kHalf) { Underrun(block); return false; }
            Push(nullptr, needed - count);
            ranDry = true;
        }
        const float* x = ring.data();
        double p = pos;
        for (int i = 0; i < kBlock; i++, p += ratio) {
            const int ip = (int)p;
            const float f = (float)(p - ip) * kPhases;
            int ph = (int)f;
            float a = f - (float)ph;
            if (ph >= kPhases) { ph = kPhases - 1; a = 1.0f; }   // float rounding at the very end of a phase
            const float* h0 = g_sinc[ph];
            const float* h1 = g_sinc[ph + 1];
            const float* s = x + (size_t)(ip - kHist) * 2;
            float l = 0.0f, r = 0.0f;
            for (int j = 0; j < kTaps; j++) {
                const float c = h0[j] + (h1[j] - h0[j]) * a;
                l += s[2 * j] * c;
                r += s[2 * j + 1] * c;
            }
            out[2 * i] = l;
            out[2 * i + 1] = r;
        }
        if (fadeIn) {
            for (int i = 0; i < kFade; i++) { const float g = (float)(i + 1) / kFade; out[2 * i] *= g; out[2 * i + 1] *= g; }
            fadeIn = false;
        }
        if (ranDry) {
            for (int i = 0; i < kBlock; i++) { const float g = 1.0f - (float)i / kBlock; out[2 * i] *= g; out[2 * i + 1] *= g; }
            Underrun(block);
            return true;
        }
        pos = p;
        // what was played is dropped in batches of 100 ms: with a long delay in the ring, moving
        // everything on every block would be 20 MB per second of copying on this thread
        if ((int)pos - kHist >= kRate / 10) Compact();
        return true;
    }

    // After a stall: whatever piled up in the device buffer is late; go back to nominal latency.
    void Resync(double target) {
        target += margin + lead;
        if (primed && count - pos > target) {
            SkipAhead((int)(count - pos - target));
            fillAvg = target;
        }
    }
};

// Stereo-linked look-ahead peak limiter: instant, distortion-free attack (the gain is already
// down when the peak arrives), smooth 200 ms release. Guarantees the mix never clips.
struct Limiter {
    float dl[kLook] = {}, dr[kLook] = {};
    int   di = 0;
    float envBuf[kWin], minBuf[kWin];
    int   ei = 0, mi = 0;
    double minSum = kWin;
    float env = 1.0f;
    int   quiet = 1 << 20;
    float release = 1.0f - std::exp(-1.0f / (0.2f * kRate));

    Limiter() {
        for (auto& v : envBuf) v = 1.0f;
        for (auto& v : minBuf) v = 1.0f;
    }

    float Process(float& l, float& r) {
        const float peak = std::max(std::fabs(l), std::fabs(r));
        const float g = peak > kLimiterCeiling ? kLimiterCeiling / peak : 1.0f;
        env = std::min(g, env + (1.0f - env) * release);
        float s = 1.0f;
        if (env < 0.9999f) quiet = 0; else if (quiet < (1 << 20)) quiet++;
        if (quiet <= 2 * kWin + 2) {
            envBuf[ei] = env;
            ei = (ei + 1) % kWin;
            float m = envBuf[0];
            for (int k = 1; k < kWin; k++) m = std::min(m, envBuf[k]);
            minSum += (double)m - minBuf[mi];
            minBuf[mi] = m;
            mi = (mi + 1) % kWin;
            s = (float)(minSum / kWin);
        } else if (quiet == 2 * kWin + 3) {
            for (auto& v : envBuf) v = 1.0f;
            for (auto& v : minBuf) v = 1.0f;
            minSum = kWin;
        }
        const float ol = dl[di] * s, orr = dr[di] * s;
        dl[di] = l; dr[di] = r;
        di = (di + 1) % kLook;
        l = std::clamp(ol, -1.0f, 1.0f);
        r = std::clamp(orr, -1.0f, 1.0f);
        return s;
    }
};

// Wakes the device thread as soon as Windows reports a device change (plugged, unplugged,
// default changed) instead of waiting for the next poll or retry.
class DeviceNotifier final : public IMMNotificationClient {
public:
    HANDLE wake = nullptr;
    std::atomic<bool> changed{ false };
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (riid == IID_IUnknown || riid == __uuidof(IMMNotificationClient)) { *out = this; return S_OK; }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }     // owned by the engine, never freed by COM
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { Signal(); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { Signal(); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { Signal(); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow, ERole, LPCWSTR) override { Signal(); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }
private:
    void Signal() { changed = true; if (wake) SetEvent(wake); }
};

} // namespace

std::vector<AudioDeviceInfo> EnumerateAudioDevices(AudioKind kind) {
    std::vector<AudioDeviceInfo> out;
    ComPtr<IMMDeviceEnumerator> en;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) return out;
    ComPtr<IMMDeviceCollection> coll;
    if (FAILED(en->EnumAudioEndpoints(kind == AudioKind::Output ? eRender : eCapture, DEVICE_STATE_ACTIVE, &coll))) return out;
    UINT n = 0;
    coll->GetCount(&n);
    for (UINT i = 0; i < n; i++) {
        ComPtr<IMMDevice> dev;
        if (FAILED(coll->Item(i, &dev))) continue;
        LPWSTR wid = nullptr;
        if (FAILED(dev->GetId(&wid)) || !wid) continue;
        AudioDeviceInfo info;
        info.id = wid;
        CoTaskMemFree(wid);
        info.name = DeviceName(dev.Get());
        if (info.name.empty()) info.name = L"Périphérique audio";
        info.enhanced = AudioEnhancementsOn(kind, info.id);
        info.spatial = kind == AudioKind::Output && SpatialSoundOn(info.id);
        out.push_back(std::move(info));
    }
    return out;
}

std::wstring DefaultAudioDeviceName(AudioKind kind) {
    ComPtr<IMMDeviceEnumerator> en;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) return {};
    ComPtr<IMMDevice> dev;
    if (FAILED(en->GetDefaultAudioEndpoint(kind == AudioKind::Output ? eRender : eCapture, eConsole, &dev)) || !dev) return {};
    return DeviceName(dev.Get());
}

bool AudioEnhancementsOn(AudioKind kind, const std::wstring& id) {
    std::wstring endpoint = id;
    if (endpoint.empty()) {
        ComPtr<IMMDeviceEnumerator> en;
        ComPtr<IMMDevice> dev;
        LPWSTR wid = nullptr;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))) ||
            FAILED(en->GetDefaultAudioEndpoint(kind == AudioKind::Output ? eRender : eCapture, eConsole, &dev)) || !dev ||
            FAILED(dev->GetId(&wid)) || !wid) return false;
        endpoint = wid;
        CoTaskMemFree(wid);
    }
    // "{0.0.0.00000000}.{guid}": the endpoint's key is its last part. The effects are not exposed
    // through the endpoint's property store, only in its FxProperties key (readable by anyone).
    const size_t dot = endpoint.rfind(L".{");
    if (dot == std::wstring::npos) return false;
    const std::wstring path = std::wstring(L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\MMDevices\\Audio\\") +
                              (kind == AudioKind::Output ? L"Render\\" : L"Capture\\") + endpoint.substr(dot + 1) + L"\\FxProperties";
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, path.c_str(), 0, KEY_READ | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS) return false;
    bool on = false;
    // PKEY_AudioEndpoint_Disable_SysFx: 1 when the user turned the enhancements off
    DWORD disabled = 0, size = sizeof(disabled), type = 0;
    const bool off = RegQueryValueExW(key, L"{1da5d803-d492-4edd-8c23-e0c0ffee7f0e},5", nullptr, &type,
                                      reinterpret_cast<BYTE*>(&disabled), &size) == ERROR_SUCCESS && type == REG_DWORD && disabled == 1;
    if (!off) {
        // on only if the driver actually brings effects: the PKEY_FX_* lists of effect classes
        // (pre-mix, post-mix, stream, mode, endpoint, and their Windows 10 "composite" forms)
        static const int kFxKeys[] = { 1, 2, 5, 6, 7, 13, 14, 15 };
        for (int pid : kFxKeys) {
            const std::wstring name = L"{d04e05a6-594b-4fb6-a80d-01af5eed7d1d}," + std::to_wstring(pid);
            wchar_t data[1024] = {};
            DWORD bytes = sizeof(data) - 2 * sizeof(wchar_t);
            if (RegQueryValueExW(key, name.c_str(), nullptr, &type, reinterpret_cast<BYTE*>(data), &bytes) != ERROR_SUCCESS) continue;
            if (type != REG_SZ && type != REG_MULTI_SZ) continue;
            // a class id other than the null one
            for (const wchar_t* s = data; *s && s < data + bytes / sizeof(wchar_t); s += wcslen(s) + 1)
                if (*s == L'{' && wcscmp(s, L"{00000000-0000-0000-0000-000000000000}") != 0) on = true;
            if (on) break;
        }
    }
    RegCloseKey(key);
    return on;
}

namespace {
// The interface the Settings app and the Sound control panel use to change an endpoint's settings.
// Undocumented but unchanged since Windows 7; only the methods up to SetPropertyValue are declared.
MIDL_INTERFACE("f8679f50-850a-41cf-9c72-430f290290c8") IPolicyConfig : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetMixFormat(PCWSTR, WAVEFORMATEX**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(PCWSTR, INT, WAVEFORMATEX**) = 0;
    virtual HRESULT STDMETHODCALLTYPE ResetDeviceFormat(PCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(PCWSTR, WAVEFORMATEX*, WAVEFORMATEX*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(PCWSTR, INT, PINT64, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(PCWSTR, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPropertyValue(PCWSTR, BOOL fxStore, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPropertyValue(PCWSTR, BOOL fxStore, const PROPERTYKEY&, PROPVARIANT*) = 0;
};
const CLSID kPolicyConfigClient = { 0x870af99c, 0x171d, 0x4f9e, { 0xaf, 0x0d, 0xe6, 0x3d, 0xf4, 0x0c, 0x2b, 0xc9 } };
const PROPERTYKEY kDisableSysFx = { { 0x1da5d803, 0xd492, 0x4edd, { 0x8c, 0x23, 0xe0, 0xc0, 0xff, 0xee, 0x7f, 0x0e } }, 5 };
} // namespace

bool DisableAudioEnhancements(AudioKind kind, const std::wstring& id) {
    std::wstring endpoint = id;
    if (endpoint.empty()) {
        ComPtr<IMMDeviceEnumerator> en;
        ComPtr<IMMDevice> dev;
        LPWSTR wid = nullptr;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))) ||
            FAILED(en->GetDefaultAudioEndpoint(kind == AudioKind::Output ? eRender : eCapture, eConsole, &dev)) || !dev ||
            FAILED(dev->GetId(&wid)) || !wid) return false;
        endpoint = wid;
        CoTaskMemFree(wid);
    }
    ComPtr<IPolicyConfig> policy;
    if (FAILED(CoCreateInstance(kPolicyConfigClient, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&policy)))) return false;
    PROPVARIANT v;
    PropVariantInit(&v);
    v.vt = VT_UI4;
    v.ulVal = 1;
    if (FAILED(policy->SetPropertyValue(endpoint.c_str(), TRUE, kDisableSysFx, &v))) return false;
    return !AudioEnhancementsOn(kind, endpoint);     // what Windows now says
}

namespace {
std::wstring DefaultRenderId() {
    ComPtr<IMMDeviceEnumerator> en;
    ComPtr<IMMDevice> dev;
    LPWSTR wid = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))) ||
        FAILED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) || !dev || FAILED(dev->GetId(&wid)) || !wid) return {};
    std::wstring id = wid;
    CoTaskMemFree(wid);
    return id;
}
} // namespace

bool SpatialSoundOn(const std::wstring& id) {
    const std::wstring endpoint = id.empty() ? DefaultRenderId() : id;
    if (endpoint.empty()) return false;
    try {
        // WinRT names the endpoint by its device interface path
        const std::wstring path = L"\\\\?\\SWD#MMDEVAPI#" + endpoint + L"#{e6327cad-dcec-4949-ae8a-991e976a79d2}";
        const auto config = winrt::Windows::Media::Audio::SpatialAudioDeviceConfiguration::GetForDeviceId(path);
        const std::wstring active = config.ActiveSpatialAudioFormat().c_str();
        return !active.empty() && active != L"{00000000-0000-0000-0000-000000000000}";
    } catch (...) {
        return false;       // before Windows 10 1809, or the endpoint went away
    }
}

bool DisableSpatialSound(const std::wstring& id) {
    const std::wstring endpoint = id.empty() ? DefaultRenderId() : id;
    if (endpoint.empty()) return false;
    try {
        // Documented, and accepted from a desktop application: the null class id is "no format".
        // (Writing the endpoint's format property instead leaves the spatial service running.)
        const std::wstring path = L"\\\\?\\SWD#MMDEVAPI#" + endpoint + L"#{e6327cad-dcec-4949-ae8a-991e976a79d2}";
        const auto config = winrt::Windows::Media::Audio::SpatialAudioDeviceConfiguration::GetForDeviceId(path);
        const auto result = config.SetDefaultSpatialAudioFormatAsync(L"{00000000-0000-0000-0000-000000000000}").get();
        if (result.Status() != winrt::Windows::Media::Audio::SetDefaultSpatialAudioFormatStatus::Succeeded) return false;
    } catch (...) {
        return false;
    }
    for (int i = 0; i < 10; i++) {          // what Windows now reports
        if (!SpatialSoundOn(endpoint)) return true;
        Sleep(100);
    }
    return false;
}

bool AppAudioSupported() {
    // the capture of one process tree came with Windows 10 version 2004 (build 19041)
    using Fn = LONG (WINAPI*)(OSVERSIONINFOW*);
    static const bool ok = [] {
        auto get = reinterpret_cast<Fn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion"));
        OSVERSIONINFOW v{ sizeof(v) };
        return get && get(&v) == 0 && (v.dwMajorVersion > 10 || (v.dwMajorVersion == 10 && v.dwBuildNumber >= 19041));
    }();
    return ok;
}

namespace {
// "Google Chrome" for chrome.exe: the description in the program's file, else its name.
std::wstring ProgramName(DWORD pid, const std::wstring& exe) {
    std::wstring name;
    if (HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        wchar_t path[MAX_PATH * 2];
        DWORD n = ARRAYSIZE(path);
        if (QueryFullProcessImageNameW(h, 0, path, &n)) {
            DWORD ignored = 0;
            const DWORD size = GetFileVersionInfoSizeW(path, &ignored);
            std::vector<BYTE> info(size);
            struct Lang { WORD lang, page; }* langs = nullptr;
            UINT len = 0;
            if (size && GetFileVersionInfoW(path, 0, size, info.data()) &&
                VerQueryValueW(info.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&langs), &len) && len >= sizeof(Lang)) {
                wchar_t key[64];
                swprintf_s(key, L"\\StringFileInfo\\%04x%04x\\FileDescription", langs[0].lang, langs[0].page);
                wchar_t* text = nullptr;
                if (VerQueryValueW(info.data(), key, reinterpret_cast<void**>(&text), &len) && text && len > 1) name = text;
            }
        }
        CloseHandle(h);
    }
    while (!name.empty() && iswspace(name.back())) name.pop_back();
    if (name.empty()) {
        name = exe;
        if (name.size() > 4 && Lower(name.substr(name.size() - 4)) == L".exe") name.resize(name.size() - 4);
        if (!name.empty()) name[0] = (wchar_t)towupper(name[0]);
    }
    return name;
}
} // namespace

std::vector<AudioAppInfo> EnumerateAudioApps() {
    std::vector<AudioAppInfo> out;
    ComPtr<IMMDeviceEnumerator> en;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) return out;
    ComPtr<IMMDeviceCollection> devices;
    if (FAILED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &devices))) return out;
    const auto procs = ListProcesses();
    UINT count = 0;
    devices->GetCount(&count);
    for (UINT d = 0; d < count; d++) {
        ComPtr<IMMDevice> dev;
        ComPtr<IAudioSessionManager2> mgr;
        ComPtr<IAudioSessionEnumerator> sessions;
        if (FAILED(devices->Item(d, &dev)) ||
            FAILED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(mgr.GetAddressOf()))) ||
            FAILED(mgr->GetSessionEnumerator(&sessions)))
            continue;
        int n = 0;
        sessions->GetCount(&n);
        for (int k = 0; k < n; k++) {
            ComPtr<IAudioSessionControl> ctl;
            ComPtr<IAudioSessionControl2> ctl2;
            if (FAILED(sessions->GetSession(k, &ctl)) || FAILED(ctl.As(&ctl2))) continue;
            if (ctl2->IsSystemSoundsSession() == S_OK) continue;
            DWORD pid = 0;
            ctl2->GetProcessId(&pid);
            if (!pid || pid == GetCurrentProcessId()) continue;
            auto it = procs.find(pid);
            if (it == procs.end()) continue;                    // the session outlived its process
            // the main process of the program (Chrome plays its sound from a child process)
            const std::wstring exe = it->second.exe;
            DWORD root = pid;
            for (int up = 0; up < 32; up++) {
                auto parent = procs.find(procs.at(root).parent);
                if (parent == procs.end() || parent->second.exe != exe || parent->first == root) break;
                root = parent->first;
            }
            bool known = false;
            for (const auto& a : out) if (a.exe == exe) { known = true; break; }
            if (!known) out.push_back({ exe, ProgramName(root, exe) });
        }
    }
    std::sort(out.begin(), out.end(), [](const AudioAppInfo& a, const AudioAppInfo& b) { return _wcsicmp(a.name.c_str(), b.name.c_str()) < 0; });
    return out;
}


struct AudioEngine::Impl {
    Source src[kAudioStrips];
    std::mutex cfgMx;

    // hand-over between the device thread and the mix thread
    std::mutex devMx;
    std::vector<OpenedDevice> graveyard;        // devices to stop and release, on the device thread
    std::atomic<bool> anyWanted{ false };
    std::atomic<int>  delayFrames{ 0 };

    std::mutex sendMx;
    omt_send_t* sender = nullptr;
    int64_t origin = 0;
    uint32_t attachGen = 0;

    std::atomic<float> masterL{ 0.0f }, masterR{ 0.0f }, limiterMin{ 1.0f };
    std::mutex probeMx;
    std::shared_ptr<SyncProbe> probe;

    HANDLE stopMix = nullptr, stopDevice = nullptr, deviceWake = nullptr, deviceDone = nullptr;
    std::thread mixThread, deviceThread;
    DeviceNotifier notifier;

    // ---------------------------------------------------------------- device thread

    void Release(std::vector<OpenedDevice>& list) {
        for (auto& d : list) {
            if (d.client) d.client->Stop();
            d.cap.Reset();
            d.client.Reset();
        }
        list.clear();
    }

    void DeviceThread() {
        SetThreadDescription(GetCurrentThread(), L"FluxOMT audio devices");
        const bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
        {
            ComPtr<IMMDeviceEnumerator> en;
            bool registered = false;
            struct State {
                std::wstring id = L"off";
                std::wstring openId;
                DWORD   pid = 0;                // application strips: the process being captured
                bool    opened = false;
                int     failures = 0;
                int64_t nextAttempt = 0;
            } st[kAudioStrips];
            const int64_t freq = QpcFreq();
            HANDLE handles[2] = { stopDevice, deviceWake };
            auto backOff = [&](State& t, int64_t now) {
                t.failures = std::min(t.failures + 1, 5);
                t.nextAttempt = now + freq * std::min(10, 1 << (t.failures - 1));      // 1, 2, 4, 8 then every 10 s
            };

            for (;;) {
                if (WaitForMultipleObjects(2, handles, FALSE, 1000) == WAIT_OBJECT_0) break;

                // the enumerator can fail at logon or after an audio service restart: retry
                if (!en) {
                    CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en));
                    if (en) registered = SUCCEEDED(en->RegisterEndpointNotificationCallback(&notifier));
                }
                const int64_t now = QpcNow();
                // a device appeared, disappeared or became the default: retry everything now
                if (notifier.changed.exchange(false))
                    for (auto& t : st) if (!t.opened) { t.failures = 0; t.nextAttempt = 0; }

                std::vector<OpenedDevice> trash;
                {
                    std::lock_guard<std::mutex> lock(devMx);
                    trash.swap(graveyard);
                }
                std::wstring want[kAudioStrips];
                {
                    std::lock_guard<std::mutex> lock(cfgMx);
                    for (int i = 0; i < kAudioStrips; i++) want[i] = src[i].wantId;
                }
                bool any = false;
                for (int i = 0; i < kAudioStrips && en; i++) {
                    Source& s = src[i];
                    State& t = st[i];
                    if (s.lost.exchange(false)) {
                        // unplugged or invalidated: reopen when it returns. A device lost right after
                        // being taken over is failing, not unplugged: back off instead of looping.
                        t.opened = false;
                        if (now - s.adoptedAt.load() < freq * 2) backOff(t, now);
                    }
                    if (want[i] != t.id) {
                        t.id = want[i];
                        t.opened = false; t.failures = 0; t.nextAttempt = 0; t.pid = 0;
                        std::lock_guard<std::mutex> lock(devMx);
                        if (s.hasPending) trash.push_back(std::move(s.pending));
                        s.pending = OpenedDevice();
                        s.hasPending = false;
                        s.pendingClose = true;
                    }
                    if (t.id == L"off") continue;
                    any = true;
                    // the device thread prepares, the mix thread adopts (or drops) at its next block
                    auto handOver = [&](OpenedDevice& od) {
                        std::lock_guard<std::mutex> lock(devMx);
                        if (s.hasPending) trash.push_back(std::move(s.pending));
                        s.pending = std::move(od);
                        s.hasPending = true;
                        s.pendingClose = false;
                    };
                    bool exclude = false;
                    std::wstring exe;
                    if (ParseAppId(t.id, exclude, exe)) {
                        // An application: started, quit or started again since the last look?
                        const DWORD pid = FindAppProcess(exe);
                        if (t.opened && pid != t.pid) { t.opened = false; t.failures = 0; t.nextAttempt = 0; }
                        if (t.opened || now < t.nextAttempt) continue;
                        OpenedDevice od;
                        bool ok = false;
                        if (pid) ok = OpenAppLoopback(pid, exclude, t.id, od);
                        else if (exclude) ok = OpenDevice(en.Get(), AudioKind::Output, L"", od);   // nothing to leave out: all the sound
                        if (ok) {
                            t.pid = pid;
                            t.opened = true;
                            handOver(od);
                        } else if (!pid) {
                            // not running: silence until it starts (looked for every second)
                            if (t.pid) {
                                std::lock_guard<std::mutex> lock(devMx);
                                if (s.hasPending) trash.push_back(std::move(s.pending));
                                s.pending = OpenedDevice();
                                s.hasPending = false;
                                s.pendingClose = true;
                            }
                            t.pid = 0;
                        } else {
                            backOff(t, now);
                        }
                        continue;
                    }
                    if (t.opened && t.id.empty()) {
                        // follow the Windows default device when the user switches it
                        ComPtr<IMMDevice> def;
                        LPWSTR wid = nullptr;
                        if (SUCCEEDED(en->GetDefaultAudioEndpoint(s.kind == AudioKind::Output ? eRender : eCapture, eConsole, &def)) && def &&
                            SUCCEEDED(def->GetId(&wid)) && wid) {
                            if (t.openId != wid) { t.opened = false; t.failures = 0; t.nextAttempt = 0; }
                            CoTaskMemFree(wid);
                        }
                    }
                    if (!t.opened && now >= t.nextAttempt) {
                        OpenedDevice od;
                        if (OpenDevice(en.Get(), s.kind, t.id, od)) {
                            t.openId = od.openId;
                            t.opened = true;
                            std::lock_guard<std::mutex> lock(devMx);
                            if (s.hasPending) trash.push_back(std::move(s.pending));
                            s.pending = std::move(od);
                            s.hasPending = true;
                            s.pendingClose = false;
                        } else {
                            backOff(t, now);
                        }
                    } else if (t.opened && now >= t.nextAttempt + freq * 30) {
                        t.failures = 0;     // healthy for a while: forget past failures
                    }
                }
                anyWanted.store(any, std::memory_order_relaxed);
                Release(trash);
            }

            // shutdown: the mix thread is gone; release everything it handed back, on this thread
            {
                std::lock_guard<std::mutex> lock(devMx);
                for (auto& s : src) {
                    if (s.hasPending) graveyard.push_back(std::move(s.pending));
                    s.pending = OpenedDevice();
                    s.hasPending = s.pendingClose = false;
                }
            }
            Release(graveyard);
            if (en && registered) en->UnregisterEndpointNotificationCallback(&notifier);
        }
        if (com) CoUninitialize();
        SetEvent(deviceDone);
    }

    // ---------------------------------------------------------------- mix thread

    void MixThread() {
        SetThreadDescription(GetCurrentThread(), L"FluxOMT audio");
        const bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
        _mm_setcsr(_mm_getcsr() | 0x8040);      // flush denormals to zero: decaying tails stay cheap
        DWORD taskIndex = 0;
        HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);
        if (!mmcss) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);

        PreciseTimer timer;
        Limiter limiter;
        const int64_t freq = QpcFreq();
        const int64_t blockQpc = freq * kBlock / kRate;
        const int64_t t0 = QpcNow();
        int64_t  n = 0;
        uint32_t seenAttach = 0;
        int64_t  tsBase = 0, tsBlock0 = 0;
        int      connections = 0;
        bool     resync = false;
        std::vector<OpenedDevice> dead;     // dropped here, handed to the device thread for release
        dead.reserve(kAudioStrips * 2);
        std::vector<float> planar((size_t)kMaxBurst * kBlock * 2);
        float tmp[kBlock * 2];
        float mixL[kBlock], mixR[kBlock];

        for (;;) {
            // split so the product cannot overflow, whatever the uptime
            const int64_t target = t0 + (n / kBlocksPerSecond) * freq + (n % kBlocksPerSecond) * kBlock * freq / kRate;
            if (!timer.WaitUntil(target, stopMix)) break;
            const int64_t now = QpcNow();
            if (now - target > freq / 4) {      // long stall: resynchronise, never burst
                n += (now - target) * kRate / freq / kBlock;
                resync = true;
                continue;
            }
            // a short delay is caught up in one go, as a single larger frame
            const int blocks = 1 + (int)std::min<int64_t>(kMaxBurst - 1, std::max<int64_t>(0, (now - target) / blockQpc));
            const bool catchingUp = blocks > 1;

            // --- adopt or drop devices prepared by the device thread (never blocks)
            if (devMx.try_lock()) {
                for (auto& s : src) {
                    if (!s.pendingClose && !s.hasPending) continue;
                    if (s.client) {
                        OpenedDevice old;
                        old.client = std::move(s.client);
                        old.cap = std::move(s.cap);
                        graveyard.push_back(std::move(old));
                    }
                    s.open = false;
                    if (s.hasPending) {
                        s.client = std::move(s.pending.client);
                        s.cap = std::move(s.pending.cap);
                        s.nch = s.pending.nch;
                        s.BuildFoldDown(s.pending.mask);
                        s.ResetRing();
                        s.margin = 0;
                        s.lead = 0; s.leadAvg = 0; s.leadCount = 0;
                        s.pending.openId.clear();
                        s.adoptedAt = now;
                        s.open = true;
                    }
                    s.hasPending = false;
                    s.pendingClose = false;
                    s.peakL = 0.0f; s.peakR = 0.0f;
                }
                for (auto& d : dead) graveyard.push_back(std::move(d));
                dead.clear();
                devMx.unlock();
            }

            // --- capture
            const double baseTarget = kBaseAhead + kLeadRoom + delayFrames.load(std::memory_order_relaxed);
            for (auto& s : src) {
                if (!s.client) continue;
                if (!s.Drain(n)) {
                    // unplugged or invalidated: let the device thread dispose of it and retry
                    OpenedDevice old;
                    old.client = std::move(s.client);
                    old.cap = std::move(s.cap);
                    dead.push_back(std::move(old));
                    s.open = false;
                    s.lost = true;
                    SetEvent(deviceWake);
                    continue;
                }
                if (resync) s.Resync(baseTarget + s.delayFrames.load(std::memory_order_relaxed));
            }
            resync = false;

            // --- mix, block by block
            std::shared_ptr<SyncProbe> measure;
            { std::lock_guard<std::mutex> lock(probeMx); measure = probe; }
            const bool stamped = measure && seenAttach == attachGen && sender;     // timestamps known: attached
            float ml = 0.0f, mr = 0.0f, lim = 1.0f;
            const int total = blocks * kBlock;
            for (int b = 0; b < blocks; b++) {
                std::memset(mixL, 0, sizeof(mixL));
                std::memset(mixR, 0, sizeof(mixR));
                for (auto& s : src) {
                    if (!s.client) continue;
                    const float g1 = s.gain.load(std::memory_order_relaxed);
                    const float m1 = s.muted.load(std::memory_order_relaxed) ? 0.0f : 1.0f;
                    // a strip with its own delay simply keeps that much more sound buffered
                    const double target = baseTarget + s.delayFrames.load(std::memory_order_relaxed);
                    if (!s.Produce(tmp, target, catchingUp, n + b)) { s.faderCur = g1; s.mixCur = m1; continue; }
                    if (s.mono.load(std::memory_order_relaxed)) s.MakeMono(tmp, kBlock);
                    if (stamped) measure->Audio((int)(&s - src), tmp, kBlock, tsBase + (n + b - tsBlock0) * (kTicksPerSecond * kBlock / kRate));
                    const float g0 = s.faderCur, m0 = s.mixCur;
                    float pl = 0.0f, pr = 0.0f;
                    for (int i = 0; i < kBlock; i++) {
                        const float t = (float)(i + 1) / kBlock;
                        const float gf = g0 + (g1 - g0) * t;
                        const float gm = m0 + (m1 - m0) * t;
                        const float l = tmp[2 * i] * gf, r = tmp[2 * i + 1] * gf;
                        pl = std::max(pl, std::fabs(l));
                        pr = std::max(pr, std::fabs(r));
                        mixL[i] += l * gm;
                        mixR[i] += r * gm;
                    }
                    s.faderCur = g1; s.mixCur = m1;
                    StoreMax(s.peakL, pl);
                    StoreMax(s.peakR, pr);
                }
                float* outL = planar.data() + (size_t)b * kBlock;
                float* outR = planar.data() + total + (size_t)b * kBlock;
                for (int i = 0; i < kBlock; i++) {
                    float l = std::clamp(mixL[i], -64.0f, 64.0f), r = std::clamp(mixR[i], -64.0f, 64.0f);
                    lim = std::min(lim, limiter.Process(l, r));
                    outL[i] = l;
                    outR[i] = r;
                    ml = std::max(ml, std::fabs(l));
                    mr = std::max(mr, std::fabs(r));
                }
            }
            StoreMax(masterL, ml);
            StoreMax(masterR, mr);
            StoreMin(limiterMin, lim);

            // --- send
            {
                std::lock_guard<std::mutex> lock(sendMx);
                if (sender && anyWanted.load(std::memory_order_relaxed)) {
                    if (attachGen != seenAttach) {
                        seenAttach = attachGen;
                        tsBlock0 = n;
                        tsBase = (target - origin) * kTicksPerSecond / freq + kTimestampBase - kLatencyTicks;
                        if (tsBase < 0) tsBase = 0;
                        connections = 0;
                    }
                    if (n % 10 < blocks || connections == 0) connections = omt_send_connections(sender);
                    if (connections > 0) {
                        OMTMediaFrame f{};
                        f.Type = OMTFrameType_Audio;
                        f.Timestamp = tsBase + (n - tsBlock0) * (kTicksPerSecond * kBlock / kRate);
                        f.Codec = OMTCodec_FPA1;
                        f.SampleRate = kRate;
                        f.Channels = 2;
                        f.SamplesPerChannel = total;
                        f.Data = planar.data();
                        f.DataLength = total * 2 * (int)sizeof(float);
                        omt_send(sender, &f);
                    }
                }
            }
            n += blocks;
        }
        // hand everything still open back for release on the device thread
        {
            std::lock_guard<std::mutex> lock(devMx);
            for (auto& s : src) {
                if (s.client) {
                    OpenedDevice old;
                    old.client = std::move(s.client);
                    old.cap = std::move(s.cap);
                    graveyard.push_back(std::move(old));
                }
                s.open = false;
            }
            for (auto& d : dead) graveyard.push_back(std::move(d));
        }
        if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
        if (com) CoUninitialize();
    }
};

AudioEngine::AudioEngine() : d_(new Impl()) {
    for (int i = 0; i < kAudioStrips; i++) d_->src[i].kind = StripKind(i);
}
AudioEngine::~AudioEngine() {
    Stop();
    delete d_;      // null when the device thread had to be abandoned (see Stop)
}

bool AudioEngine::Start() {
    if (!d_ || d_->mixThread.joinable()) return true;
    InitSinc();
    d_->stopMix = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    d_->stopDevice = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    d_->deviceWake = CreateEventW(nullptr, FALSE, TRUE, nullptr);
    d_->deviceDone = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    d_->notifier.wake = d_->deviceWake;
    d_->deviceThread = std::thread([d = d_] { d->DeviceThread(); });
    d_->mixThread = std::thread([d = d_] { d->MixThread(); });
    return true;
}

void AudioEngine::Stop() {
    if (!d_ || !d_->mixThread.joinable()) return;
    // the mix thread first: it hands its devices back; then the device thread releases them
    SetEvent(d_->stopMix);
    d_->mixThread.join();
    SetEvent(d_->stopDevice);
    // A device can block the device thread inside a driver call for a long time (a Bluetooth
    // headset reconnecting). Never hang the application on it: after 3 s, abandon the thread
    // and its state rather than freeing memory it may still touch.
    if (WaitForSingleObject(d_->deviceDone, 3000) != WAIT_OBJECT_0) {
        d_->deviceThread.detach();
        d_ = nullptr;
        return;
    }
    d_->deviceThread.join();
    for (HANDLE h : { d_->stopMix, d_->stopDevice, d_->deviceWake, d_->deviceDone }) CloseHandle(h);
    d_->stopMix = d_->stopDevice = d_->deviceWake = d_->deviceDone = nullptr;
    d_->notifier.wake = nullptr;
}

void AudioEngine::SetDevice(int strip, const std::wstring& id) {
    if (!d_ || strip < 0 || strip >= kAudioStrips) return;
    {
        std::lock_guard<std::mutex> lock(d_->cfgMx);
        d_->src[strip].wantId = id;
    }
    if (d_->deviceWake) SetEvent(d_->deviceWake);
}
void AudioEngine::SetGain(int strip, float linear) {
    if (d_ && strip >= 0 && strip < kAudioStrips) d_->src[strip].gain = linear;
}
void AudioEngine::SetMuted(int strip, bool muted) {
    if (d_ && strip >= 0 && strip < kAudioStrips) d_->src[strip].muted = muted;
}
void AudioEngine::SetProbe(std::shared_ptr<SyncProbe> probe) {
    if (!d_) return;
    std::lock_guard<std::mutex> lock(d_->probeMx);
    d_->probe = std::move(probe);
}
float AudioEngine::StripClockAheadMs(int strip) const {
    return d_ && strip >= 0 && strip < kAudioStrips ? d_->src[strip].clockAhead.load() : 0.0f;
}
void AudioEngine::SetStripDelay(int strip, int ms) {
    if (d_ && strip >= 0 && strip < kAudioStrips) d_->src[strip].delayFrames = std::clamp(ms * kRate / 1000, 0, kMaxDelay);
}
void AudioEngine::SetMono(int strip, bool mono) {
    if (d_ && strip >= 0 && strip < kAudioStrips) d_->src[strip].mono = mono;
}
void AudioEngine::SetDelay(int ms) {
    if (d_) d_->delayFrames = std::clamp(ms * kRate / 1000, 0, kMaxDelay);
}

void AudioEngine::Attach(void* sender, int64_t originQpc) {
    if (!d_) return;
    std::lock_guard<std::mutex> lock(d_->sendMx);
    d_->sender = static_cast<omt_send_t*>(sender);
    d_->origin = originQpc;
    d_->attachGen++;
}
void AudioEngine::Detach() {
    if (!d_) return;
    std::lock_guard<std::mutex> lock(d_->sendMx);
    d_->sender = nullptr;
}

void AudioEngine::ReadStripPeak(int strip, float& left, float& right) {
    left = right = 0.0f;
    if (!d_ || strip < 0 || strip >= kAudioStrips) return;
    left = d_->src[strip].peakL.exchange(0.0f);
    right = d_->src[strip].peakR.exchange(0.0f);
}
void AudioEngine::ReadMasterPeak(float& left, float& right) {
    left = right = 0.0f;
    if (!d_) return;
    left = d_->masterL.exchange(0.0f);
    right = d_->masterR.exchange(0.0f);
}
float AudioEngine::ReadLimiterGain() { return d_ ? d_->limiterMin.exchange(1.0f) : 1.0f; }
bool AudioEngine::StripOpen(int strip) const {
    return d_ && strip >= 0 && strip < kAudioStrips && d_->src[strip].open.load();
}
