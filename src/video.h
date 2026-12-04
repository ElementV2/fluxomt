// FluxOMT - video engine: a display (DXGI desktop duplication, GPU UYVY conversion) or a capture
// device (DirectShow) -> libomt (VMX encode, network).
#pragma once
#include "common.h"

struct VideoConfig {
    std::wstring displayName;   // GDI device name (\.\DISPLAY1); empty = first display
    std::wstring displayFriendly;  // the monitor's name, to find it again if Windows renumbers displays
    std::wstring cameraId;      // when set, capture this DirectShow device instead of a display
    int  outW = 0, outH = 0;    // 0 = native resolution
    int  fpsN = 60, fpsD = 1;
    bool cursor = true;
};

struct VideoStats {
    std::atomic<uint64_t> framesSent{0};      // frames handed to OMT
    std::atomic<uint64_t> framesEncoded{0};   // frames handed to libomt's encoder
    std::atomic<uint64_t> framesDropped{0};   // ticks not sent: the sender was behind, or the delay buffer full
    std::atomic<uint64_t> framesRepeated{0};  // a new picture was not ready in time: the previous one went out again
    std::atomic<uint64_t> ticksLate{0};       // capture ticks skipped after a system stall
    std::atomic<uint64_t> bytesSent{0};       // as counted by libomt, all receivers together
    std::atomic<int> encodeMicros{0};         // time spent in omt_send (encode + queue)
    std::atomic<int> width{0}, height{0};
    std::atomic<bool> captureOk{false};
};

struct DisplayInfo {
    std::wstring deviceName;
    std::wstring label;
    int width = 0, height = 0, hz = 0;
};
std::vector<DisplayInfo> EnumerateDisplays();
std::wstring MonitorFriendlyName(const wchar_t* gdiName);   // empty if unknown

class VideoEngine {
public:
    VideoEngine();
    ~VideoEngine();
    // `sender` is an omt_send_t*. `originQpc` is the shared A/V clock origin.
    bool Start(void* sender, const VideoConfig& cfg, int64_t originQpc, std::wstring& error);
    void Stop();
    // Empty while the source delivers. Otherwise: "display" (screen not found), "gpu" (graphics
    // device unavailable), "format" (size not supported by the codec), "silent" (the device
    // stopped sending) or the failing step of the device open, with its error code.
    std::wstring CaptureError() const;
    // Delays the picture (and its timestamps) by `ms`, to line it up with a sound that reaches the
    // stream later (Bluetooth or processed microphone). Can change while live.
    void SetDelay(int64_t ticks) { delay_.store(ticks); }      // in 100 ns units, so a count of frames is exact
    VideoStats stats;

private:
    struct Impl;
    Impl* d_ = nullptr;
    std::atomic<int64_t> delay_{ 0 };
};
