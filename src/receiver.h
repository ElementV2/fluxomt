// FluxOMT Multiviewer - receiving side: one OMT source per Receiver, on its own thread, and the
// discovery of the sources on the network.
//
// A tile asks for the preview feed: the sender then transmits only the 1/8 layer at the start of
// each VMX frame (about ten times less data) and libomt decodes just that layer. Switching a
// receiver to full quality and back happens without reconnecting.
#pragma once
#include "common.h"
#include <functional>
#include <mutex>
#include <thread>

struct ReceivedPicture {
    std::vector<uint8_t> bgra;      // 32-bit BGRX rows, `stride` bytes apart
    int width = 0, height = 0, stride = 0;
    uint64_t seq = 0;               // increases with every new picture
};

struct ReceiverInfo {
    enum State { Connecting, Live, NoSignal } state = Connecting;
    int   sourceWidth = 0, sourceHeight = 0;   // the stream's own size (the preview is 1/8 of it)
    float fps = 0;                             // pictures received per second
    float frameRate = 0;                       // the rate the sender declares
    float mbps = 0;                            // data received
    float peak[2] = {};                        // audio peak of the last moments, linear 0..1+
    bool  audio = false;                       // the source sends sound
};

class Receiver {
public:
    // `wake` is called (from the receiving thread) when there is something new to show; it must
    // be cheap: the caller coalesces it into one window message.
    Receiver(const std::string& address, bool preview, std::function<void()> wake);
    ~Receiver();
    Receiver(const Receiver&) = delete;
    Receiver& operator=(const Receiver&) = delete;

    const std::string& address() const { return address_; }
    void setPreview(bool preview);
    bool preview() const { return preview_.load(); }
    // Copies the newest picture into `out` when it is newer than out.seq. False: nothing new.
    bool latest(ReceivedPicture& out);
    ReceiverInfo info();

private:
    void loop();

    std::string address_;
    std::function<void()> wake_;
    std::atomic<bool> preview_{ true }, flagsChanged_{ false }, quit_{ false };
    std::thread thread_;

    std::mutex mx_;
    ReceivedPicture picture_;
    ReceiverInfo info_;
};

// The sources announced on the network ("HOST (Name)"), refreshed in the background.
class Discovery {
public:
    explicit Discovery(std::function<void()> changed);
    ~Discovery();
    std::vector<std::string> sources();

private:
    std::function<void()> changed_;
    std::atomic<bool> quit_{ false };
    HANDLE wakeEvent_ = nullptr;
    std::thread thread_;
    std::mutex mx_;
    std::vector<std::string> list_;
};
