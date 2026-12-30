#include "airplay/audio_stream.h"
#include "airplay/hap_crypto.h"
#include "audio/audio_mixer.h"
#include "audio/echo_canceller.h"
#include "audio/sinc.h"
#include "phone_audio.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
}
#include <opus/opus.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <vector>

using namespace carplay;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            std::exit(1);                                                        \
        }                                                                        \
    } while (0)

namespace {
constexpr size_t kPeriod = 960; // 20 ms, as the sound card is fed

AudioFormat lpcm(int type, const char* audio_type, int channels = 1) {
    return {AudioCodecKind::Lpcm, 48000, channels, type, audio_type};
}

Bytes samples(size_t count, int16_t value) {
    Bytes b(count * 2);
    for (size_t i = 0; i < count; ++i) write_u16_be(b.data() + i * 2, static_cast<uint16_t>(value));
    return b;
}

// What AudioEngine does: 80 ms at once, then 20 ms every 20 ms.
struct Speaker {
    AudioMixer& mixer;
    bool on = false;
    std::vector<int16_t> left{}, right{};

    bool play(int periods = 1) {
        bool any = false;
        int16_t out[kPeriod * 2];
        for (; periods > 0; --periods) {
            any = mixer.render_s16le(out, kPeriod);
            for (size_t i = 0; i < kPeriod; ++i) {
                left.push_back(out[i * 2]);
                right.push_back(out[i * 2 + 1]);
            }
        }
        return any;
    }
    void tick() {
        if (on) play();
        else if ((on = mixer.has_queued_audio())) play(4);
    }
};

void test_navigation_lowers_music() {
    AudioMixer mixer;
    Speaker speaker{mixer};
    const Bytes loud = samples(kPeriod, 16384), nothing = samples(kPeriod, 0);
    for (int i = 0; i < 100; ++i) {
        mixer.push_packet(100, lpcm(100, "media"), static_cast<uint16_t>(i), loud.data(), loud.size());
        if (i == 40) mixer.stream_started(101, lpcm(101, "alert"));
        if (i >= 40 && i < 70) mixer.push_packet(101, lpcm(101, "alert"), static_cast<uint16_t>(i), nothing.data(), nothing.size());
        if (i == 70) mixer.stream_stopped(101);
        speaker.tick();
    }
    const auto at = [&](int period) { return speaker.left[static_cast<size_t>(period) * kPeriod]; };
    CHECK(at(40) == 16384 && std::abs(at(65) - 4096) < 20 && at(98) == 16384);
    std::printf("[PASS] test_navigation_lowers_music\n");
}

// Every packet carries its own number as its sound: what is heard shows which packet was played where.
void test_places_in_the_queue() {
    for (const int type : {100, 102}) {
        AudioMixer mixer;
        Speaker speaker{mixer};
        const AudioFormat fmt = lpcm(type, "media");
        CHECK(AudioMixer::delay_ms(fmt) == (type == 102 ? 1000 : 250));
        const auto push = [&](int i) {
            const Bytes b = samples(kPeriod, static_cast<int16_t>(100 + i));
            mixer.push_packet(type, fmt, static_cast<uint16_t>(65500 + i), b.data(), b.size()); // over the end of the numbers
        };
        for (int i = 0; i < 100; ++i) {
            if (i == 50) push(52);                 // overtakes two
            else if (i == 52) push(50);
            else if (i == 60 || i == 61) {}        // lost, come back
            else if (i == 70) {}                   // lost for good
            else push(i);
            if (i == 64) push(61), push(60);
            if (i == 65) push(60);                 // twice
            speaker.tick();
        }
        mixer.stream_stopped(type);
        while (speaker.play()) {}
        // The delay, and the 80 ms that went into the sound card at once, before the first packet
        const auto first = static_cast<size_t>(std::find(speaker.left.begin(), speaker.left.end(), 100) - speaker.left.begin());
        CHECK(first == (type == 102 ? 54 : 17) * kPeriod);
        for (size_t i = 0; i < 100 * kPeriod; ++i) {
            const int number = static_cast<int>(i / kPeriod);
            CHECK(speaker.left[first + i] == (number == 70 ? 0 : 100 + number));
        }
        const auto r = mixer.report();
        CHECK(r.played == 99 && r.missing == 1 && r.interruptions == 1 && std::abs(r.interrupted_ms - 20) < 0.01);
        CHECK(!mixer.has_active_streams() && !mixer.has_queued_audio());
    }
    std::printf("[PASS] test_places_in_the_queue\n");
}

// Nothing comes for longer than the delay: the sound stands still, nothing is left out, and it goes on at once.
void test_empty_queue() {
    AudioMixer mixer;
    Speaker speaker{mixer};
    const AudioFormat fmt = lpcm(100, "telephony");
    int sent = 0;
    const auto push = [&] {
        const Bytes b = samples(kPeriod, static_cast<int16_t>(100 + sent));
        mixer.push_packet(100, fmt, static_cast<uint16_t>(sent++), b.data(), b.size());
    };
    for (int i = 0; i < 120; ++i) {
        if (i < 50 || i > 60) push();            // away for 11 packets, which come all at once
        if (i == 60) while (sent <= 60) push();
        speaker.tick();
    }
    const auto r = mixer.report();
    CHECK(r.interruptions == 1 && r.missing == 0 && r.skipped == 0 && r.late == 0);
    CHECK(r.interrupted_ms > 10 && r.interrupted_ms < 30);
    int last = 0;
    for (const int16_t v : speaker.left) { // every number, in order
        if (v < 100) continue;
        CHECK(v == 100 + last || v == 100 + last + 1);
        last = v - 100;
    }
    CHECK(last > 100);
    // The queue is longer now. Within a minute it is back to the delay.
    CHECK(mixer.max_buffered_frames() > 170 * 48);
    for (int i = 0; i < 3000; ++i) push(), speaker.tick();
    CHECK(mixer.max_buffered_frames() < 160 * 48 && mixer.max_buffered_frames() > 110 * 48);
    CHECK(mixer.report().interruptions == 1);
    std::printf("[PASS] test_empty_queue (stood still for %.0f ms)\n", r.interrupted_ms);
}

// Pause and next song: what has arrived is played, then the new stream after its own delay.
void test_stream_ends() {
    AudioMixer mixer;
    Speaker speaker{mixer};
    const AudioFormat fmt = lpcm(102, "media");
    const Bytes one = samples(kPeriod, 1000), two = samples(kPeriod, 2000);
    mixer.stream_started(102, fmt);
    for (int i = 0; i < 100; ++i) mixer.push_packet(102, fmt, static_cast<uint16_t>(i), one.data(), one.size()), speaker.tick();
    mixer.stream_stopped(102);
    CHECK(mixer.has_active_streams() && mixer.has_queued_audio()); // or nobody would fetch the end
    for (int i = 0; i < 15; ++i) speaker.tick();
    mixer.stream_started(102, fmt);
    for (int i = 0; i < 100; ++i) mixer.push_packet(102, fmt, static_cast<uint16_t>(7 + i), two.data(), two.size()), speaker.tick();
    mixer.stream_stopped(102);
    while (speaker.play()) {}
    CHECK(!mixer.has_active_streams());
    CHECK(std::count(speaker.left.begin(), speaker.left.end(), 1000) == 100 * 960);
    CHECK(std::count(speaker.left.begin(), speaker.left.end(), 2000) == 100 * 960);
    CHECK(std::is_sorted(speaker.left.begin(), std::find(speaker.left.begin(), speaker.left.end(), 1000)));
    CHECK(mixer.report().interruptions == 0);
    // Shorter than the delay: played all the same.
    mixer.push_packet(100, lpcm(100, "alert"), 0, one.data(), one.size());
    mixer.stream_stopped(100);
    speaker.left.clear();
    while (speaker.play()) {}
    CHECK(std::count(speaker.left.begin(), speaker.left.end(), 1000) == 960);
    std::printf("[PASS] test_stream_ends\n");
}

// The phone counts anew, was away for long, or sends far too much: back to the delay, never silent for good.
void test_numbers_jump() {
    for (const int jump : {-20000, -300, 300, 20000}) {
        AudioMixer mixer;
        Speaker speaker{mixer};
        const AudioFormat fmt = lpcm(100, "media");
        const Bytes b = samples(kPeriod, 1000);
        for (int i = 0; i < 200; ++i) {
            mixer.push_packet(100, fmt, static_cast<uint16_t>(30000 + i + (i >= 100 ? jump : 0)), b.data(), b.size());
            speaker.tick();
        }
        for (size_t i = 125 * kPeriod; i < speaker.left.size(); ++i) CHECK(speaker.left[i] == 1000);
        CHECK(mixer.report().interruptions == 1 && mixer.max_buffered_frames() <= 290 * 48);
    }
    AudioMixer mixer;
    const AudioFormat fmt = lpcm(100, "telephony");
    const Bytes b = samples(kPeriod, 1000);
    for (int i = 0; i < 100; ++i) mixer.push_packet(100, fmt, static_cast<uint16_t>(i), b.data(), b.size());
    CHECK(mixer.report().skipped > 0 && mixer.max_buffered_frames() <= 340 * 48);
    std::printf("[PASS] test_numbers_jump\n");
}

// Raw AAC-LC access units as the iPhone sends them over Wi-Fi: a tone on the left, silence on the right.
std::vector<Bytes> aac_tone(int rate, double hz, int units) {
    const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_AAC);
    CHECK(codec != nullptr);
    AVCodecContext* c = avcodec_alloc_context3(codec);
    c->sample_rate = rate;
    c->sample_fmt = AV_SAMPLE_FMT_FLTP;
    c->bit_rate = 192000;
    c->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    av_channel_layout_default(&c->ch_layout, 2);
    CHECK(avcodec_open2(c, codec, nullptr) == 0);
    // What the decoder has to assume without being told: plain LC, this rate, stereo.
    CHECK(c->extradata_size >= 2 && c->extradata[0] == (rate == 44100 ? 0x12 : 0x11) &&
          c->extradata[1] == (rate == 44100 ? 0x10 : 0x90));
    AVFrame* f = av_frame_alloc();
    AVPacket* p = av_packet_alloc();
    std::vector<Bytes> out;
    for (int64_t n = 0; static_cast<int>(out.size()) < units; n += 1024) {
        f->nb_samples = 1024;
        f->format = c->sample_fmt;
        f->sample_rate = rate;
        f->pts = n;
        av_channel_layout_copy(&f->ch_layout, &c->ch_layout);
        CHECK(av_frame_get_buffer(f, 0) == 0);
        for (int i = 0; i < 1024; ++i) {
            reinterpret_cast<float*>(f->data[0])[i] = 0.5f * static_cast<float>(std::sin(2 * M_PI * hz * static_cast<double>(n + i) / rate));
            reinterpret_cast<float*>(f->data[1])[i] = 0;
        }
        CHECK(avcodec_send_frame(c, f) == 0);
        av_frame_unref(f);
        while (avcodec_receive_packet(c, p) == 0) {
            out.emplace_back(p->data, p->data + p->size);
            av_packet_unref(p);
        }
    }
    av_packet_free(&p);
    av_frame_free(&f);
    avcodec_free_context(&c);
    return out;
}

