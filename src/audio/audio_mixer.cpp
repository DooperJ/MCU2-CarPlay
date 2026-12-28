#include "audio/audio_mixer.h"
#include "common/log.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <iterator>
#include <opus/opus.h>
#include <utility>

namespace carplay {

namespace {
constexpr const char* kTag = "mixer";
// Media jitter buffer: 140ms initial prime (allows 80ms ALSA prefill while keeping 60ms in mixer),
// 90ms re-prime, 80ms steady-state target (comfortably absorbs CPU/dmix jitter).
constexpr size_t kMediaPrimeFrames = 48000 * 140 / 1000;   // 6720 frames
constexpr size_t kMediaReprimeFrames = 48000 * 90 / 1000;  // 4320 frames
constexpr size_t kMediaTargetFrames = 48000 * 80 / 1000;   // 3840 frames
constexpr size_t kMediaMaxFrames = 48000 * 500 / 1000;     // 24000 frames

// MainHighAudio (102): music over Wi-Fi. The iPhone sends it in batches, up to 420 ms apart (measured in
// the car, none lost), and says how late it expects it to be heard: 1000 ms. That is the room we have;
// what the sound card holds (160 ms) and some reserve go off it. Never less than the batches need.
constexpr int kWifiMediaDefaultLatencyMs = 1000;
constexpr int kDeviceLatencyMs = 200;
constexpr int kWifiMediaMinPrimeMs = 600;
constexpr int kWifiMediaMaxPrimeMs = 2000;
constexpr size_t kWifiMediaMaxFrames = 48000 * 4; // it may also send well ahead: keep that

// Low-latency voice / AltAudio (Siri, calls, nav prompts)
constexpr size_t kVoicePrimeFrames = 48000 * 40 / 1000;    // 1920 frames
constexpr size_t kVoiceReprimeFrames = 48000 * 30 / 1000;  // 1440 frames
constexpr size_t kVoiceTargetFrames = 48000 * 40 / 1000;   // 1920 frames
constexpr size_t kVoiceMaxFrames = 48000 * 300 / 1000;     // 14400 frames

// The same over Wi-Fi (Opus). Whenever the car looks for networks the radio is away from the phone's channel
// again and again: no packet is lost, but they come late. Measured in a call with the 40 ms above: 17 gaps
// in 42 s, none lost. Packets then came up to 86 ms late, so 100 ms stay here; the other 80 ms go on to the
// sound card. A gap makes the buffer larger.
constexpr size_t kWifiVoicePrimeFrames = 48000 * 180 / 1000;
constexpr size_t kWifiVoiceReprimeFrames = 48000 * 120 / 1000;
constexpr size_t kWifiVoiceTargetFrames = 48000 * 100 / 1000;
constexpr size_t kWifiVoiceGrowFrames = 48000 * 20 / 1000;
constexpr size_t kWifiVoiceMaxTargetFrames = 48000 * 160 / 1000;
constexpr size_t kWifiVoiceMaxFrames = 48000 * 400 / 1000;

constexpr size_t kStopFadeFrames = 480;             // 10ms: a stream that ends in the middle of the sound
constexpr uint64_t kStopFadeMaxAgeMs = 200;
constexpr int kFadeFrames = 96;                     // 2ms linear fade-in/fade-out @ 48kHz
constexpr float kDuckTarget = 0.25f;                // -12 dB during AltAudio (nav/Siri)
constexpr float kDuckStep = 1.0f / (48000.0f * 0.15f); // 150ms smooth ramp
constexpr double kMaxDriftRatio = 0.0025;           // ±0.25% (~4 cents, completely inaudible)
constexpr double kDriftDeadband = 0.00015;          // exact 1:1 passthrough near target

// Between two samples: a windowed sinc over 16 of them. Straight lines were audible in the consonants of a
// call while the speed follows the phone's clock (7 kHz: 29 dB above the distortion, now as clean as the codec).
constexpr int kTaps = 16, kPhases = 256;
constexpr int kCentre = kTaps / 2 - 1; // the samples before it have been played already

struct SincTable {
    float w[kPhases + 1][kTaps];
    SincTable() {
        constexpr double pi = 3.14159265358979323846;
        for (int p = 0; p <= kPhases; ++p) {
            double sum = 0;
            for (int t = 0; t < kTaps; ++t) {
                const double x = t - kCentre - static_cast<double>(p) / kPhases;
                const double u = x / (kTaps / 2.0); // -1..1
                const double window = std::fabs(u) >= 1 ? 0 : 0.42 + 0.5 * std::cos(pi * u) + 0.08 * std::cos(2 * pi * u);
                const double s = std::fabs(x) < 1e-9 ? 1.0 : std::sin(pi * x) / (pi * x);
                w[p][t] = static_cast<float>(s * window);
                sum += s * window;
            }
            for (float& v : w[p]) v = static_cast<float>(v / sum);
        }
    }
};
static_assert(kCentre == 7, "AudioMixer::kPast");
const SincTable& sinc_table() {
    static const SincTable t;
    return t;
}

// Lost packets
constexpr int kMaxFilledMs = 1000;      // longer: the phone was away, not some packets
constexpr size_t kTailFrames = 1536;
constexpr size_t kFillFadeFrames = 1440; // 30 ms: a longer continuation would sound like a buzz
constexpr size_t kMinPeriod = 96, kMaxPeriod = 512, kMatchFrames = 480;

// The distance after which the sound at `at` repeats best, looking backwards (dir -1) or forwards (dir 1).
size_t best_period(const float* at, int channels, int dir) {
    const auto mono = [&](std::ptrdiff_t frame) {
        const float* s = at + frame * channels;
        return channels > 1 ? s[0] + s[1] : s[0];
    };
    size_t best = kMinPeriod;
    float best_score = -2.0f;
    for (size_t lag = kMinPeriod; lag <= kMaxPeriod; ++lag) {
        float xy = 0, xx = 1e-9f, yy = 1e-9f;
        for (size_t i = 0; i < kMatchFrames; ++i) {
            const std::ptrdiff_t p = dir < 0 ? -1 - static_cast<std::ptrdiff_t>(i) : static_cast<std::ptrdiff_t>(i);
            const float x = mono(p), y = mono(p + dir * static_cast<std::ptrdiff_t>(lag));
            xy += x * y;
            xx += x * x;
            yy += y * y;
        }
        const float score = xy / std::sqrt(xx * yy);
        if (score > best_score + 1e-4f) {
            best_score = score;
            best = lag;
        }
    }
    return best;
}

// `frames` of sound between `before` (its end) and `after` (its beginning): each goes on into the gap, fading.
std::vector<float> bridge(const std::vector<float>& before, const std::vector<float>& after, int channels, size_t frames) {
    const size_t ch = static_cast<size_t>(channels);
    const size_t enough = kMaxPeriod + kMatchFrames;
    std::vector<float> out(frames * ch, 0.0f);
    const size_t fade = std::min(frames, kFillFadeFrames);
    if (before.size() / ch >= enough) {
        const float* end = before.data() + before.size();
        const size_t period = best_period(end, channels, -1);
        for (size_t i = 0; i < fade; ++i) {
            const float w = 1.0f - static_cast<float>(i + 1) / static_cast<float>(fade + 1);
            for (size_t c = 0; c < ch; ++c) out[i * ch + c] += w * *(end - (period - i % period) * ch + c);
        }
    }
    if (after.size() / ch >= enough) {
        const size_t period = best_period(after.data(), channels, 1);
        for (size_t i = 0; i < fade; ++i) { // i frames before `after`
            const float w = 1.0f - static_cast<float>(i + 1) / static_cast<float>(fade + 1);
            for (size_t c = 0; c < ch; ++c) out[(frames - 1 - i) * ch + c] += w * after[(period - 1 - i % period) * ch + c];
        }
    }
    return out;
}
} // namespace

AudioMixer::AudioMixer() = default;

AudioMixer::~AudioMixer() {
    clear_all();
}

void AudioMixer::configure_thresholds(ChannelState& ch, int stream_type, const AudioFormat& fmt) {
    bool low_lat = (stream_type == 101) ||
                   (fmt.audio_type == "telephony") ||
                   (fmt.audio_type == "speechrecognition") ||
                   (fmt.audio_type == "alert");
    ch.grow_frames = 0;
    if (low_lat && fmt.codec == AudioCodecKind::Opus) {
        ch.prime_frames = kWifiVoicePrimeFrames;
        ch.reprime_frames = kWifiVoiceReprimeFrames;
        ch.target_frames = kWifiVoiceTargetFrames;
        ch.max_frames = kWifiVoiceMaxFrames;
        ch.grow_frames = kWifiVoiceGrowFrames;
    } else if (low_lat) {
        ch.prime_frames = kVoicePrimeFrames;
        ch.reprime_frames = kVoiceReprimeFrames;
        ch.target_frames = kVoiceTargetFrames;
        ch.max_frames = kVoiceMaxFrames;
    } else if (stream_type == 102) {
        const int latency = fmt.latency_ms > 0 ? fmt.latency_ms : kWifiMediaDefaultLatencyMs;
        const int prime = std::clamp(latency - kDeviceLatencyMs, kWifiMediaMinPrimeMs, kWifiMediaMaxPrimeMs);
        ch.prime_frames = static_cast<size_t>(prime) * kOutRate / 1000;
        ch.reprime_frames = ch.prime_frames * 3 / 4;
        // The average level: 80 ms move on to the sound card, and half a batch is always on its way.
        ch.target_frames = static_cast<size_t>(prime - 80 - 210) * kOutRate / 1000;
        ch.max_frames = kWifiMediaMaxFrames;
        ch.fill_smoothing = 0.004; // 5 s: the clock drifts, the batches do not matter
    } else {
        ch.prime_frames = kMediaPrimeFrames;
        ch.reprime_frames = kMediaReprimeFrames;
        ch.target_frames = kMediaTargetFrames;
        ch.max_frames = kMediaMaxFrames;
    }
    ch.avg_fill_frames = static_cast<double>(ch.target_frames);
}

void AudioMixer::open_decoder(ChannelState& ch, const AudioFormat& fmt) {
    if (ch.opus) {
        opus_decoder_destroy(ch.opus);
        ch.opus = nullptr;
    }
    ch.aac.reset();
    ch.undecodable_logged = false;
    if (fmt.codec == AudioCodecKind::Opus) {
        int err = 0;
        ch.opus = opus_decoder_create(kOutRate, fmt.channels, &err);
        if (err != OPUS_OK) {
            LOGW(kTag, "opus_decoder_create failed err=%d", err);
            ch.opus = nullptr;
        }
    } else if (fmt.codec == AudioCodecKind::AacLc) {
        ch.aac = std::make_unique<AacDecoder>(fmt.sample_rate, fmt.channels);
    }
}

void AudioMixer::clear_all() {
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& kv : channels_) {
        if (kv.second.opus) {
            opus_decoder_destroy(kv.second.opus);
            kv.second.opus = nullptr;
        }
    }
    channels_.clear();
    outro_.clear();
    main_duck_gain_ = 1.0f;
    last_logged_underruns_ = 0;
}

