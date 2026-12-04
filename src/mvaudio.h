// FluxOMT Multiviewer - listening to one source: plays the sound a receiver feeds it on Windows'
// default playback device.
//
// The receiver's thread pushes the audio as it arrives; a thread of its own hands it to WASAPI
// (shared mode, driven by the device). A small cushion (about 40 ms) absorbs the network's
// irregularity; the device is opened when sound arrives and released when it stops.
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
    void feed(const float* planar, int channels, int samples, int rate);
    void clear();                   // another source is listened to: drop what was buffered
    void setVolume(float linear);   // 0..1

private:
    struct Impl;
    Impl* d_;
};