// The speed follows the phone's clock all the time; that must not be heard. A 7 kHz tone, as in an "s".
void test_clean_highs() {
    AudioMixer mixer;
    AudioFormat fmt{AudioCodecKind::Lpcm, 48000, 1, 100, "telephony"};
    mixer.stream_started(100, fmt);
    uint16_t seq = 0;
    const double w = 2 * 3.14159265358979 * 7000 / 48000;
    double phase = 0;
    const auto push = [&](size_t frames) {
        Bytes b(frames * 2);
        for (size_t i = 0; i < frames; ++i, phase += w) {
            const auto v = static_cast<int16_t>(std::lrint(10000 * std::sin(phase)));
            b[i * 2] = static_cast<uint8_t>((v >> 8) & 0xff);
            b[i * 2 + 1] = static_cast<uint8_t>(v & 0xff);
        }
        mixer.push_packet(100, fmt, seq++, b.data(), b.size());
    };
    for (int i = 0; i < 6; ++i) push(960); // more than wanted: it speeds up
    std::vector<int16_t> out(960 * 2);
    double worst = 1e9;
    for (int step = 0; step < 400; ++step) {
        push(960);
        CHECK(mixer.render_s16le(out.data(), 960));
        if (step < 270) continue;
        double total = 0, rest = 1e18;
        for (int i = 0; i < 960; ++i) total += double(out[i * 2]) * out[i * 2];
        for (int k = -40; k <= 40; ++k) { // the tone at the speed that fits best
            const double v = w * (1 + k * 1e-4);
            double c = 0, s = 0, cc = 0, ss = 0, cs = 0;
            for (int i = 0; i < 960; ++i) {
                const double a = std::cos(v * i), b = std::sin(v * i);
                c += out[i * 2] * a; s += out[i * 2] * b; cc += a * a; ss += b * b; cs += a * b;
            }
            const double det = cc * ss - cs * cs;
            rest = std::min(rest, total - (c * c * ss - 2 * c * s * cs + s * s * cc) / det);
        }
        worst = std::min(worst, 10 * std::log10(total / std::max(rest, 1e-3)));
    }
    CHECK(worst > 60); // straight lines between the samples: below 30
    std::printf("[PASS] test_clean_highs (%.0f dB)\n", worst);
}

