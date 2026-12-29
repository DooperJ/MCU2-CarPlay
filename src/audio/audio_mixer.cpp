#include "audio/audio_mixer.h"
#include "common/log.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <opus/opus.h>
#include <utility>

namespace carplay {

namespace {
constexpr const char* kTag = "mixer";

constexpr double kFramesPerMs = AudioMixer::kOutRate / 1000.0;
constexpr double kDeviceFrames = 80 * kFramesPerMs; // go on into the sound card at once (AudioEngine)
constexpr int kFarBehind = 256;                     // packets: not a late one, the phone counts anew
constexpr uint64_t kMaxLoggedGaps = 200;            // per stream

constexpr float kDuckTarget = 0.25f;                // -12 dB during AltAudio (nav/Siri)
constexpr float kDuckStep = 1.0f / (48000.0f * 0.15f); // 150ms smooth ramp
constexpr size_t kSpeedFrames = 48000 * 5;          // longer than any pause between two batches of packets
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
} // namespace

void AudioMixer::OpusDelete::operator()(OpusDecoder* d) const {
    opus_decoder_destroy(d);
}

AudioMixer::AudioMixer() = default;
AudioMixer::~AudioMixer() = default;

int AudioMixer::delay_ms(const AudioFormat& fmt) {
    if (fmt.stream_type == 102) return 1000; // music over Wi-Fi: up to 842 ms between two packets
    const bool speech = fmt.stream_type == 101 || fmt.audio_type == "telephony" ||
                        fmt.audio_type == "speechrecognition" || fmt.audio_type == "alert";
    return speech ? 150 : 250; // up to 86 ms; music over the cable up to 208 ms
}

AudioMixer::Channel* AudioMixer::open_channel_locked(int stream_type) {
    for (auto& ch : channels_) {
        if (ch.type == stream_type && !ch.ending) return &ch;
    }
    return nullptr;
}

AudioMixer::Channel& AudioMixer::start_locked(int stream_type, const AudioFormat& fmt) {
    if (Channel* old = open_channel_locked(stream_type)) old->ending = true;
    Channel& ch = channels_.emplace_back();
    ch.type = stream_type;
    ch.fmt = fmt;
    ch.fmt.stream_type = stream_type;
    ch.fmt.channels = std::clamp(fmt.channels, 1, 2);
    ch.delay_frames = delay_ms(ch.fmt) * kFramesPerMs;
    bool ok = fmt.sample_rate > 0;
    if (fmt.codec == AudioCodecKind::Opus) {
        int err = 0;
        ch.opus.reset(opus_decoder_create(kOutRate, ch.fmt.channels, &err));
        ch.fmt.sample_rate = kOutRate; // what the decoder is asked for
        ok = ch.opus != nullptr;
    } else if (fmt.codec == AudioCodecKind::AacLc) {
        ch.aac = std::make_unique<AacDecoder>(fmt.sample_rate, ch.fmt.channels);
        ok = ch.aac->ok();
    }
    if (!ok) LOGE(kTag, "no decoder for stream type=%d codec=%d: it stays silent", stream_type, static_cast<int>(fmt.codec));
    return ch;
}

void AudioMixer::stream_started(int stream_type, const AudioFormat& fmt) {
    std::lock_guard<std::mutex> lk(mu_);
    start_locked(stream_type, fmt);
}

void AudioMixer::stream_stopped(int stream_type) {
    std::lock_guard<std::mutex> lk(mu_);
    if (Channel* ch = open_channel_locked(stream_type)) ch->ending = true;
}

void AudioMixer::clear_all() {
    std::lock_guard<std::mutex> lk(mu_);
    for (const auto& ch : channels_) finish_locked(ch);
    channels_.clear();
    main_duck_gain_ = 1.0f;
}

namespace {
// How long a packet is, without decoding it; 0 = not a packet
size_t frames_in(const AudioFormat& fmt, const uint8_t* data, size_t len) {
    if (!data || len == 0) return 0;
    if (fmt.codec == AudioCodecKind::AacLc) return 1024;
    if (fmt.codec == AudioCodecKind::Lpcm) return len / 2 / static_cast<size_t>(fmt.channels);
    return static_cast<size_t>(std::max(0, opus_packet_get_nb_samples(data, static_cast<opus_int32>(len), fmt.sample_rate)));
}
} // namespace

double AudioMixer::frames_of(const Channel& ch, double packets) {
    return packets * static_cast<double>(ch.packet_frames) * kOutRate / ch.fmt.sample_rate;
}

double AudioMixer::queued_frames(const Channel& ch) {
    return frames_of(ch, static_cast<double>(ch.newest + 1 - ch.next)) + static_cast<double>(ch.fifo.size() / 2);
}

void AudioMixer::push_packet(int stream_type, const AudioFormat& fmt, uint16_t seq, const uint8_t* data, size_t len) {
    std::lock_guard<std::mutex> lk(mu_);
    Channel* open = open_channel_locked(stream_type);
    Channel& ch = open ? *open : start_locked(stream_type, fmt);
    const size_t frames = frames_in(ch.fmt, data, len);
    if (frames == 0 || ch.fmt.sample_rate <= 0) return;
    ch.packet_frames = frames;
    const auto delay_packets = static_cast<int64_t>(std::ceil(ch.delay_frames / frames_of(ch, 1)));

    int64_t number = 65536 + seq;
    if (ch.newest < 0) { // the places before the first packet stay empty: that is its delay
        ch.next = number - delay_packets - static_cast<int64_t>(std::lround(kDeviceFrames / frames_of(ch, 1)));
    } else {
        const auto step = static_cast<int16_t>(seq - static_cast<uint16_t>(ch.newest));
        number = ch.newest + step + (step < -kFarBehind ? 65536 : 0);
        if (number < ch.next) {
            ++ch.report.late;
            return;
        }
    }
    ch.packets.try_emplace(number, data, data + len);
    ch.newest = std::max(ch.newest, number);

    // Far too much: after a long time without the phone, or its numbers jumped. Back to the usual delay.
    if (queued_frames(ch) > 2 * ch.delay_frames + frames_of(ch, 1)) {
        ch.next = std::max(ch.next, ch.newest - delay_packets);
        const auto keep = ch.packets.lower_bound(ch.next);
        const auto thrown = static_cast<uint64_t>(std::distance(ch.packets.begin(), keep));
        ch.packets.erase(ch.packets.begin(), keep);
        ch.gap_skipped += thrown;
        ch.report.skipped += thrown;
        ch.highest = 0; // of the time before
        ch.measured = 0;
        LOGW(kTag, "type=%d: more than twice the delay waiting, %llu packets skipped", ch.type,
             static_cast<unsigned long long>(thrown));
    }
}

std::vector<float> AudioMixer::decode(Channel& ch, const std::vector<uint8_t>& packet) {
    std::vector<float> pcm;
    if (ch.fmt.codec == AudioCodecKind::Lpcm) { // 16 bits, big-endian
        pcm.resize(packet.size() / 2);
        for (size_t i = 0; i < pcm.size(); ++i) {
            pcm[i] = static_cast<float>(static_cast<int16_t>(read_u16_be(packet.data() + i * 2))) / 32768.0f;
        }
    } else if (ch.aac && ch.aac->ok()) {
        ch.aac->decode(packet.data(), packet.size(), pcm);
    } else if (ch.opus) {
        const size_t width = static_cast<size_t>(ch.fmt.channels);
        pcm.resize(5760 * width);
        const int n = opus_decode_float(ch.opus.get(), packet.data(), static_cast<opus_int32>(packet.size()), pcm.data(), 5760, 0);
        pcm.resize(n > 0 ? static_cast<size_t>(n) * width : 0);
        double square = 0;
        for (float v : pcm) {
            square += v * v;
            ch.level.peak = std::max(ch.level.peak, std::fabs(v));
        }
        ++ch.level.packets;
        if (!pcm.empty() && (square /= static_cast<double>(pcm.size())) > 1e-5) {
            ++ch.level.voiced;
            ch.level.voiced_bytes += packet.size();
            ch.level.voiced_square += square;
        }
    }
    return pcm;
}

// The turn of the next number, there or not. False: the queue is empty.
bool AudioMixer::take_next(Channel& ch) {
    if (ch.packets.empty()) return false;
    const auto first = ch.packets.begin();
    const bool here = first->first == ch.next;
    std::vector<float> pcm;
    if (here) {
        end_gap(ch);
        pcm = decode(ch, first->second);
        ch.packets.erase(first);
        ch.begun = true;
        ++ch.report.played;
    } else if (ch.begun && ch.opus) { // the packet after it may carry a copy
        const bool copy = first->first == ch.next + 1;
        pcm.resize(ch.packet_frames * static_cast<size_t>(ch.fmt.channels));
        const int n = opus_decode_float(ch.opus.get(), copy ? first->second.data() : nullptr,
                                        copy ? static_cast<opus_int32>(first->second.size()) : 0, pcm.data(),
                                        static_cast<int>(ch.packet_frames), copy ? 1 : 0);
        if (n <= 0) pcm.clear();
        ++ch.gap_concealed;
        ++ch.report.concealed;
    } else if (ch.begun) {
        ++ch.gap_missing;
        ++ch.report.missing;
    }
    if (pcm.empty()) pcm.assign(ch.packet_frames * static_cast<size_t>(ch.fmt.channels), 0.0f); // or damaged
    ++ch.next;
    append_48k(ch, pcm);
    return true;
}

// The sound goes on: write down what was wrong before.
void AudioMixer::end_gap(Channel& ch) {
    const uint64_t missing = std::exchange(ch.gap_missing, 0), concealed = std::exchange(ch.gap_concealed, 0),
                   skipped = std::exchange(ch.gap_skipped, 0);
    const size_t empty = std::exchange(ch.gap_empty, 0);
    if (missing == 0 && concealed == 0 && skipped == 0 && empty == 0) return;
    if (missing > 0 || skipped > 0 || empty > 0) {
        ++ch.report.interruptions;
        ch.report.interrupted_ms += static_cast<double>(empty) / kFramesPerMs + frames_of(ch, static_cast<double>(missing)) / kFramesPerMs;
    }
    if (ch.report.interruptions + ch.report.concealed > kMaxLoggedGaps) return;
    LOGI(kTag, "type=%d interrupted until now: queue empty for %.0f ms, %llu lost packets silent (%.0f ms), "
               "%llu concealed, %llu skipped", ch.type, static_cast<double>(empty) / kFramesPerMs,
         static_cast<unsigned long long>(missing), frames_of(ch, static_cast<double>(missing)) / kFramesPerMs,
         static_cast<unsigned long long>(concealed), static_cast<unsigned long long>(skipped));
}

void AudioMixer::append_48k(Channel& ch, const std::vector<float>& pcm) {
    const size_t width = static_cast<size_t>(ch.fmt.channels), frames = pcm.size() / width;
    if (frames == 0) return;
    const auto left = [&](size_t i) { return pcm[i * width]; };
    const auto right = [&](size_t i) { return pcm[i * width + width - 1]; };
    if (ch.fmt.sample_rate == kOutRate) {
        for (size_t i = 0; i < frames; ++i) {
            ch.fifo.push_back(left(i));
            ch.fifo.push_back(right(i));
        }
        return;
    }
    // Linear interpolation to 48kHz
    const double step = static_cast<double>(ch.fmt.sample_rate) / kOutRate;
    double pos = ch.resamp_pos;
    for (; pos < static_cast<double>(frames); pos += step) {
        const int i0 = static_cast<int>(std::floor(pos));
        const auto frac = static_cast<float>(pos - i0);
        const float l0 = i0 < 0 ? ch.prev_l : left(static_cast<size_t>(i0)), r0 = i0 < 0 ? ch.prev_r : right(static_cast<size_t>(i0));
        const size_t i1 = std::min(static_cast<size_t>(i0 + 1), frames - 1);
        ch.fifo.push_back(l0 + (left(i1) - l0) * frac);
        ch.fifo.push_back(r0 + (right(i1) - r0) * frac);
    }
    ch.prev_l = left(frames - 1);
    ch.prev_r = right(frames - 1);
    ch.resamp_pos = pos - static_cast<double>(frames);
}

// The phone's clock and the car's differ a little, and standing still makes the queue longer: play a little
// faster or slower until the queue is as long as the delay again. Its longest within some seconds counts,
// that is what it holds when no packet is late.
void AudioMixer::follow_clock(Channel& ch, size_t frames) {
    if (!ch.begun || ch.ending) return;
    const double queued = queued_frames(ch);
    ch.highest = std::max(ch.highest, queued);
    ch.lowest = std::min(ch.lowest, queued);
    if ((ch.measured += frames) < kSpeedFrames) return;
    const double seconds = (std::exchange(ch.highest, 0.0) - ch.delay_frames) / kOutRate;
    const double change = std::clamp(seconds * 0.05, -kMaxDriftRatio, kMaxDriftRatio);
    ch.speed = std::fabs(change) < kDriftDeadband ? 1.0 : 1.0 + change;
    ch.measured = 0;
}

bool AudioMixer::render_s16le(int16_t* out_s16le, size_t frames) {
    std::lock_guard<std::mutex> lk(mu_);
    bool any_audio = false, alt_plays = false;
    for (auto& ch : channels_) {
        follow_clock(ch, frames);
        const auto wanted = static_cast<size_t>(std::ceil(static_cast<double>(frames) * ch.speed)) + kTaps;
        while (ch.fifo.size() / 2 < wanted && take_next(ch)) {}
        if (!ch.fifo.empty()) any_audio = true;
        if (ch.type == 101 && !ch.fifo.empty()) alt_plays = true;
    }

    const SincTable& sinc = sinc_table();
    const float duck = alt_plays ? kDuckTarget : 1.0f;
    for (size_t i = 0; i < frames; ++i) {
        main_duck_gain_ = main_duck_gain_ < duck ? std::min(duck, main_duck_gain_ + kDuckStep)
                                                 : std::max(duck, main_duck_gain_ - kDuckStep);
        float sum_l = 0.0f, sum_r = 0.0f;
        for (auto& ch : channels_) {
            if (ch.fifo.empty()) {
                if (ch.begun && !ch.ending) ++ch.gap_empty;
                continue;
            }
            const auto played = [&ch] {
                std::memmove(ch.past, ch.past + 2, sizeof(ch.past) - 2 * sizeof(float));
                ch.past[kPast * 2 - 2] = ch.fifo[0];
                ch.past[kPast * 2 - 1] = ch.fifo[1];
                ch.fifo.pop_front();
                ch.fifo.pop_front();
            };
            float l = 0.0f, r = 0.0f;
            if (ch.speed == 1.0 && ch.out_pos == 0.0) {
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
                        const size_t k = std::min(static_cast<size_t>(t - kCentre), ch.fifo.size() / 2 - 1) * 2;
                        l += ch.fifo[k] * w;
                        r += ch.fifo[k + 1] * w;
                    }
                }
                ch.out_pos += ch.speed;
                while (ch.out_pos >= 1.0 && !ch.fifo.empty()) {
                    played();
                    ch.out_pos -= 1.0;
                }
            }
            const float gain = ch.type == 101 ? 1.0f : main_duck_gain_;
            sum_l += l * gain;
            sum_r += r * gain;
        }
        const auto to_s16 = [](float x) { return static_cast<int16_t>(std::lrint(std::clamp(x, -1.0f, 1.0f) * 32767.0f)); };
        out_s16le[i * 2] = to_s16(sum_l);
        out_s16le[i * 2 + 1] = to_s16(sum_r);
    }

    for (auto it = channels_.begin(); it != channels_.end();) {
        if (it->ending && it->fifo.empty() && it->packets.empty()) {
            finish_locked(*it);
            it = channels_.erase(it);
        } else {
            ++it;
        }
    }
    return any_audio;
}

