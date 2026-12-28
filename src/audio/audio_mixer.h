#pragma once

#include "airplay/audio_stream.h"
#include "audio/aac_decoder.h"

#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

struct OpusDecoder;

namespace carplay {

// 48kHz 2ch float mixer combining CarPlay MainAudio (100/102) + AltAudio (101)
// with smooth 150ms -12 dB ducking and LPCM BE->LE / Opus / AAC-LC / resampling.
class AudioMixer {
public:
    static constexpr int kOutRate = 48000;
    static constexpr int kOutChannels = 2;

    AudioMixer();
    ~AudioMixer();

    void stream_started(int stream_type, const AudioFormat& fmt);
    // `lost` packets are missing right before this one. Their time is filled with a continuation of the sound:
    // without that, every loss shortens what is buffered until the music stops to buffer anew.
    void push_payload(int stream_type, const AudioFormat& fmt, const uint8_t* data, size_t len, int lost = 0);
    void stream_stopped(int stream_type);
    void clear_all();

    // Mixes `frames` stereo 48kHz frames into `out_s16le` (length = frames * 2).
    // Returns true if any non-silent audio was mixed.
    bool render_s16le(int16_t* out_s16le, size_t frames);
    bool has_active_streams() const;
    bool has_primed_audio() const;
    size_t max_buffered_frames() const;
    uint64_t main_underruns() const;

private:
    static constexpr int kPast = 7; // played samples the interpolation still needs

    struct ChannelState {
        AudioFormat fmt;
        OpusDecoder* opus = nullptr;
        std::unique_ptr<AacDecoder> aac;
        bool undecodable_logged = false;
        std::deque<float> fifo; // interleaved L,R at 48kHz
        double resamp_pos = 0.0;
        double out_pos = 0.0;       // fractional read cursor for adaptive clock-drift tracking
        float past[kPast * 2] = {}; // the last played samples, oldest first
        double avg_fill_frames = 0.0;
        double fill_smoothing = 0.08;
        float prev_l = 0.0f;
        float prev_r = 0.0f;
        float last_out_l = 0.0f;
        float last_out_r = 0.0f;
        size_t prime_frames = 6720;
        size_t reprime_frames = 4320;
        size_t target_frames = 3840;
        size_t max_frames = 24000;
        size_t grow_frames = 0;     // added to the target after every underrun
        bool active = false;
        bool primed = false;        // true once jitter buffer reaches prebuffer threshold
        uint32_t primed_periods = 0;
        int fade_in_rem = 0;        // 2ms smooth fade-in after prime/re-prime
        int fade_out_rem = 0;       // 2ms smooth fade-out on underrun (no click/pop)
        uint64_t underruns = 0;
        std::vector<float> tail;    // the last decoded sound, before resampling
        size_t packet_frames = 0;   // of the last packet
        std::vector<uint8_t> last_packet; // AAC
        // Opus, for the log: how loud and how finely coded the phone sends it. No sound is kept.
        struct Level {
            uint64_t packets = 0, bytes = 0, voiced = 0, voiced_bytes = 0; // voiced: louder than -50 dB
            double voiced_square = 0;
            float peak = 0;
        } level;
    };

    static void open_decoder(ChannelState& ch, const AudioFormat& fmt);
    static void configure_thresholds(ChannelState& ch, int stream_type, const AudioFormat& fmt);
    void push_decoded_locked(ChannelState& ch, std::vector<float>& pcm, int rate, int channels, int lost);
    void push_interleaved_48k_locked(ChannelState& ch, const float* src, size_t src_frames,
                                     int src_rate, int src_ch);

    mutable std::mutex mu_;
    std::map<int, ChannelState> channels_;
    std::deque<float> outro_; // the faded end of a stopped stream, interleaved
    uint64_t outro_since_ms_ = 0;
    float main_duck_gain_ = 1.0f;
    uint64_t last_underrun_log_ms_ = 0;
    uint64_t last_logged_underruns_ = 0;
};

} // namespace carplay
