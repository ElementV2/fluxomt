// FluxOMT - the camera laid over the screen (picture in picture).
//
// One camera device, opened by a worker thread while someone needs its pictures (the stream, or
// the preview where it is placed), and shared by both: each asks for the newest frame it has not
// seen yet. Its place is kept in proportions of the picture sent, so that it stays right whatever
// the output size: left and top edges, and width (the height follows the camera's proportions).
#pragma once
#include "common.h"
#include "camera.h"
#include <deque>
#include <memory>
#include <mutex>
#include <thread>

class OverlayCamera {
public:
    OverlayCamera();
    ~OverlayCamera();
    OverlayCamera(const OverlayCamera&) = delete;
    OverlayCamera& operator=(const OverlayCamera&) = delete;

    void SetDevice(const std::wstring& id);     // empty: none
    std::wstring Device() const;
    void SetActive(bool active);                // the device is opened only while true

    // The newest frame, when there is one newer than `seq` (updated). Tightly packed rows.
    bool Frame(uint64_t& seq, std::vector<uint8_t>& buf, CameraFrame& frame);
    std::wstring Status() const;                // empty while pictures arrive
    // Holds the camera's pictures back (a camera faster than the screen it is laid over), up
    // to 500 ms: a picture is handed out that long after it arrived.
    void SetDelay(int ms);
    int Delay() const;

    // Placement, in proportions of the picture sent.
    void SetPlace(float x, float y, float w);
    void Place(float& x, float& y, float& w) const;
    float Aspect() const;                       // of the camera's pictures (16:9 until known)
    // The camera's rectangle in a picture of w x h pixels, on even pixels, inside the picture.
    RECT RectIn(int w, int h) const;

private:
    void Run();
    mutable std::mutex mx_;
    std::wstring id_;
    bool active_ = false, quit_ = false;
    HANDLE wake_ = nullptr, abort_ = nullptr;
    std::thread thread_;
    struct Held { int64_t at; uint64_t seq; std::vector<uint8_t> pixels; CameraFrame format; };
    std::deque<Held> held_;                     // newest last
    int delayMs_ = 0;
    uint64_t seq_ = 0;
    std::wstring status_;
    float x_ = 0.70f, y_ = 0.66f, w_ = 0.27f;
    float aspect_ = 16.0f / 9.0f;
};
