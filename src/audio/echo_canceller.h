#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

namespace carplay {

// Takes the loudspeaker out of the microphone. The car's microphone channel contains whatever the speakers play,
// about as loud as we send it, 170 ms after it left our sound channel; the other side of a call heard itself.
// WebRTC's AEC3 compares both and finds the delay by itself.
// played() and clean() may be called from different threads.
class EchoCanceller {
public:
    static constexpr int kRate = 48000;
    static constexpr size_t kBlock = 480; // 10 ms: all lengths are multiples of it

    EchoCanceller();
    ~EchoCanceller();

    void played(const int16_t* stereo, size_t frames); // right before it goes to the sound card
    void clean(int16_t* mono, size_t frames);          // from the microphone, in place

    // Since the last call, for the log. No sound is kept.
    struct Report {
        double before_db = -99, after_db = -99; // the microphone, on average
    };
    Report report();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace carplay