namespace {
void add(AudioMixer::Report& sum, const AudioMixer::Report& r) {
    sum.played += r.played;
    sum.missing += r.missing;
    sum.concealed += r.concealed;
    sum.late += r.late;
    sum.skipped += r.skipped;
    sum.interruptions += r.interruptions;
    sum.interrupted_ms += r.interrupted_ms;
}
} // namespace

AudioMixer::Report AudioMixer::report() const {
    std::lock_guard<std::mutex> lk(mu_);
    Report sum = ended_;
    for (const auto& ch : channels_) add(sum, ch.report);
    return sum;
}

void AudioMixer::finish_locked(const Channel& ch) {
    add(ended_, ch.report);
    const Report& r = ch.report;
    if (r.played == 0) return;
    LOGI(kTag, "type=%d (%s) played to its end: %llu packets, delay %.0f ms, %llu interruptions (%.0f ms in all); "
               "%llu packets silent, %llu concealed, %llu too late, %llu skipped; at least %.0f ms waiting",
         ch.type, ch.fmt.audio_type.c_str(), static_cast<unsigned long long>(r.played), ch.delay_frames / kFramesPerMs,
         static_cast<unsigned long long>(r.interruptions), r.interrupted_ms, static_cast<unsigned long long>(r.missing),
         static_cast<unsigned long long>(r.concealed), static_cast<unsigned long long>(r.late),
         static_cast<unsigned long long>(r.skipped), ch.lowest < 1e18 ? ch.lowest / kFramesPerMs : 0.0);
    if (ch.level.voiced > 0) {
        const double ms = 1000.0 * static_cast<double>(ch.packet_frames) / kOutRate;
        LOGI(kTag, "%s from the phone: voice %.0f dB, peak %.0f dB, %.0f kbit/s, %llu of %llu packets with sound",
             ch.fmt.audio_type.c_str(), 10 * std::log10(ch.level.voiced_square / static_cast<double>(ch.level.voiced)),
             20 * std::log10(static_cast<double>(ch.level.peak) + 1e-9),
             8.0 * static_cast<double>(ch.level.voiced_bytes) / static_cast<double>(ch.level.voiced) / ms,
             static_cast<unsigned long long>(ch.level.voiced), static_cast<unsigned long long>(ch.level.packets));
    }
}

bool AudioMixer::has_active_streams() const {
    std::lock_guard<std::mutex> lk(mu_);
    return !channels_.empty();
}

bool AudioMixer::has_queued_audio() const {
    return max_buffered_frames() > 0;
}

size_t AudioMixer::max_buffered_frames() const {
    std::lock_guard<std::mutex> lk(mu_);
    double most = 0;
    for (const auto& ch : channels_) most = std::max(most, queued_frames(ch));
    return static_cast<size_t>(most);
}

} // namespace carplay
