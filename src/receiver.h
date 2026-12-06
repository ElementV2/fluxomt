// FluxOMT Multiviewer - receiving side: one OMT source per Receiver, on its own thread, and the
// discovery of the sources on the network.
//
// A tile asks for the preview feed: the sender then transmits only the 1/8 layer at the start of
// each VMX frame (about ten times less data) and libomt decodes just that layer. Switching a
// receiver to full quality and back happens without reconnecting.
#pragma once
#include "common.h"
#include "mvaudio.h"
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

struct ReceivedPicture {
    std::vector<uint8_t> bgra;      // 32-bit BGRX rows, `stride` bytes apart
    int width = 0, height = 0, stride = 0;
    uint64_t seq = 0;               // increases with every picture
    int64_t ts = 0;                 // the sender's timestamp (100 ns units)
};

struct ReceiverInfo {
    enum State { Connecting, Live, NoSignal } state = Connecting;
    int   sourceWidth = 0, sourceHeight = 0;   // the stream's own size (the preview is 1/8 of it)
    float fps = 0;                             // pictures received per second
    float frameRate = 0;                       // the rate the sender declares
    float mbps = 0;                            // data received
    float peak[2] = {};                        // audio peak of the last moments, linear 0..1+
    bool  audio = false;                       // the source sends sound
    bool  preview = true;                      // the pictures are the 1/8 preview
    // Pictures lost on the way: fewer arrive than the sender announces, and its timestamps cover
    // more pictures than arrived (it dropped them because the network could not carry them),
    // apart from those libomt dropped here. A source that slows down leaves no such gap: its
    // sender repeats pictures (FluxOMT, vMix) or announces what it sends.
    float lostPercent = 0;                     // of the pictures due, over the last three seconds
    bool  networkLoss = false;                 // lost on the way in two of the last three seconds: the network is saturated
    bool  saturatedHere = false;               // this computer's network card is nearly full: the saturation is here, not at the sender
    bool  overWifi = false;                    // most of what this computer receives comes through Wi-Fi: a loss is the Wi-Fi's
};

class Receiver {
public:
    // `wake` is called from the receiving thread when there is something new to show. It must be
    // cheap and must stay valid for as long as the receiver exists (it may be called late).
    Receiver(const std::string& address, bool preview, std::function<void()> wake);
    ~Receiver();
    Receiver(const Receiver&) = delete;
    Receiver& operator=(const Receiver&) = delete;

    const std::string& address() const { return address_; }
    void setPreview(bool preview);
    bool preview() const { return preview_.load(); }
    // The newest picture (null before the first one). Several displays may hold it at once (the
    // mosaic and the full-screen output): it is never changed once published, and its buffer is
    // reused only when nobody holds it any more. Compare `seq` to tell a new one.
    std::shared_ptr<const ReceivedPicture> latest();
    // The picture to show now: while its sound is listened to, the one of the instant the
    // speakers are playing (the sound reaches them later than the picture reaches the screen),
    // else the newest.
    // `lead`: how long the picture takes to reach the screen once drawn (100 ns units). `dueIn`
    // receives how long until the next picture is due (-1: not following the sound).
    std::shared_ptr<const ReceivedPicture> displayPicture(int64_t lead = 0, int64_t* dueIn = nullptr);
    // Diagnostics, while following the sound: how old the picture chosen last was against the
    // sound heard, and how far behind its arrival the sound is heard (100 ns units; INT64_MIN: not following).
    std::atomic<int64_t> followAge{ INT64_MIN }, followBehind{ INT64_MIN };
    ReceiverInfo info();
    // The sound of this source goes to `monitor` as it arrives (null: nobody listens).
    void setMonitor(std::shared_ptr<AudioMonitor> monitor);

    // Closing a receiver waits for its thread and for libomt: never on the interface or render
    // thread. Retire() asks it to stop at once and lets a background thread finish the job when
    // nobody refers to it any more. WaitRetired() blocks until they are all gone (at exit).
    static void Retire(std::shared_ptr<Receiver> receiver);
    static void WaitRetired();

private:
    void loop();

    std::string address_;
    std::function<void()> wake_;
    std::atomic<bool> preview_{ true }, flagsChanged_{ false }, quit_{ false };
    std::thread thread_;

    std::mutex mx_;
    std::shared_ptr<ReceivedPicture> ready_;        // newest complete picture
    std::deque<std::shared_ptr<ReceivedPicture>> history_;  // while listened to: the last moments' pictures, oldest first
    ReceiverInfo info_;
    std::shared_ptr<AudioMonitor> monitor_;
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