// How far the best fitting tone of this frequency is above everything else, in dB
template <class T>
double tone_above_rest(const std::vector<T>& x, size_t from, double hz, double rate, double* level = nullptr) {
    double c = 0, s = 0, cc = 0, ss = 0, cs = 0, rest = 0;
    const double w = 2 * M_PI * hz / rate;
    for (size_t i = from; i < x.size(); ++i) {
        const double a = std::cos(w * static_cast<double>(i)), b = std::sin(w * static_cast<double>(i)), v = static_cast<double>(x[i]);
        c += v * a; s += v * b; cc += a * a; ss += b * b; cs += a * b;
    }
    const double det = cc * ss - cs * cs, ka = (c * ss - s * cs) / det, kb = (s * cc - c * cs) / det;
    for (size_t i = from; i < x.size(); ++i) {
        const double v = static_cast<double>(x[i]) - ka * std::cos(w * static_cast<double>(i)) - kb * std::sin(w * static_cast<double>(i));
        rest += v * v;
    }
    if (level) *level = std::sqrt(ka * ka + kb * kb);
    return 10 * std::log10((ka * ka + kb * kb) / 2 * static_cast<double>(x.size() - from) / (rest + 1e-9));
}

// Speech at its own rate, in the phone's packets of 240 bytes: no hiss above it, no seam between the packets.
void test_low_rates() {
    for (const auto& [rate, channels] : {std::pair{8000, 2}, {16000, 1}, {24000, 2}, {32000, 1}, {44100, 2}}) {
        for (const double part : {0.06, 0.25, 0.4}) {
            const double hz = part * rate;
            AudioMixer mixer;
            Speaker speaker{mixer};
            const AudioFormat fmt{AudioCodecKind::Lpcm, rate, channels, 101, "default"};
            const int frames = 120 / channels;
            int n = 0;
            for (int period = 1; period <= 60; ++period) {
                while (n < period * rate / 50) {
                    Bytes b;
                    for (int i = 0; i < frames; ++i, ++n) {
                        const auto v = static_cast<uint16_t>(static_cast<int16_t>(std::lrint(10000 * std::sin(2 * M_PI * hz * n / rate))));
                        for (int c = 0; c < channels; ++c) b.push_back(static_cast<uint8_t>(v >> 8)), b.push_back(static_cast<uint8_t>(v));
                    }
                    mixer.push_packet(101, fmt, static_cast<uint16_t>(n / frames), b.data(), b.size());
                }
                speaker.tick();
            }
            double level = 0;
            const double above = tone_above_rest(speaker.left, 20 * kPeriod, hz, 48000, &level);
            CHECK(above > 70 && std::fabs(level - 10000) < 20); // straight lines: 8 to 50
            CHECK(mixer.report().interruptions == 0);
        }
    }
    std::printf("[PASS] test_low_rates\n");
}

// The best there is at the car's 16 bits, up to the highest tones, and the samples as they came without trimming.
void test_transparent() {
    const SincTable table(kSincTaps, 1024, 1.0, 11);
    for (const double hz : {1000.0, 10000.0, 18000.0, 20000.0}) {
        std::vector<float> in, out;
        for (int i = 0; i < 30000; ++i) in.insert(in.end(), 2, static_cast<float>(0.7 * std::sin(2 * M_PI * hz * i / 48000)));
        double at = table.before();
        for (; at < 29900; at += 1.0001) {
            float l = 0, r = 0;
            table.stereo(&in[static_cast<size_t>(at) * 2], at - std::floor(at), l, r);
            CHECK(l == r);
            out.push_back(l);
        }
        CHECK(tone_above_rest(out, 0, hz * 1.0001, 48000) > 108); // 16 bits: 98
    }

    // Random samples, with a time in between when the queue was too long and the speed was trimmed
    AudioMixer mixer;
    Speaker speaker{mixer};
    const AudioFormat fmt = lpcm(100, "media", 2);
    std::mt19937 rng(7);
    std::vector<int16_t> sent;
    uint16_t seq = 0;
    const auto push = [&] {
        Bytes b;
        for (size_t i = 0; i < kPeriod; ++i) {
            const auto v = static_cast<uint16_t>(rng());
            sent.push_back(static_cast<int16_t>(v));
            for (int c = 0; c < 2; ++c) b.push_back(static_cast<uint8_t>(v >> 8)), b.push_back(static_cast<uint8_t>(v));
        }
        mixer.push_packet(100, fmt, seq++, b.data(), b.size());
    };
    for (int i = 0; i < 4000; ++i) {
        push();
        if (i == 300) push(), push(); // 40 ms too much
        speaker.tick();
    }
    const auto same = [&](size_t period) { // is it in there as it was sent?
        const auto from = speaker.left.begin() + static_cast<std::ptrdiff_t>(period * kPeriod);
        return std::search(sent.begin(), sent.end(), from, from + kPeriod) != sent.end();
    };
    CHECK(same(100) && !same(600) && same(speaker.left.size() / kPeriod - 1));
    CHECK(mixer.report().interruptions == 0);
    std::printf("[PASS] test_transparent\n");
}

