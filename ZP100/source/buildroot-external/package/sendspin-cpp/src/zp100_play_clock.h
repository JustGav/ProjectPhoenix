// Steady "when does the queued audio finish" clock for the DSP sink.
//
// The driver's queue length only drops when the DSP reports a finished chunk (up to 2304 bytes,
// 13 ms), so now + queue is right just after a report and up to a chunk too late before the
// next. Fed to the sync loop as it is, that looks like the speaker drifting by several
// milliseconds, and every jump over 5 ms is corrected audibly. The error is never early, so this
// follows the lowest readings: it advances by the audio written, drops at once to an earlier
// reading and creeps towards later ones only slowly, which covers clock drift.
#pragma once

#include <cstdint>

namespace zp100 {

class PlayClock {
   public:
    static constexpr int64_t kResyncUs = 30000;  // more than chunk steps explain: start again
    static constexpr int64_t kCreepDiv = 1024;   // share of a late reading taken per write

    // written_us: length of the audio just written; reading_us: now + everything queued.
    int64_t update(int64_t written_us, int64_t reading_us) {
        const int64_t next = end_us_ + written_us;
        const int64_t late = reading_us - next;
        if (!valid_ || late <= 0 || late > kResyncUs) {
            end_us_ = reading_us;
            valid_ = true;
        } else {
            end_us_ = next + late / kCreepDiv;
        }
        return end_us_;
    }

   private:
    bool valid_ = false;
    int64_t end_us_ = 0;
};

}  // namespace zp100
