#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace carplay {

// The sound between its samples, from the `taps` samples around the place (a sinc in a Kaiser window). More taps
// than kSincTaps are of no use here: the car takes 16 bits, and their own noise already is 20 dB above the rest.
constexpr int kSincTaps = 96;

class SincTable {
public:
    // `cutoff`: 1 = half the input's rate. `beta`: 11 leaves nothing above -110 dB, 8 is steeper with -80 dB.
    SincTable(int taps, int phases, double cutoff, double beta);

    int taps() const { return taps_; }
    int before() const { return taps_ / 2 - 1; } // samples needed before the place's own; taps / 2 after it

    // `at`: the sample at the place or just before it, L,R; `part` of the way to the next, 0..1.
    void stereo(const float* at, double part, float& l, float& r) const;
    float mono(const float* at, double part) const;

private:
    int taps_, phases_;
    std::vector<float> w_; // a row of taps for every phase, and one for part = 1
};

// The microphone from 48 kHz to a rate the phone asks for, without what that rate cannot hold.
class Downsampler {
public:
    explicit Downsampler(int out_rate); // 8000, 16000, 24000, 32000; 48000 passes unchanged

    // Whole 10 ms in, whole 10 ms out.
    std::vector<int16_t> push(const int16_t* samples, size_t count);

private:
    double step_;
    SincTable table_;
    std::vector<float> in_;
    double pos_ = 0; // of the next sample to come out, after the ones that lie before it
};

} // namespace carplay