void test_microphone() {
    for (const int rate : {8000, 16000, 24000, 32000, 48000}) {
        const int ms = MicUplinkConfig::pcm_frame_ms(rate, 0);
        CHECK(ms == (rate == 48000 ? 10 : 20) && 40 + 8 + 12 + 24 + rate * ms / 1000 * 2 <= 1500);
        const size_t block = static_cast<size_t>(48 * ms);
        const auto record = [&](double hz) {
            Downsampler down(rate);
            std::vector<int16_t> in(block), out;
            for (int n = 0, k = 0; k < 100; ++k) {
                for (int16_t& v : in) v = static_cast<int16_t>(std::lrint(10000 * std::sin(2 * M_PI * hz * n++ / 48000)));
                const auto part = down.push(in.data(), in.size());
                CHECK(part.size() == static_cast<size_t>(rate * ms / 1000));
                out.insert(out.end(), part.begin(), part.end());
            }
            return out;
        };
        double level = 0;
        const auto voice = record(rate * 0.3);
        CHECK(tone_above_rest(voice, voice.size() / 4, rate * 0.3, rate, &level) > 70 && std::fabs(level - 10000) < 20);
        if (rate == 48000) continue;
        const auto above = record(rate * 0.6); // would come back as 0.4 of the rate
        for (size_t i = above.size() / 4; i < above.size(); ++i) CHECK(std::abs(above[i]) <= 4);
    }
    CHECK(MicUplinkConfig::pcm_frame_ms(16000, 40) == 40 && MicUplinkConfig::pcm_frame_ms(48000, 20) == 10);
    // The clock the phone counts in; the decoder gives 48 kHz all the same
    for (const auto& [bits, rate] : {std::pair{0x10000000, 16000}, {0x20000000, 24000}, {0x40000000, 48000}}) {
        const auto f = AudioFormat::from_bits(static_cast<uint64_t>(bits), 100, "telephony");
        CHECK(f.clock_rate() == rate && f.sample_rate == 48000 && f.codec == AudioCodecKind::Opus);
    }
    CHECK(AudioFormat::from_bits(0x8, 101, "default").clock_rate() == 8000 && AudioFormat::from_bits(0x800000, 102, "media").clock_rate() == 48000);
    std::printf("[PASS] test_microphone\n");
}

// Music over Wi-Fi: in batches, one AAC packet lost for good.
void test_aac() {
    for (const int rate : {48000, 44100}) {
        AudioMixer mixer;
        Speaker speaker{mixer};
        const AudioFormat fmt = AudioFormat::from_bits(rate == 48000 ? 0x800000 : 0x400000, 102, "media");
        CHECK(fmt.codec == AudioCodecKind::AacLc && fmt.sample_rate == rate);
        const auto units = aac_tone(rate, 1000.0, 600);
        size_t sent = 0;
        for (int period = 0; period < 600; ++period) {
            const auto due = std::min(units.size(), static_cast<size_t>((period + 1) * rate / 50.0 / 1024.0));
            if (period % 21 == 20) for (; sent < due; ++sent) {
                if (sent != 200) mixer.push_packet(102, fmt, static_cast<uint16_t>(sent), units[sent].data(), units[sent].size());
            }
            speaker.tick();
        }
        const auto r = mixer.report();
        CHECK(r.interruptions == 1 && r.missing == 1);
        // One second from the middle: pitch, level, and the right channel stays quiet.
        int crossings = 0;
        double sum = 0, sum_r = 0;
        for (size_t i = 48000 * 8; i < 48000 * 9; ++i) {
            crossings += speaker.left[i - 1] < 0 && speaker.left[i] >= 0;
            sum += static_cast<double>(speaker.left[i]) * speaker.left[i];
            sum_r += static_cast<double>(speaker.right[i]) * speaker.right[i];
        }
        const double rms = std::sqrt(sum / 48000) / 32768.0;
        CHECK(crossings >= 990 && crossings <= 1010);
        CHECK(rms > 0.33 && rms < 0.38); // 0.5 / sqrt(2)
        CHECK(std::sqrt(sum_r / 48000) / 32768.0 < 0.01);
        // Damaged packets stay silent, the stream goes on.
        const Bytes junk(100, 0xff);
        mixer.push_packet(102, fmt, static_cast<uint16_t>(sent), junk.data(), junk.size());
        mixer.push_packet(102, fmt, static_cast<uint16_t>(sent + 1), units[0].data(), units[0].size());
        mixer.stream_stopped(102);
        while (speaker.play()) {}
        std::printf("[PASS] test_aac (%d Hz: tone %d Hz, rms %.3f)\n", rate, crossings, rms);
    }
}

// Calls: the decoder conceals lost packets, the sound neither stops nor moves.
void test_opus_conceals() {
    int err = 0;
    OpusEncoder* enc = opus_encoder_create(48000, 1, OPUS_APPLICATION_VOIP, &err);
    CHECK(enc && err == OPUS_OK);
    AudioMixer mixer;
    Speaker speaker{mixer};
    const AudioFormat voice{AudioCodecKind::Opus, 48000, 1, 100, "telephony"};
    std::vector<float> pcm(960);
    uint8_t packet[1500];
    for (int n = 0; n < 500; ++n) {
        for (int i = 0; i < 960; ++i) pcm[static_cast<size_t>(i)] = 0.4f * static_cast<float>(std::sin(2 * M_PI * 300 * (n * 960 + i) / 48000.0));
        const int len = opus_encode_float(enc, pcm.data(), 960, packet, sizeof(packet));
        CHECK(len > 0);
        if (n < 50 || n % 25 != 0) mixer.push_packet(100, voice, static_cast<uint16_t>(n), packet, static_cast<size_t>(len));
        speaker.tick();
    }
    opus_encoder_destroy(enc);
    const auto r = mixer.report();
    CHECK(r.concealed == 18 && r.missing == 0 && r.interruptions == 0);
    double quietest = 1;
    for (size_t i = 48000; i + 480 < speaker.left.size(); i += 480) {
        double sum = 0;
        for (size_t k = i; k < i + 480; ++k) sum += static_cast<double>(speaker.left[k]) * speaker.left[k];
        quietest = std::min(quietest, std::sqrt(sum / 480) / 32768.0);
    }
    CHECK(quietest > 0.15);
    std::printf("[PASS] test_opus_conceals (quietest 10 ms: %.3f)\n", quietest);
}

