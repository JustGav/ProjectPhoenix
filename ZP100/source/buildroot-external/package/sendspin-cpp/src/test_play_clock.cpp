// Host test for PlayClock: a simulated DSP that reports progress in 13 ms steps.
#include <cstdio>
#include <cstdlib>

#include "zp100_play_clock.h"

static int fails = 0;
static void check(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) fails++;
}

// Writes 20 ms blocks at irregular times, returning the spread of (estimate - truth) in us once
// settled. drift_ppm: how much slower the DSP's clock runs. raw: skip the PlayClock.
static int64_t spread(int drift_ppm, bool raw, int64_t* worst) {
    zp100::PlayClock pc;
    std::srand(7);
    const int64_t step = 13061, block = 20000;
    int64_t lo = INT64_MAX, hi = INT64_MIN;
    int64_t written = 150000;  // microseconds of audio written since playback began at t=0
    for (int i = 0; i < 6000; i++) {
        written += block;
        const int64_t due = written - 150000;  // written 150 ms ahead, give or take 8 ms
        const int64_t now = due + due * drift_ppm / 1000000 + std::rand() % 8000;
        const int64_t played = now - now * drift_ppm / 1000000;
        const int64_t reported = played / step * step;
        const int64_t reading = now + (written - reported);
        const int64_t est = raw ? reading : pc.update(block, reading);
        const int64_t err = est - (now + (written - played));
        if (i < 500) continue;
        if (err < lo) lo = err;
        if (err > hi) hi = err;
    }
    *worst = hi;
    std::printf("  %s drift %d ppm: %lld to %lld us\n", raw ? "raw" : "clock", drift_ppm,
                static_cast<long long>(lo), static_cast<long long>(hi));
    return hi - lo;
}

int main() {
    int64_t w = 0;
    check(spread(0, true, &w) > 10000, "raw readings jump by more than 10 ms");
    check(spread(0, false, &w) < 1500 && w < 1500, "steady within 1.5 ms");
    check(spread(100, false, &w) < 2000 && w < 2000, "steady with the DSP 100 ppm slow");
    check(spread(-100, false, &w) < 2000 && w < 2000, "steady with the DSP 100 ppm fast");

    zp100::PlayClock pc;
    check(pc.update(20000, 1000000) == 1000000, "first reading is taken as it is");
    check(pc.update(20000, 1015000) == 1015000, "an earlier reading is taken at once");
    check(pc.update(20000, 5000000) == 5000000, "a gap starts again");
    if (fails == 0) std::printf("ALL_PLAY_CLOCK_TESTS_PASSED\n");
    return fails ? 1 : 0;
}
