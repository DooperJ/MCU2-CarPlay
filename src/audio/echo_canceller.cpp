#include "audio/echo_canceller.h"
#include "audio/no_denormals.h"
#include "common/log.h"

#include <api/audio/audio_processing.h>

#include <cmath>
#include <mutex>
#include <utility>

namespace carplay {

struct EchoCanceller::Impl {
    webrtc::scoped_refptr<webrtc::AudioProcessing> apm;
    std::mutex mu; // the levels only: the library locks by itself
    double before = 0, after = 0;
    uint64_t samples = 0;
};

EchoCanceller::EchoCanceller() : impl_(std::make_unique<Impl>()) {
    webrtc::AudioProcessing::Config cfg;
    cfg.echo_canceller.enabled = true;
    cfg.high_pass_filter.enabled = true;
    cfg.noise_suppression.enabled = true; // the less noise is left, the more gain the voice gets while driving
    cfg.noise_suppression.level = webrtc::AudioProcessing::Config::NoiseSuppression::kModerate;
    auto& gain = cfg.gain_controller2;
    gain.enabled = true;
    gain.adaptive_digital.enabled = true;
    gain.adaptive_digital.initial_gain_db = 18; // it only grows while the driver speaks: too late for short sentences
    gain.adaptive_digital.max_gain_db = 36;
    gain.adaptive_digital.max_output_noise_level_dbfs = -45;
    gain.fixed_digital.gain_db = 4; // as loud as the other side, about -20 dB
    impl_->apm = webrtc::AudioProcessingBuilder().SetConfig(cfg).Create();
    if (!impl_->apm) LOGE("echo", "the echo canceller cannot be created: the other side will hear itself");
}

EchoCanceller::~EchoCanceller() = default;

void EchoCanceller::played(const int16_t* stereo, size_t frames) {
    if (!impl_->apm) return;
    const NoDenormals fast;
    static const webrtc::StreamConfig in(kRate, 2), out(kRate, 1);
    int16_t unused[kBlock];
    for (size_t i = 0; i + kBlock <= frames; i += kBlock) impl_->apm->ProcessReverseStream(stereo + i * 2, in, out, unused);
}

void EchoCanceller::clean(int16_t* mono, size_t frames) {
    if (!impl_->apm) return;
    const NoDenormals fast;
    static const webrtc::StreamConfig cfg(kRate, 1);
    const auto energy = [&] {
        double sum = 0;
        for (size_t i = 0; i < frames; ++i) sum += static_cast<double>(mono[i]) * mono[i];
        return sum;
    };
    const double before = energy();
    for (size_t i = 0; i + kBlock <= frames; i += kBlock) {
        impl_->apm->set_stream_delay_ms(0); // asked for by the library, AEC3 measures it
        impl_->apm->ProcessStream(mono + i, cfg, cfg, mono + i);
    }
    const double after = energy();
    std::lock_guard<std::mutex> lk(impl_->mu);
    impl_->before += before;
    impl_->after += after;
    impl_->samples += frames;
}

EchoCanceller::Report EchoCanceller::report() {
    Report r;
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (impl_->samples == 0) return r;
    const auto db = [&](double sum) {
        return 10 * std::log10(sum / static_cast<double>(impl_->samples) / (32768.0 * 32768.0) + 1e-10);
    };
    r.before_db = db(std::exchange(impl_->before, 0.0));
    r.after_db = db(std::exchange(impl_->after, 0.0));
    impl_->samples = 0;
    return r;
}

} // namespace carplay