// The network between the phone and AudioStream: the first socket is for the sound, the second for control.
struct Net : INetStack {
    struct Udp : IUdpSocket {
        Udp(RecvCb cb, Net& n, bool d) : recv(std::move(cb)), net(n), is_data(d) {}
        bool send_to_now(const Ip6Endpoint& to, const uint8_t* p, size_t n) override {
            net.sent.push_back({Bytes(p, p + n), is_data, to.port});
            return true;
        }
        uint16_t local_port() const override { return 50100; }
        void close_now() override {}
        RecvCb recv;
        Net& net;
        bool is_data;
    };
    struct Sent { Bytes data; bool from_data; uint16_t port; };
    std::vector<std::shared_ptr<Udp>> socks;
    std::vector<Sent> sent;
    void post(std::function<void()> fn) override { fn(); }
    std::shared_ptr<ITcpServer> listen_tcp(uint16_t, ITcpServer::AcceptCb) override { return nullptr; }
    std::string local_address() const override { return {}; }
    std::shared_ptr<IUdpSocket> bind_udp(uint16_t, IUdpSocket::RecvCb cb) override {
        socks.push_back(std::make_shared<Udp>(std::move(cb), *this, socks.empty()));
        return socks.back();
    }
    void arrive(size_t sock, const Bytes& b) { socks[sock]->recv(Ip6Endpoint{}, b.data(), b.size()); }
};

const Bytes kKey(32, 7);

Bytes rtp(uint16_t seq, const Bytes& payload) {
    Bytes packet(12, 0);
    packet[0] = 0x80;
    packet[1] = 96;
    write_u16_be(packet.data() + 2, seq);
    const Bytes nonce = hap_nonce_u64(seq);
    append_bytes(packet, chacha_seal(kKey, nonce, payload.data(), payload.size(), packet.data() + 4, 8));
    append_bytes(packet, nonce.data() + 4, 8);
    return packet;
}

Bytes answer(const Bytes& packet) {
    Bytes a{0x80, 0xd6, 0, 1};
    append_bytes(a, packet);
    return a;
}

void test_stream_asks_again() {
    Net net;
    AudioStream stream(net, kKey, lpcm(102, "media", 2));
    std::vector<int> got;
    Ip6Endpoint phone;
    phone.port = 61234;
    stream.open(nullptr, [&](const uint8_t* p, size_t n, uint16_t seq) {
        CHECK(n == 1 && p[0] == static_cast<uint8_t>(seq));
        got.push_back(seq);
    }, phone);
    const auto packet = [](uint16_t seq) { return rtp(seq, Bytes{static_cast<uint8_t>(seq)}); };
    net.arrive(0, packet(65534));
    net.arrive(0, packet(2)); // 65535, 0 and 1 lost
    CHECK(net.sent.size() == 1 && net.sent[0].port == 61234 && !net.sent[0].from_data);
    CHECK((net.sent[0].data == Bytes{0x80, 0xd5, 0, 1, 0xff, 0xff, 0, 3}));
    net.arrive(1, answer(packet(0)));
    net.arrive(0, answer(packet(1))); // on the audio port
    Bytes damaged = packet(3);
    damaged[13] ^= 1;
    net.arrive(0, damaged);           // as good as lost
    net.arrive(0, packet(4));
    CHECK(net.sent.size() == 2 && (net.sent[1].data == Bytes{0x80, 0xd5, 0, 1, 0, 3, 0, 1}));
    net.arrive(1, Bytes{0x80, 0xd6, 0, 1, 0, 0, 0, 0}); // the phone has it no more
    net.arrive(1, Bytes{0x80, 0xd4, 0, 1, 0, 0, 0, 0});
    net.arrive(1, Bytes{});
    CHECK((got == std::vector<int>{65534, 2, 0, 1, 4}));
    stream.poll_timers(now_ms() + 200); // 65535 and 3 again
    CHECK(net.sent.size() == 4);
    stream.close();

    Net calls; // the phone names no port there
    AudioStream call(calls, kKey, lpcm(100, "telephony"));
    call.open(nullptr, [](const uint8_t*, size_t, uint16_t) {});
    calls.arrive(0, packet(1));
    calls.arrive(0, packet(5));
    call.poll_timers(now_ms() + 200);
    CHECK(calls.sent.empty());
    std::printf("[PASS] test_stream_asks_again\n");
}

void test_resend_requests() {
    std::vector<std::pair<int, int>> asked;
    ResendRequests r([&](const uint8_t* p, size_t) {
        asked.push_back({read_u16_be(p + 4), read_u16_be(p + 6)});
        return true;
    });
    r.missing(10, 5, 1000);
    r.arrived(12, 1040);
    r.arrived(12, 1050); // twice
    r.arrived(500, 1050);
    r.tick(1100);
    CHECK((asked == std::vector<std::pair<int, int>>{{10, 5}}));
    r.tick(1150); // neighbours together
    CHECK((asked == std::vector<std::pair<int, int>>{{10, 5}, {10, 2}, {13, 2}}));
    for (uint64_t t = 1155; t < 3000; t += 5) r.tick(t);
    const auto& s = r.stats();
    CHECK(s.lost == 5 && s.came_back == 1 && s.slowest_ms == 40 && s.gave_up == 4 && s.requests == 1 + 4 * 2);
    r.missing(1000, 300, 3000); // the phone was away for long
    CHECK(s.not_asked == 300 && s.requests == 9);
    std::printf("[PASS] test_resend_requests\n");
}