void AudioMixer::stream_started(int stream_type, const AudioFormat& fmt) {
    std::lock_guard<std::mutex> lk(mu_);
    auto& ch = channels_[stream_type];
    open_decoder(ch, fmt);
    ch.fmt = fmt;
    ch.fifo.clear();
    ch.resamp_pos = 0.0;
    ch.out_pos = 0.0;
    ch.prev_l = ch.prev_r = 0.0f;
    ch.last_out_l = ch.last_out_r = 0.0f;
    ch.active = true;
    ch.primed = false;
    ch.primed_periods = 0;
    ch.fade_in_rem = kFadeFrames;
    ch.fade_out_rem = 0;
    ch.underruns = 0;
    ch.tail.clear();
    std::fill(std::begin(ch.past), std::end(ch.past), 0.0f);
    ch.last_packet.clear();
    ch.packet_frames = 0;
    ch.level = {};
    if (stream_type != 101) last_logged_underruns_ = 0;
    configure_thresholds(ch, stream_type, fmt);
}

void AudioMixer::stream_stopped(int stream_type) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = channels_.find(stream_type);
    if (it != channels_.end()) {
        ChannelState& ch = it->second;
        if (ch.level.voiced > 0) {
            const double ms = 1000.0 * static_cast<double>(ch.packet_frames) / kOutRate;
            LOGI(kTag, "%s from the phone: voice %.0f dB, peak %.0f dB, %.0f kbit/s, %llu of %llu packets with sound",
                 ch.fmt.audio_type.c_str(), 10 * std::log10(ch.level.voiced_square / static_cast<double>(ch.level.voiced)),
                 20 * std::log10(static_cast<double>(ch.level.peak) + 1e-9),
                 8.0 * static_cast<double>(ch.level.voiced_bytes) / static_cast<double>(ch.level.voiced) / ms,
                 static_cast<unsigned long long>(ch.level.voiced), static_cast<unsigned long long>(ch.level.packets));
        }
        if (ch.primed) { // pause, next song: the sound fades instead of breaking off
            const float gain = stream_type == 101 ? 1.0f : main_duck_gain_;
            const size_t frames = std::min(kStopFadeFrames, ch.fifo.size() / 2);
            outro_since_ms_ = now_ms();
            outro_.resize(std::max(outro_.size(), frames * 2), 0.0f);
            for (size_t i = 0; i < frames * 2; ++i) {
                outro_[i] += ch.fifo[i] * gain * (1.0f - static_cast<float>(i / 2) / static_cast<float>(frames));
            }
        }
        if (ch.opus) opus_decoder_destroy(ch.opus);
        channels_.erase(it);
    }
}

