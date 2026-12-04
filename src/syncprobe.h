// FluxOMT - synchronisation measurement: what the stream really carries, picture and sound, with
// the timestamps they are sent with, and the detectors that find a test pattern (flash and beep)
// or hand claps in them.
//
// The engines hand every picture and every block of each audio strip to the probe while a
// measurement runs: the picture is reduced to a 32 x 18 grid of brightness, the sound to its
// level and its 3150 Hz content every 2.5 ms. Nothing else is kept.
#pragma once
#include "common.h"
#include "camera.h"
#include <mutex>

constexpr int kProbeStrips = 4;

class SyncProbe {
public:
    // The camera's part of the picture, in output pixels (the overlay camera); empty: the whole
    // picture is the camera's, or there is no camera. The rest is the screen's.
    void SetCameraRect(const RECT& r);
    void Clear();

    // From the engines (their own threads).
    // `shown`: when Windows presented this picture, on the stream's clock (0: unknown).
    void Video(const uint8_t* data, int w, int h, int pitch, PixFmt fmt, int64_t ts, int64_t shown = 0);
    void Audio(int strip, const float* interleaved, int frames, int64_t ts);

    struct Picture { int64_t ts; float screen, camera, motion; int64_t shown; };   // brightness 0..1; motion of the camera part
    struct Sound { int64_t ts; float tone, level; };                // 3150 Hz amplitude, RMS
    std::vector<Picture> Pictures() const;
    std::vector<Sound> Sounds(int strip) const;

private:
    mutable std::mutex mx_;
    RECT camera_{};
    std::vector<Picture> pictures_;
    std::vector<Sound> sounds_[kProbeStrips];
    std::vector<float> lastGrid_;
};

// ---------------------------------------------------------------- analysis (times in 100 ns ticks)

// The instants a brightness steps up (flashes): crossings of the middle between its usual level
// and its peaks, at least `gap` apart.
std::vector<int64_t> FlashOnsets(const std::vector<SyncProbe::Picture>& p, bool cameraPart, int64_t gap);
// The instants a 3150 Hz beep starts.
std::vector<int64_t> BeepOnsets(const std::vector<SyncProbe::Sound>& s, int64_t gap);
// The instants of sharp sounds (hand claps), at least `gap` apart.
std::vector<int64_t> ClapOnsets(const std::vector<SyncProbe::Sound>& s, int64_t gap);
// In the camera part, near the sound of a clap at `soundTs` (0.4 s before to 0.3 s after): the
// instant the hands meet, where their motion stops, to a fraction of a camera picture. The
// hands must stay together a moment after each clap. 0 when not found.
int64_t ClapContact(const std::vector<SyncProbe::Picture>& p, int64_t soundTs);

struct SyncResult {
    bool ok = false;
    double offsetMs = 0;        // positive: the sound comes after the picture
    double spreadMs = 0;        // typical distance of one measure from the result
    int pairs = 0, wanted = 0;
    std::wstring why;           // when not ok
};
// Pairs each picture event with the sound event nearest to it (within `window`) and corrects
// each pair by how far apart the two really happened (`realDelta`, same order as the pictures;
// empty: they happened together, as a clap). The median of what is left is the offset.
SyncResult PairEvents(const std::vector<int64_t>& pictures, const std::vector<int64_t>& sounds,
                      const std::vector<int64_t>& realDelta, int64_t window, int wanted);

// ---------------------------------------------------------------- what to set

// The settings in place when measured, and what was measured with them.
struct SyncState {
    int picture = 0;                    // picture delay, ms
    int overlay = 0;                    // the overlay camera's own delay, ms
    int strip[kProbeStrips] = {};       // each strip's delay, ms
    bool enabled[kProbeStrips] = {};    // strips not off
    bool pcSound[kProbeStrips] = {};    // strips capturing the PC's sound (the others: inputs)
    bool overlayCamera = false;         // a camera laid over the screen (else the camera, if any, is the source)
    int pcStrip = -1;                   // the "Son du PC" strip measured
    bool havePc = false;
    double pc = 0;                      // ms: the PC's sound after the screen
    bool haveMic[kProbeStrips] = {};    // the microphones measured against the camera (one measurement hears them all)
    double mic[kProbeStrips] = {};      // ms: each of them after the camera
};
enum class StripPlan { Off, Measured, SamePath, NotMeasured };
struct SyncPlan {
    bool fine = false;                  // everything measured within 15 ms: nothing to change
    int picture = 0, strip[kProbeStrips] = {};
    StripPlan why[kProbeStrips] = {};
};
// What is early waits for what is late; nothing is ever moved earlier: the picture waits for
// the latest of what was measured, and each microphone measured gets its own delay, so that
// they all arrive together. A strip that is off is left alone; another "Son du PC" strip takes
// the delay measured for the first (the same capture, the same lateness); any other strip in use
// that was not measured moves with the picture, so that it keeps its sync (a microphone not
// measured is reported, to be measured).
SyncPlan PlanSync(const SyncState& s);