// The whole way, with the packets arriving as in the car: received, asked for again, played. No interruption.
AudioMixer::Report drive(const PhoneAudio& phone, const AudioFormat& fmt, bool answers, uint32_t seed, double* most = nullptr) {
    Net net;
    AudioMixer mixer;
    AudioStream stream(net, kKey, fmt);
    Ip6Endpoint port;
    port.port = answers ? 61234 : 0;
    stream.open([&](uint32_t) { mixer.stream_started(fmt.stream_type, fmt); },
                [&](const uint8_t* p, size_t n, uint16_t seq) { mixer.push_packet(fmt.stream_type, fmt, seq, p, n); }, port);
    const Bytes sound = samples(static_cast<size_t>(phone.packet_ms * 48 + 0.5), 1000);
    std::mt19937 rng(seed);
    std::uniform_real_distribution<> takes(3, 134);
    std::multimap<double, std::pair<bool, size_t>> events; // when: an answer?, which packet
    for (size_t i = 0; i < phone.packets.size(); ++i) {
        if (phone.packets[i].arrives >= 0) events.emplace(phone.packets[i].arrives, std::make_pair(false, i));
    }
    constexpr size_t kFirst = 65000;
    size_t newest = 0;
    Speaker speaker{mixer};
    double longest = 0;
    for (double t = 0; t < phone.packets.back().sent; t += 20) {
        while (!events.empty() && events.begin()->first <= t) {
            const auto [when, what] = *events.begin();
            events.erase(events.begin());
            const Bytes packet = rtp(static_cast<uint16_t>(kFirst + what.second), sound);
            newest = std::max(newest, what.second);
            net.arrive(what.first ? 1 : 0, what.first ? answer(packet) : packet);
            for (const auto& s : net.sent) {
                const uint16_t first = read_u16_be(s.data.data() + 4), count = read_u16_be(s.data.data() + 6);
                const size_t from = newest - static_cast<uint16_t>(kFirst + newest - first);
                for (size_t k = 0; k < count; ++k) events.emplace(when + takes(rng), std::make_pair(true, from + k));
            }
            net.sent.clear();
        }
        speaker.tick();
        if (t > 60000) longest = std::max(longest, static_cast<double>(mixer.max_buffered_frames()) / 48.0);
        speaker.left.clear();
        speaker.right.clear();
    }
    if (most) *most = longest;
    return mixer.report();
}

void test_as_in_the_car() {
    double waits = 0;
    int lost = 0;
    for (uint32_t seed = 1; seed <= 6; ++seed) {
        const auto music = PhoneAudio::wifi_music(300, 1024 / 48.0, 1.0001, seed);
        const auto r = drive(music, lpcm(102, "media"), true, seed);
        CHECK(music.lost > 30 && music.longest_wait > 700);
        CHECK(r.interruptions == 0 && r.missing == 0 && r.late == 0 && r.skipped == 0);
        waits = std::max(waits, music.longest_wait);
        lost += music.lost;
        const auto cable = drive(PhoneAudio::even(120, 352 / 48.0, 0.9999, 208, seed), lpcm(100, "media"), false, seed);
        CHECK(cable.interruptions == 0 && cable.skipped == 0);
        const auto call = drive(PhoneAudio::even(120, 20, 1.0001, 86, seed), lpcm(100, "telephony"), false, seed);
        CHECK(call.interruptions == 0 && call.skipped == 0);
    }
    // The test must be able to fail: without asking again every loss is heard.
    const auto silent = drive(PhoneAudio::wifi_music(300, 1024 / 48.0, 1.0001, 1), lpcm(102, "media"), false, 1);
    CHECK(silent.interruptions > 10 && silent.missing > 30);
    std::printf("[PASS] test_as_in_the_car (%d packets lost, waits up to %.0f ms: no interruption)\n", lost, waits);
}

// Clocks that differ by 0.02 %, half an hour long: 0.36 s too much or too little in the end if nobody cared.
void test_clocks_differ() {
    for (const double clock : {0.9998, 1.0002}) {
        double most = 0;
        const auto r = drive(PhoneAudio::even(1800, 20, clock, 60, 5), lpcm(100, "telephony"), false, 5, &most);
        CHECK(r.interruptions == 0 && r.skipped == 0 && most < 200);
    }
    std::printf("[PASS] test_clocks_differ\n");
}

// Something like speech: syllables of a voice with changing pitch and colour, and pauses.
std::vector<float> talk(double seconds, double pitch, float level, uint32_t seed) {
    std::mt19937 rng(seed);
    const auto uniform = [&](double lo, double hi) { return std::uniform_real_distribution<>(lo, hi)(rng); };
    std::vector<float> out(static_cast<size_t>(seconds * 48000));
    double phase = 0;
    for (size_t at = 0; at < out.size();) {
        const auto length = static_cast<size_t>(uniform(0.12, 0.3) * 48000);
        const double from = pitch * uniform(0.85, 1.2), to = pitch * uniform(0.85, 1.2);
        const double f1 = uniform(300, 800), f2 = uniform(1000, 2400), hiss = uniform(0, 1) < 0.3 ? 0.3 : 0.02;
        for (size_t i = 0; i < length && at + i < out.size(); ++i) {
            const double t = static_cast<double>(i) / static_cast<double>(length), f = from + (to - from) * t;
            phase += 2 * M_PI * f / 48000;
            double v = 0;
            for (int h = 1; h * f < 4000; ++h) {
                const double a = h * f - f1, b = h * f - f2;
                v += std::sin(h * phase) * (std::exp(-a * a / 45000) + 0.5 * std::exp(-b * b / 90000) + 0.03);
            }
            out[at + i] = level * static_cast<float>(std::sin(M_PI * t) * (v / 2 + hiss * uniform(-1, 1)));
        }
        at += length + static_cast<size_t>((uniform(0, 1) < 0.2 ? uniform(0.3, 0.7) : uniform(0.02, 0.08)) * 48000);
    }
    return out;
}

