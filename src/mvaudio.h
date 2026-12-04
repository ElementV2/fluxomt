// FluxOMT Multiviewer - listening to one source: plays the sound a receiver feeds it on Windows'
// default playback device.
//
// The receiver's thread pushes the audio as it arrives, with its timestamps; a thread of its own
// hands it to WASAPI (shared mode, driven by the device). A small cushion (about 20 ms) absorbs
// the network's irregularity; the device is opened when sound arrives and released when it stops.
// From the device's clock, the monitor knows which timestamp the speakers are playing: the
// picture of that instant is the one to show with it.
#pragma once
#include "common.h"
#include <memory>

class AudioMonitor {
public:
    AudioMonitor();
    ~AudioMonitor();
    AudioMonitor(const AudioMonitor&) = delete;
    AudioMonitor& operator=(const AudioMonitor&) = delete;

    // From a receiver thread: `channels` planes of `samples` 32-bit floats, one after the other.
    void feed(const float* planar, int channels, int samples, int rate, int64_t ts);
    // The sender's timestamp of the sound the speakers play right now (false: none playing).
    bool heardTimestamp(int64_t& ts);
    void clear();                   // another source is listened to: drop what was buffered
    void setVolume(float linear);   // 0..1

private:
    struct Impl;
    Impl* d_;
};