bool AudioMixer::has_active_streams() const {
    std::lock_guard<std::mutex> lk(mu_);
    if (!outro_.empty()) return true;
    for (const auto& kv : channels_) {
        if (kv.second.active || !kv.second.fifo.empty()) return true;
    }
    return false;
}

bool AudioMixer::has_primed_audio() const {
    std::lock_guard<std::mutex> lk(mu_);
    if (channels_.empty()) return !outro_.empty(); // else a new stream decides when there is enough
    for (const auto& kv : channels_) {
        const auto& ch = kv.second;
        if (ch.primed) return true;
        size_t thresh_samples = ((ch.underruns > 0) ? ch.reprime_frames : ch.prime_frames) * 2;
        if (ch.fifo.size() >= thresh_samples) return true;
    }
    return false;
}

size_t AudioMixer::max_buffered_frames() const {
    std::lock_guard<std::mutex> lk(mu_);
    size_t best = 0;
    for (const auto& kv : channels_) {
        best = std::max(best, kv.second.fifo.size() / 2);
    }
    return best;
}

uint64_t AudioMixer::main_underruns() const {
    std::lock_guard<std::mutex> lk(mu_);
    uint64_t total = 0;
    for (const auto& kv : channels_) {
        if (kv.first != 101) total += kv.second.underruns;
    }
    return total;
}