// A call as in the car: the microphone hears the speakers as loud as they are sent, 231 ms later, with the
// cabin's reflections and a little distortion. First only the other side talks, then both, then only the user.
// As in a call with a machine: it talks for 8 s, the driver answers with one short, quiet sentence, and again.
void test_short_answers() {
    constexpr int kSecond = 48000, kTurn = 10 * kSecond, kMine = kTurn * 3 / 4, kDelay = 171 * 48;
    const auto rms = [](const std::vector<float>& v, int from, int to) {
        double sum = 1e-12;
        for (int i = from; i < to; ++i) sum += static_cast<double>(v[static_cast<size_t>(i)]) * v[static_cast<size_t>(i)];
        return std::sqrt(sum / (to - from));
    };
    for (const double level : {-37.0, -45.0, -52.0}) {
        auto far = talk(40, 120, 0.5f, 3), near = talk(40, 200, 0.5f, 9);
        const auto far_gain = static_cast<float>(std::pow(10, -18 / 20.0) / rms(far, 0, kTurn));
        const auto near_gain = static_cast<float>(std::pow(10, level / 20) / rms(near, 0, 4 * kTurn));
        for (int i = 0; i < 4 * kTurn; ++i) {
            const bool mine = i % kTurn >= kMine;
            far[static_cast<size_t>(i)] *= mine ? 0 : far_gain;
            near[static_cast<size_t>(i)] *= mine ? near_gain : 0;
        }
        std::mt19937 rng(1);
        std::normal_distribution<float> normal(0, 0.0004f);
        EchoCanceller mic;
        std::vector<float> out(far.size());
        int peak = 0;
        for (int at = 0; at + static_cast<int>(kPeriod) <= 4 * kTurn; at += static_cast<int>(kPeriod)) {
            int16_t played[kPeriod * 2], block[kPeriod];
            for (int i = 0; i < static_cast<int>(kPeriod); ++i) {
                const auto n = static_cast<size_t>(at + i);
                played[i * 2] = played[i * 2 + 1] = static_cast<int16_t>(std::clamp(far[n], -1.0f, 1.0f) * 32767);
                const float echo = at + i >= kDelay ? 0.17f * far[n - kDelay] : 0;
                block[i] = static_cast<int16_t>(std::lrint(32767 * std::clamp(near[n] + echo + normal(rng), -1.0f, 1.0f)));
            }
            mic.played(played, kPeriod);
            mic.clean(block, kPeriod);
            for (size_t i = 0; i < kPeriod; ++i) {
                out[static_cast<size_t>(at) + i] = static_cast<float>(block[i]) / 32768.0f;
                peak = std::max(peak, std::abs(block[i]));
            }
        }
        const auto db = [&](int from, int to) { return 20 * std::log10(rms(out, from, to)); };
        double mine[4];
        for (int n = 0; n < 4; ++n) mine[n] = db(n * kTurn + kMine + 4800, (n + 1) * kTurn);
        const double echo = db(kTurn + kSecond, kTurn + 7 * kSecond);
        std::printf("       voice at %.0f dB, sent: %.0f %.0f %.0f %.0f dB, echo left %.0f dB, peak %d\n", level, mine[0],
                    mine[1], mine[2], mine[3], echo, peak);
        for (const double v : mine) CHECK(v > -28 && v < -14); // the other side's voice comes at about -18 dB
        CHECK(echo < mine[0] - 20 && peak < 32000);
    }
    std::printf("[PASS] test_short_answers\n");
}

