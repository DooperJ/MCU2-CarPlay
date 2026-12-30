#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

namespace carplay {

// Makes the microphone fit for the other side of a call, with WebRTC's audio processing:
// - Takes the loudspeaker out. The car's microphone channel contains whatever the speakers play, about as loud as
//   we send it, 170 ms after it left our sound channel; the other side heard itself. AEC3 finds the delay by itself.
// - Less noise of the car.
// - Louder: the driver's voice is only at about -37 dB in that channel, 20 dB below what comes from the other side.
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
        double before_db = -99, after_db = -99; // the microphone, and what is sent, on average
    };
    Report report();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace carplay