void AudioMixer::push_interleaved_48k_locked(ChannelState& ch, const float* src, size_t src_frames,
                                             int src_rate, int src_ch) {
    if (src_frames == 0 || src_rate <= 0) return;

    auto sample_lr = [&](size_t idx, float& l, float& r) {
        if (src_ch == 1) {
            l = r = src[idx];
        } else {
            l = src[idx * 2];
            r = src[idx * 2 + 1];
        }
    };

    if (src_rate == kOutRate) {
        for (size_t i = 0; i < src_frames; ++i) {
            float l = 0, r = 0;
            sample_lr(i, l, r);
            ch.fifo.push_back(l);
            ch.fifo.push_back(r);
        }
    } else {
        // Linear interpolation to 48kHz
        double step = static_cast<double>(src_rate) / static_cast<double>(kOutRate);
        double pos = ch.resamp_pos;
        while (pos < static_cast<double>(src_frames)) {
            int i0 = static_cast<int>(std::floor(pos));
            double frac = pos - i0;
            float l0, r0, l1, r1;
            if (i0 < 0) {
                l0 = ch.prev_l; r0 = ch.prev_r;
            } else {
                sample_lr(static_cast<size_t>(i0), l0, r0);
            }
            size_t i1 = static_cast<size_t>(std::min<int>(i0 + 1, static_cast<int>(src_frames) - 1));
            sample_lr(i1, l1, r1);
            ch.fifo.push_back(static_cast<float>(l0 + (l1 - l0) * frac));
            ch.fifo.push_back(static_cast<float>(r0 + (r1 - r0) * frac));
            pos += step;
        }
        sample_lr(src_frames - 1, ch.prev_l, ch.prev_r);
        ch.resamp_pos = pos - static_cast<double>(src_frames);
    }

    // Drop oldest if buffer exceeds max_frames to keep latency bounded
    const size_t max_samples = ch.max_frames * 2;
    while (ch.fifo.size() > max_samples) {
        ch.fifo.pop_front();
        ch.fifo.pop_front();
    }
}

