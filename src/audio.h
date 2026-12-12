// FluxOMT - audio engine: an always-on OBS-style mixer.
// Four strips (2 playback devices captured in loopback, 2 inputs), each with its own device,
// fader, mute and meter, mixed to 48 kHz stereo float and sent over OMT while a stream is live.
#pragma once
#include "common.h"
#include <memory>

class SyncProbe;

enum class AudioKind { Output, Input };

constexpr int kAudioStrips = 4;
inline AudioKind StripKind(int strip) { return strip < 2 ? AudioKind::Output : AudioKind::Input; }

struct AudioDeviceInfo {
    std::wstring id;
    std::wstring name;
    bool enhanced = false;      // Windows' audio enhancements are on (AudioEnhancementsOn)
    bool spatial = false;       // spatial sound is on (SpatialSoundOn)
};
// Both need COM initialised on the calling thread.
std::vector<AudioDeviceInfo> EnumerateAudioDevices(AudioKind kind);
std::wstring DefaultAudioDeviceName(AudioKind kind);
// Windows' "audio enhancements" are on for this endpoint ("" = the default device): the driver's
// effects (Realtek, Nahimic, Dolby, noise suppression...) process the sound before FluxOMT gets
// it, a loopback included, and can leave it sounding like a badly compressed MP3 (Settings >
// System > Sound > the device > Audio enhancements).
// The default device needs COM initialised on the calling thread.
bool AudioEnhancementsOn(AudioKind kind, const std::wstring& id);
// Turns them off, as the Settings app does (through Windows' audio policy service: no
// administrator rights needed). False when Windows refused. Needs COM on the calling thread.
bool DisableAudioEnhancements(AudioKind kind, const std::wstring& id);
// Spatial sound (Windows Sonic, Dolby Atmos, DTS...) is on for this playback endpoint ("" = the
// default one): the sound is rendered for headphones, virtualised, before FluxOMT gets it. Read
// through Windows' documented SpatialAudioDeviceConfiguration (Windows 10 1809 and later; false
// before). Needs COM on the calling thread.
bool SpatialSoundOn(const std::wstring& id);
// Turns it off (SpatialAudioDeviceConfiguration, with the null format). True when Windows then
// reports it off. Blocks: call it on a thread of its own, with COM initialised multithreaded.
bool DisableSpatialSound(const std::wstring& id);

// The programs that have sound on a playback device (sound playing now or recently), by name;
// for strips that capture one application ("app:<exe>|<name>") or everything but one
// ("appx:<exe>|<name>"). Needs Windows 10 version 2004 or later (AppAudioSupported).
struct AudioAppInfo {
    std::wstring exe;       // lower case, "chrome.exe"
    std::wstring name;      // "Google Chrome"
};
std::vector<AudioAppInfo> EnumerateAudioApps();
bool AppAudioSupported();

class AudioEngine {
public:
    AudioEngine();
    ~AudioEngine();
    bool Start();
    void Stop();

    // id: L"off" disables the strip, L"" follows the Windows default device, anything else is an endpoint id.
    void SetDevice(int strip, const std::wstring& id);
    void SetGain(int strip, float linear);
    void SetMuted(int strip, bool muted);
    // Both sides get the same signal: for a microphone on one input of a stereo pair.
    void SetMono(int strip, bool mono);
    // Holds one strip back against the others, up to 500 ms: the PC's sound waits for a microphone
    // that arrives late, or the other way round. Can change while live (with fades).
    void SetStripDelay(int strip, int ms);
    // Diagnostics: how far ahead of its arrival the device dates the strip's sound, in ms.
    // Positive for a loopback (heard after it is handed over), negative for an input (recorded
    // before it arrives).
    float StripClockAheadMs(int strip) const;
    // Delays the whole mix (and its timestamps) by `ms`, to line the sound up with a picture that
    // reaches the screen later than it reaches the speakers' tap (Bluetooth output, slow source).
    void SetDelay(int ms);

    // `sender` is an omt_send_t*. Audio is only sent between Attach and Detach.
    void Attach(void* sender, int64_t originQpc);
    void Detach();

    // Peak (linear, post-fader) since the previous call.
    void ReadStripPeak(int strip, float& left, float& right);
    void ReadMasterPeak(float& left, float& right);
    // A synchronisation measurement: each strip's sound, as it goes into the mix, goes to the
    // probe too, with the timestamp it is sent with (only while attached). Null to stop.
    void SetProbe(std::shared_ptr<SyncProbe> probe);
    float ReadLimiterGain();            // lowest limiter gain since the previous call (1 = not limiting)
    bool StripOpen(int strip) const;    // the strip's device is currently being captured

private:
    struct Impl;
    Impl* d_ = nullptr;
};
