// FluxOMT - test pattern for the synchronisation measurement: a black window over a whole screen
// that flashes white, each flash with a short 3150 Hz beep on a playback device.
//
// It notes when each flash really reached the screen and when each beep really left the sound
// card (the device's own clock): the two need not be at the same instant, since the measurement
// corrects each pair by how far apart they really were.
//
// The flash is presented through a Direct3D swap chain, whose statistics give the refresh it was
// shown on. (A window painted with GDI reaches the screen a few milliseconds after the paint,
// about 4 ms as measured here, by a delay that cannot be read.)
#pragma once
#include "common.h"
#include <atomic>
#include <mutex>
#include <thread>

struct MireEvent {
    int64_t flash = 0, beep = 0;        // 100 ns units, on the QPC clock
};

class Mire {
public:
    // Covers `screen` (desktop pixels). After `leadMs` showing `message`, `count` flashes
    // `periodMs` apart. `device`: the playback endpoint of the beeps (empty: the default one).
    Mire(const RECT& screen, const std::wstring& device, int count, int periodMs, int leadMs, const std::wstring& message);
    ~Mire();
    Mire(const Mire&) = delete;
    Mire& operator=(const Mire&) = delete;

    bool Done() const { return done_.load(); }
    int Flashes() const { return flashes_.load(); }        // so far
    std::vector<MireEvent> Events() const;
    std::wstring Error() const;

private:
    static LRESULT CALLBACK Proc(HWND, UINT, WPARAM, LPARAM);
    void Paint(HWND hwnd, HDC dc);
    void Run();
    HWND hwnd_ = nullptr, label_ = nullptr;     // the flashing window, and the message over its bottom
    std::atomic<bool> gdi_{ false };            // no Direct3D: painted with GDI, timed by the composition
    std::wstring device_, message_;
    int count_, period_, lead_;
    std::atomic<bool> white_{ false }, quit_{ false }, done_{ false };
    std::atomic<int> flashes_{ 0 };
    std::thread thread_;
    mutable std::mutex mx_;
    std::vector<MireEvent> events_;
    std::wstring error_;
};