void AudioMixer::push_decoded_locked(ChannelState& ch, std::vector<float>& pcm, int rate, int channels, int lost) {
    const size_t width = static_cast<size_t>(std::max(1, channels));
    const size_t frames = pcm.size() / width;
    if (frames == 0) return;
    if (lost > 0 && ch.packet_frames > 0) {
        const size_t gap = static_cast<size_t>(lost) * ch.packet_frames;
        if (gap <= static_cast<size_t>(rate) * kMaxFilledMs / 1000) {
            const std::vector<float> fill = bridge(ch.tail, pcm, static_cast<int>(width), gap);
            push_interleaved_48k_locked(ch, fill.data(), gap, rate, channels);
        }
    }
    push_interleaved_48k_locked(ch, pcm.data(), frames, rate, channels);
    ch.packet_frames = frames;
    ch.tail.insert(ch.tail.end(), pcm.begin(), pcm.end());
    if (ch.tail.size() > kTailFrames * width) {
        ch.tail.erase(ch.tail.begin(), ch.tail.end() - static_cast<std::ptrdiff_t>(kTailFrames * width));
    }
}

void AudioMixer::push_payload(int stream_type, const AudioFormat& fmt, const uint8_t* data, size_t len, int lost) {
    if (!data || len == 0) return;
    std::lock_guard<std::mutex> lk(mu_);
    auto it = channels_.find(stream_type);
    if (it == channels_.end()) {
        // Auto-initialize channel if payload arrived before start callback
        auto& ch = channels_[stream_type];
        ch.fmt = fmt;
        ch.active = true;
        configure_thresholds(ch, stream_type, fmt);
        open_decoder(ch, fmt);
        it = channels_.find(stream_type);
    }
    ChannelState& ch = it->second;

    if (fmt.codec == AudioCodecKind::Lpcm) {
        size_t total_samples = len / 2;
        size_t frames = total_samples / static_cast<size_t>(std::max(1, fmt.channels));
        if (frames == 0) return;
        std::vector<float> tmp(frames * static_cast<size_t>(fmt.channels));
        // CarPlay wired LPCM is 16-bit signed Big-Endian!
        for (size_t i = 0; i < tmp.size(); ++i) {
            int16_t s = static_cast<int16_t>((static_cast<uint16_t>(data[i * 2]) << 8) | data[i * 2 + 1]);
            tmp[i] = static_cast<float>(s) / 32768.0f;
        }
        push_decoded_locked(ch, tmp, fmt.sample_rate, fmt.channels, lost);
    } else if (fmt.codec == AudioCodecKind::Opus && ch.opus) {
        float pcm[5760 * 2];
        // The decoder fills gaps itself; the packet after one may carry a copy of the last lost one.
        const int frame = static_cast<int>(ch.packet_frames);
        if (frame > 0 && lost * frame <= kOutRate * kMaxFilledMs / 1000) {
            for (int i = lost; i > 0; --i) {
                const int n = i > 1 ? opus_decode_float(ch.opus, nullptr, 0, pcm, frame, 0)
                                    : opus_decode_float(ch.opus, data, static_cast<opus_int32>(len), pcm, frame, 1);
                if (n > 0) push_interleaved_48k_locked(ch, pcm, static_cast<size_t>(n), kOutRate, fmt.channels);
            }
        }
        int decoded = opus_decode_float(ch.opus, data, static_cast<opus_int32>(len),
                                        pcm, 5760, 0);
        if (decoded > 0) {
            ch.packet_frames = static_cast<size_t>(decoded);
            const int samples = decoded * std::max(1, fmt.channels);
            double square = 0;
            for (int i = 0; i < samples; ++i) {
                square += pcm[i] * pcm[i];
                ch.level.peak = std::max(ch.level.peak, std::fabs(pcm[i]));
            }
            square /= samples;
            ++ch.level.packets;
            ch.level.bytes += len;
            if (square > 1e-5) {
                ++ch.level.voiced;
                ch.level.voiced_bytes += len;
                ch.level.voiced_square += square;
            }
            push_interleaved_48k_locked(ch, pcm, static_cast<size_t>(decoded), kOutRate, fmt.channels);
        }
    } else if (fmt.codec == AudioCodecKind::AacLc && ch.aac && ch.aac->ok()) {
        const size_t width = static_cast<size_t>(std::max(1, fmt.channels));
        const size_t gap = static_cast<size_t>(lost) * ch.packet_frames;
        const bool fill = gap > 0 && gap <= static_cast<size_t>(fmt.sample_rate) * kMaxFilledMs / 1000;
        std::vector<float> pcm;
        const auto fade = [&](float from, float to) {
            const size_t frames = pcm.size() / width;
            for (size_t i = 0; i < pcm.size(); ++i) {
                pcm[i] *= from + (to - from) * static_cast<float>(i / width) / static_cast<float>(frames);
            }
        };
        // The packet before the gap once more, in place of each lost one: the decoder overlaps its packets, so
        // the sound goes on without a step. After the first one it fades, as a longer repetition is heard.
        float level = 1.0f;
        for (int i = 0; fill && i < lost; ++i) {
            const float next = i == 0 ? 1.0f : std::max(0.0f, level - 0.5f);
            if (level > 0.0f) ch.aac->decode(ch.last_packet.data(), ch.last_packet.size(), pcm);
            else pcm.assign(ch.packet_frames * width, 0.0f);
            fade(level, next);
            push_decoded_locked(ch, pcm, fmt.sample_rate, fmt.channels, 0);
            level = next;
        }
        ch.aac->decode(data, len, pcm);
        if (level < 1.0f) fade(level, 1.0f);
        push_decoded_locked(ch, pcm, fmt.sample_rate, fmt.channels, 0);
        ch.last_packet.assign(data, data + len);
    } else if (!std::exchange(ch.undecodable_logged, true)) {
        LOGE(kTag, "no decoder for stream type=%d codec=%d: it stays silent", stream_type,
             static_cast<int>(fmt.codec));
    }
}

