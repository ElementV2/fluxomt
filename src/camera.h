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

// Pixel layouts the VMX encoder accepts directly.
enum class PixFmt { UYVY, YUY2, NV12, YV12, I420, BGRX };     // YV12 = planes Y,V,U ; I420 = planes Y,U,V

class CameraCapture {
public:
    CameraCapture();
    ~CameraCapture();

    // Opens the device and starts streaming, preferring its largest mode that reaches the
    // requested frame rate. Must be called (and closed) on a COM thread.
    bool Open(const std::wstring& id, int fpsN, int fpsD);
    void Close();
    bool IsOpen() const;

    // Swaps the newest frame into `buf` (tightly packed rows) when one arrived since the last call.
    bool Latest(std::vector<uint8_t>& buf, int& width, int& height, int& stride, PixFmt& fmt);

    // QPC time of the last frame delivered by the device (0 if none yet).
    int64_t LastFrameTime() const;

    // Diagnostics: the step of Open() that failed, and the format in use once open.
    const std::wstring& Error() const;
    void Format(int& width, int& height, PixFmt& fmt) const;

private:
    struct Impl;
    Impl* d_;
};
