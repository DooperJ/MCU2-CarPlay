#include "audio/sinc.h"

#include <algorithm>
#include <cmath>
#include <xmmintrin.h>

namespace carplay {

namespace {
constexpr double kPi = 3.14159265358979323846;

double bessel_i0(double x) {
    double sum = 1, term = 1;
    for (int k = 1; k < 60; ++k) {
        term *= (x / 2 / k) * (x / 2 / k);
        sum += term;
    }
    return sum;
}

int taps_for(double step) { return static_cast<int>(std::ceil(kSincTaps * std::max(1.0, step) / 4)) * 4; }
} // namespace

SincTable::SincTable(int taps, int phases, double cutoff, double beta)
    : taps_(taps), phases_(phases), w_(static_cast<size_t>(taps) * static_cast<size_t>(phases + 1)) {
    std::vector<double> row(static_cast<size_t>(taps));
    for (int p = 0; p <= phases; ++p) {
        double sum = 0;
        for (int t = 0; t < taps; ++t) {
            const double x = t - before() - static_cast<double>(p) / phases;
            const double u = x / (taps / 2.0); // -1..1
            const double window = std::fabs(u) >= 1 ? 0 : bessel_i0(beta * std::sqrt(1 - u * u));
            const double v = std::fabs(x) < 1e-9 ? cutoff : std::sin(kPi * cutoff * x) / (kPi * x);
            sum += row[static_cast<size_t>(t)] = v * window;
        }
        for (int t = 0; t < taps; ++t) {
            w_[static_cast<size_t>(p * taps + t)] = static_cast<float>(row[static_cast<size_t>(t)] / sum);
        }
    }
}

void SincTable::stereo(const float* at, double part, float& l, float& r) const {
    const double place = part * phases_;
    const int phase = std::min(static_cast<int>(place), phases_ - 1);
    const __m128 between = _mm_set1_ps(static_cast<float>(place - phase));
    const float* w0 = &w_[static_cast<size_t>(phase * taps_)];
    const float* w1 = w0 + taps_;
    const float* in = at - before() * 2;
    __m128 low = _mm_setzero_ps(), high = _mm_setzero_ps();
    for (int t = 0; t < taps_; t += 4, in += 8) {
        const __m128 a = _mm_loadu_ps(w0 + t);
        const __m128 w = _mm_add_ps(a, _mm_mul_ps(_mm_sub_ps(_mm_loadu_ps(w1 + t), a), between));
        low = _mm_add_ps(low, _mm_mul_ps(_mm_loadu_ps(in), _mm_unpacklo_ps(w, w)));
        high = _mm_add_ps(high, _mm_mul_ps(_mm_loadu_ps(in + 4), _mm_unpackhi_ps(w, w)));
    }
    const __m128 sum = _mm_add_ps(low, high); // L,R,L,R
    float out[4];
    _mm_storeu_ps(out, _mm_add_ps(sum, _mm_movehl_ps(sum, sum)));
    l = out[0];
    r = out[1];
}

float SincTable::mono(const float* at, double part) const {
    const double place = part * phases_;
    const int phase = std::min(static_cast<int>(place), phases_ - 1);
    const auto between = static_cast<float>(place - phase);
    const float* w0 = &w_[static_cast<size_t>(phase * taps_)];
    const float* w1 = w0 + taps_;
    const float* in = at - before();
    float sum = 0;
    for (int t = 0; t < taps_; ++t) sum += in[t] * (w0[t] + (w1[t] - w0[t]) * between);
    return sum;
}

// Every place is a whole or a half sample (32 kHz): two phases.
Downsampler::Downsampler(int out_rate)
    : step_(48000.0 / out_rate), table_(taps_for(step_), 2, 0.95 / step_, 8),
      in_(static_cast<size_t>(table_.taps() - 1), 0.0f) {}

std::vector<int16_t> Downsampler::push(const int16_t* samples, size_t count) {
    if (step_ == 1.0) return {samples, samples + count};
    in_.insert(in_.end(), samples, samples + count);
    const size_t ready = in_.size() - static_cast<size_t>(table_.taps() - 1); // places with all their neighbours
    std::vector<int16_t> out;
    out.reserve(static_cast<size_t>(static_cast<double>(count) / step_) + 1);
    for (; pos_ < static_cast<double>(ready); pos_ += step_) {
        const auto whole = static_cast<size_t>(pos_);
        const float v = table_.mono(&in_[whole + static_cast<size_t>(table_.before())], pos_ - static_cast<double>(whole));
        out.push_back(static_cast<int16_t>(std::lrint(std::clamp(v, -32768.0f, 32767.0f))));
    }
    in_.erase(in_.begin(), in_.begin() + static_cast<std::ptrdiff_t>(ready));
    pos_ -= static_cast<double>(ready);
    return out;
}

} // namespace carplay
