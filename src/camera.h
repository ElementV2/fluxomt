// FluxOMT - video capture devices through DirectShow: webcams, capture cards and virtual
// cameras (OBS Virtual Camera, vMix Video...). DirectShow is used on purpose: virtual cameras
// are DirectShow filters and are invisible to Media Foundation.
#pragma once
#include "common.h"
#include <mutex>

struct CameraInfo {
    std::wstring id;        // moniker display name, stable across sessions
    std::wstring name;
};
std::vector<CameraInfo> EnumerateCameras();     // needs COM on the calling thread

// Pixel layouts the VMX encoder accepts directly. YV12 = planes Y,V,U ; I420 = planes Y,U,V.
enum class PixFmt { UYVY, YUY2, NV12, YV12, I420, BGRX };

struct CameraFrame {
    int width = 0, height = 0, stride = 0;
    PixFmt fmt = PixFmt::YUY2;
    int colorSpace = 0;         // 601 or 709; 0 = decide from the height
};

class CameraCapture {
public:
    CameraCapture();
    ~CameraCapture();

    // Opens the device and starts streaming, preferring a mode that reaches the requested frame
    // rate and, when wantW x wantH is given, the smallest mode at least that large (else the
    // largest). Only ids of devices currently enumerated are accepted.
    // Open and Close may block for a while: call them from a worker thread with COM initialised.
    bool Open(const std::wstring& id, int fpsN, int fpsD, int wantW = 0, int wantH = 0);
    void Close();
    bool IsOpen() const;

    // When false, frames are counted but not copied (nobody is watching).
    void SetWanted(bool wanted);
    // An event that, once signalled, makes Open() give up between two attempts. Set before Open().
    void SetAbort(HANDLE event);

    // Swaps the newest frame into `buf` (tightly packed rows) when one arrived since the last call.
    bool Latest(std::vector<uint8_t>& buf, CameraFrame& frame);

    // QPC time of the last frame delivered by the device (0 if none yet).
    int64_t LastFrameTime() const;

    // Diagnostics: the step of Open() that failed, and the format in use once open.
    std::wstring Error() const;
    CameraFrame Format() const;

private:
    struct Impl;
    Impl* d_;
};