bool AudioMixer::render_s16le(int16_t* out_s16le, size_t frames) {
    std::lock_guard<std::mutex> lk(mu_);
    bool any_audio = false;
    uint64_t main_underruns_cnt = 0;

    if (now_ms() - outro_since_ms_ > kStopFadeMaxAgeMs) outro_.clear(); // the device was closed meanwhile

    // Per-period priming & adaptive clock-drift step calculation
    std::map<int, double> steps;
    for (auto& kv : channels_) {
        auto& ch = kv.second;
        if (!ch.primed) {
            size_t thresh_samples = ((ch.underruns > 0) ? ch.reprime_frames : ch.prime_frames) * 2;
            if (ch.fifo.size() >= thresh_samples) {
                ch.primed = true;
                ch.primed_periods = 0;
                ch.out_pos = 0.0;
                // With batches the level at this moment says little about the average.
                ch.avg_fill_frames = kv.first == 102 ? static_cast<double>(ch.target_frames)
                                                     : static_cast<double>(ch.fifo.size() / 2);
                ch.fade_in_rem = kFadeFrames;
                ch.fade_out_rem = 0;
            }
        }
        double step = 1.0;
        if (ch.primed) {
            size_t cur_frames = ch.fifo.size() / 2;
            ch.avg_fill_frames = ch.avg_fill_frames * (1.0 - ch.fill_smoothing) +
                                 static_cast<double>(cur_frames) * ch.fill_smoothing;
            ++ch.primed_periods;
            // Engage gentle ±0.25% drift tracking once initial burst settles (~160ms)
            if (ch.primed_periods >= 8 && frames <= 1920) {
                double err_sec = (ch.avg_fill_frames - static_cast<double>(ch.target_frames)) /
                                 static_cast<double>(kOutRate);
                double adj = std::clamp(err_sec * 0.05, -kMaxDriftRatio, kMaxDriftRatio);
                if (std::fabs(adj) < kDriftDeadband) {
                    adj = 0.0;
                } else if (adj > 0.0 && cur_frames <= frames + 480) {
                    // Never accelerate into an underrun
                    adj = 0.0;
                }
                step = 1.0 + adj;
            }
        }
        steps[kv.first] = step;
    }

    const SincTable& sinc = sinc_table();
    auto alt_it = channels_.find(101);
    bool alt_has_data = (alt_it != channels_.end() && alt_it->second.primed && alt_it->second.fifo.size() >= 2);

    for (size_t i = 0; i < frames; ++i) {
        float target_duck = alt_has_data ? kDuckTarget : 1.0f;
        if (main_duck_gain_ < target_duck) {
            main_duck_gain_ = std::min(target_duck, main_duck_gain_ + kDuckStep);
        } else if (main_duck_gain_ > target_duck) {
            main_duck_gain_ = std::max(target_duck, main_duck_gain_ - kDuckStep);
        }

        float sum_l = 0.0f;
        float sum_r = 0.0f;
        for (auto& kv : channels_) {
            auto& ch = kv.second;
            const double step = steps[kv.first];
            float l = 0.0f, r = 0.0f;
            bool got = false;
            if (ch.primed && ch.fifo.size() >= 2) {
                const auto played = [&ch] {
                    std::memmove(ch.past, ch.past + 2, sizeof(ch.past) - 2 * sizeof(float));
                    ch.past[kPast * 2 - 2] = ch.fifo[0];
                    ch.past[kPast * 2 - 1] = ch.fifo[1];
                    ch.fifo.pop_front();
                    ch.fifo.pop_front();
                };
                if (step == 1.0 && ch.out_pos == 0.0) {
                    l = ch.fifo[0];
                    r = ch.fifo[1];
                    played();
                } else {
                    const double at = ch.out_pos * kPhases;
                    const int phase = std::min(static_cast<int>(at), kPhases - 1);
                    const float part = static_cast<float>(at - phase);
                    const float* w0 = sinc.w[phase];
                    const float* w1 = sinc.w[phase + 1];
                    for (int t = 0; t < kTaps; ++t) {
                        const float w = w0[t] + (w1[t] - w0[t]) * part;
                        if (t < kCentre) {
                            l += ch.past[t * 2] * w;
                            r += ch.past[t * 2 + 1] * w;
                        } else { // at the very end the last sample stands in for what is not there yet
                            const size_t i = std::min(static_cast<size_t>(t - kCentre), ch.fifo.size() / 2 - 1) * 2;
                            l += ch.fifo[i] * w;
                            r += ch.fifo[i + 1] * w;
                        }
                    }
                    ch.out_pos += step;
                    int adv = static_cast<int>(std::floor(ch.out_pos));
                    ch.out_pos -= static_cast<double>(adv);
                    while (adv > 0 && ch.fifo.size() >= 2) {
                        played();
                        --adv;
                    }
                    // Snap tiny residual back to exact 0 when returning to 1:1
                    if (step == 1.0 && ch.out_pos < 1e-4) ch.out_pos = 0.0;
                }
                if (ch.fade_in_rem > 0) {
                    float f = static_cast<float>(kFadeFrames - ch.fade_in_rem) / static_cast<float>(kFadeFrames);
                    l *= f;
                    r *= f;
                    --ch.fade_in_rem;
                }
                ch.last_out_l = l;
                ch.last_out_r = r;
                got = true;
            } else if (ch.primed) {
                // Underrun: smoothly ramp down over 2ms instead of hard-dropping to 0 (prevents clicks!)
                ch.primed = false;
                ch.primed_periods = 0;
                ch.out_pos = 0.0;
                ch.fade_out_rem = kFadeFrames;
                ++ch.underruns;
                if (ch.grow_frames > 0 && ch.target_frames < kWifiVoiceMaxTargetFrames) {
                    ch.target_frames += ch.grow_frames;
                    ch.reprime_frames += ch.grow_frames;
                }
            }

            if (!got && ch.fade_out_rem > 0) {
                float f = static_cast<float>(ch.fade_out_rem) / static_cast<float>(kFadeFrames);
                l = ch.last_out_l * f;
                r = ch.last_out_r * f;
                --ch.fade_out_rem;
                got = true;
            }

            if (got) {
                float gain = (kv.first == 101) ? 1.0f : main_duck_gain_;
                sum_l += l * gain;
                sum_r += r * gain;
                any_audio = true;
            }
        }

        if (!outro_.empty()) {
            sum_l += outro_[0];
            sum_r += outro_[1];
            outro_.erase(outro_.begin(), outro_.begin() + 2);
            any_audio = true;
        }

        auto to_s16 = [](float x) -> int16_t {
            if (x > 1.0f) x = 1.0f;
            else if (x < -1.0f) x = -1.0f;
            return static_cast<int16_t>(std::lrint(x * 32767.0f));
        };
        out_s16le[i * 2] = to_s16(sum_l);
        out_s16le[i * 2 + 1] = to_s16(sum_r);
    }

    for (const auto& kv : channels_) {
        if (kv.first != 101) main_underruns_cnt += kv.second.underruns;
    }
    if (main_underruns_cnt > last_logged_underruns_) {
        uint64_t t = now_ms();
        if (t - last_underrun_log_ms_ >= 10000) {
            uint64_t delta = main_underruns_cnt - last_logged_underruns_;
            last_underrun_log_ms_ = t;
            last_logged_underruns_ = main_underruns_cnt;
            LOGW(kTag, "audio jitter buffer underruns=+%llu (total=%llu, soft-faded)",
                 static_cast<unsigned long long>(delta),
                 static_cast<unsigned long long>(main_underruns_cnt));
        }
    }
    return any_audio;
}

} // namespace carplay