double cpu_ms() {
    timespec t{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return static_cast<double>(t.tv_sec) * 1e3 + static_cast<double>(t.tv_nsec) * 1e-6;
}

// Silence must not take longer than sound (numbers close to 0, see no_denormals.h): the car could not keep up.
void test_silence_is_fast() {
    std::mt19937 rng(1);
    std::normal_distribution<float> normal(0, 1);
    int err = 0;
    OpusEncoder* enc = opus_encoder_create(48000, 1, OPUS_APPLICATION_VOIP, &err);
    CHECK(enc && err == OPUS_OK && opus_encoder_ctl(enc, OPUS_SET_BITRATE(96000)) == OPUS_OK); // as the phone
    EchoCanceller mic;
    AudioMixer mixer;
    const AudioFormat fmt{AudioCodecKind::Opus, 48000, 1, 100, "telephony"};
    double clean[2] = {}, play[2] = {};
    uint16_t seq = 0;
    for (const int silent : {0, 1}) {
        for (int n = 0; n < 500; ++n) {
            int16_t far[kPeriod], out[kPeriod * 2], block[kPeriod];
            uint8_t packet[1500];
            for (size_t i = 0; i < kPeriod; ++i) far[i] = silent ? 0 : static_cast<int16_t>(2500 * normal(rng));
            const int len = opus_encode(enc, far, static_cast<int>(kPeriod), packet, sizeof(packet));
            CHECK(len > 0);
            mixer.push_packet(100, fmt, seq++, packet, static_cast<size_t>(len));
            double t = cpu_ms();
            mixer.render_s16le(out, kPeriod);
            if (n >= 100) play[silent] += cpu_ms() - t;
            for (size_t i = 0; i < kPeriod; ++i) block[i] = static_cast<int16_t>(out[i * 2] / 2 + 13 * normal(rng));
            t = cpu_ms();
            mic.played(out, kPeriod);
            mic.clean(block, kPeriod);
            if (n >= 100) clean[silent] += cpu_ms() - t;
        }
    }
    opus_encoder_destroy(enc);
    std::printf("       20 ms of voice / of silence: microphone %.2f / %.2f ms, playback %.2f / %.2f ms\n", clean[0] / 400,
                clean[1] / 400, play[0] / 400, play[1] / 400);
    CHECK(clean[1] < 2 * clean[0] && play[1] < 3 * play[0]);
    std::printf("[PASS] test_silence_is_fast\n");
}

// A louder driver than usual, standing still and driving: as loud as a voice should be,
// without the noise of the car growing as much.
void test_quiet_voice() {
    for (const float noise : {-62.0f, -45.0f}) {
        auto voice = talk(24, 200, 0.5f, 9);
        double sum = 0;
        for (const float v : voice) sum += static_cast<double>(v) * v;
        const auto scale = static_cast<float>(std::pow(10, -37 / 20.0) / std::sqrt(sum / static_cast<double>(voice.size())));
        std::mt19937 rng(1);
        std::normal_distribution<float> normal(0, std::pow(10.0f, noise / 20));
        EchoCanceller mic;
        const std::vector<int16_t> silence(kPeriod * 2, 0);
        std::vector<double> quiet_in, quiet_out;
        double in = 0, out = 0;
        int peak = 0, clipped = 0;
        for (size_t at = 0; at + kPeriod <= voice.size(); at += kPeriod) {
            int16_t block[kPeriod];
            double before = 0, after = 0;
            for (size_t i = 0; i < kPeriod; ++i) {
                block[i] = static_cast<int16_t>(std::lrint(32768 * (voice[at + i] * scale + normal(rng))));
                before += static_cast<double>(block[i]) * block[i];
            }
            mic.played(silence.data(), kPeriod);
            mic.clean(block, kPeriod);
            for (const int16_t v : block) after += static_cast<double>(v) * v, peak = std::max(peak, std::abs(v)), clipped += std::abs(v) > 32700;
            if (at < 6 * 48000) continue;
            in += before, out += after;
            quiet_in.push_back(before), quiet_out.push_back(after);
        }
        std::sort(quiet_in.begin(), quiet_in.end());
        std::sort(quiet_out.begin(), quiet_out.end());
        const double louder = 10 * std::log10(out / in);
        const double noisier = 10 * std::log10((quiet_out[10] + 1) / quiet_in[10]);
        std::printf("       noise at %.0f dB: the voice %+.1f dB, the noise in its pauses %+.1f dB, peak %d\n", noise, louder, noisier, peak);
        CHECK(louder > (noise < -50 ? 14 : 8) && louder < 21 && noisier < 8);
        CHECK(clipped < 50); // of a million: the first word of a loud voice, until the gain has come down
    }
    std::printf("[PASS] test_quiet_voice\n");
}

void test_echo() {
    constexpr size_t kSecond = 48000, kDelay = 231 * 48;
    auto far = talk(24, 120, 0.4f, 1), near = talk(24, 210, 0.2f, 2);
    std::fill(far.begin() + 16 * kSecond, far.end(), 0.0f);
    std::fill(near.begin(), near.begin() + 10 * kSecond, 0.0f);
    std::mt19937 rng(3);
    std::normal_distribution<float> normal(0, 1);
    std::vector<std::pair<size_t, float>> room{{0, 0.8f}};
    for (size_t i = 97; i < 60 * 48; i += 31) room.emplace_back(i, 0.12f * normal(rng) * std::exp(-static_cast<float>(i) / 900));
    std::vector<float> mic(far.size()), out(far.size());
    for (size_t i = 0; i < mic.size(); ++i) {
        mic[i] = near[i] + 0.0005f * normal(rng);
        for (const auto& [later, gain] : room) if (i >= kDelay + later) mic[i] += gain * std::tanh(far[i - kDelay - later]);
    }
    EchoCanceller echo;
    std::vector<int16_t> waiting;
    int16_t block[kPeriod];
    double before = 0, after = 0;
    for (size_t at = 0; at + kPeriod <= mic.size(); at += kPeriod) {
        for (size_t i = 0; i < kPeriod; ++i) {
            waiting.insert(waiting.end(), 2, static_cast<int16_t>(std::clamp(far[at + i], -1.0f, 1.0f) * 32767));
            block[i] = static_cast<int16_t>(std::clamp(mic[at + i], -1.0f, 1.0f) * 32767);
        }
        if (rng() % 2 == 0 || waiting.size() >= kPeriod * 8) { // the two threads do not run in step
            echo.played(waiting.data(), waiting.size() / 2);
            waiting.clear();
        }
        echo.clean(block, kPeriod);
        for (size_t i = 0; i < kPeriod; ++i) out[at + i] = block[i] / 32768.0f;
        if (at == 2 * kSecond) echo.report();
        if (at == 10 * kSecond - kPeriod) {
            const auto r = echo.report();
            before = r.before_db;
            after = r.after_db;
        }
    }
    const auto level = [](const std::vector<float>& v, size_t from, size_t to) {
        double sum = 1e-12;
        for (size_t i = from * kSecond; i < to * kSecond; ++i) sum += static_cast<double>(v[i]) * v[i];
        return 10 * std::log10(sum / static_cast<double>((to - from) * kSecond));
    };
    std::printf("       the other side alone: %.0f -> %.0f dB (as logged: %.0f -> %.0f); both: %.0f, the user in it %.0f -> %.0f dB; "
                "the user alone %.1f -> %.1f dB\n", level(mic, 2, 10), level(out, 2, 10), before, after, level(mic, 11, 16),
                level(near, 11, 16), level(out, 11, 16), level(near, 17, 24), level(out, 17, 24));
    CHECK(level(mic, 2, 10) > -30 && level(out, 2, 10) < level(mic, 2, 10) - 25);
    CHECK(std::abs(before - level(mic, 2, 10)) < 1.5 && std::abs(after - level(out, 2, 10)) < 3);
    CHECK(level(out, 11, 16) > level(near, 11, 16) - 9);           // both at once: quieter, not gone
    std::printf("[PASS] test_echo\n");
}

// The phone is out of reach for 1.5 s, everything in between is lost: what it still has comes back.
void test_out_of_reach() {
    auto phone = PhoneAudio::wifi_music(60, 1024 / 48.0, 1, 3);
    for (auto& p : phone.packets) if (p.sent > 40000 && p.sent < 41500) p.arrives = -1;
    const auto r = drive(phone, lpcm(102, "media"), true, 3);
    CHECK(r.interruptions == 1 && r.interrupted_ms > 300 && r.interrupted_ms < 1100 && r.missing < 10);
    std::printf("[PASS] test_out_of_reach (interrupted for %.0f ms, %d packets silent)\n", r.interrupted_ms, static_cast<int>(r.missing));
}
} // namespace

int main(int argc, char** argv) {
    const std::string only = argc > 1 ? argv[1] : "";
    if (only.empty() || only == "short") {
        test_navigation_lowers_music();
        test_places_in_the_queue();
        test_empty_queue();
        test_stream_ends();
        test_numbers_jump();
        test_clean_highs();
        test_low_rates();
        test_transparent();
        test_microphone();
        test_aac();
        test_opus_conceals();
        test_stream_asks_again();
        test_resend_requests();
        test_out_of_reach();
    }
    if (only.empty() || only == "car") test_as_in_the_car();
    if (only.empty() || only == "clocks") test_clocks_differ();
    if (only.empty() || only == "echo") test_echo(), test_quiet_voice(), test_short_answers(), test_silence_is_fast();
    std::printf("ALL AUDIO TESTS PASSED!\n");
    return 0;
}
