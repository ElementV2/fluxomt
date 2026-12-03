// FluxOMT - shared helpers (timing, COM pointers)
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wrl/client.h>
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

// OMT timestamps are expressed in 100 ns units.
constexpr int64_t kTicksPerSecond = 10'000'000;
// Constant added to every timestamp so that latency compensation never goes negative.
constexpr int64_t kTimestampBase = kTicksPerSecond / 2;

inline int64_t QpcFreq() {
    static const int64_t f = [] { LARGE_INTEGER l; QueryPerformanceFrequency(&l); return l.QuadPart; }();
    return f;
}
inline int64_t QpcNow() {
    LARGE_INTEGER l;
    QueryPerformanceCounter(&l);
    return l.QuadPart;
}

// Sub-millisecond waits on an absolute QPC deadline, interruptible by a stop event.
class PreciseTimer {
public:
    PreciseTimer() {
        // CREATE_WAITABLE_TIMER_HIGH_RESOLUTION (Windows 10 1803+): ~0.5 ms accuracy without spinning.
        timer_ = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002, TIMER_ALL_ACCESS);
        if (!timer_) timer_ = CreateWaitableTimerW(nullptr, TRUE, nullptr);
    }
    ~PreciseTimer() { if (timer_) CloseHandle(timer_); }
    PreciseTimer(const PreciseTimer&) = delete;
    PreciseTimer& operator=(const PreciseTimer&) = delete;

    // Returns false when `stop` was signalled before the deadline.
    bool WaitUntil(int64_t qpcTarget, HANDLE stop) {
        const int64_t remaining = qpcTarget - QpcNow();
        if (remaining <= 0) return WaitForSingleObject(stop, 0) != WAIT_OBJECT_0;
        LARGE_INTEGER due;
        due.QuadPart = -(remaining * kTicksPerSecond / QpcFreq());
        if (due.QuadPart == 0) due.QuadPart = -1;
        SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE);
        HANDLE handles[2] = { stop, timer_ };
        return WaitForMultipleObjects(2, handles, FALSE, INFINITE) != WAIT_OBJECT_0;
    }

private:
    HANDLE timer_ = nullptr;
};
