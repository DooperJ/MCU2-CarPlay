#pragma once

#include "airplay/audio_stream.h"
#include "audio/aac_decoder.h"

#include <cstdint>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

struct OpusDecoder;

namespace carplay {

// Plays the phone's streams, mixed to 48 kHz stereo. The packets of a stream wait in a queue, in the order of
// their numbers, and every number has its place in it:
// - the first packet is played a fixed time after it came (delay_ms), that is all the buffering there is
// - a packet that is still missing when its turn comes leaves its time silent (calls: the decoder conceals it)
// - with an empty queue the sound stands still, and goes on with the next packet
// - a stream that ends is played to its end
// 48 kHz sound passes unchanged, sample by sample, unless its speed is being trimmed to the phone's clock.
// Navigation and Siri (101) lower the main sound by 12 dB.
class AudioMixer {
public:
    static constexpr int kOutRate = 48000;
    static constexpr int kOutChannels = 2;

    AudioMixer();
    ~AudioMixer();

    // From a packet's arrival to its way into the sound card, whose own time comes on top. So long may the
    // phone be silent. Music over Wi-Fi: what the phone declares.
    static int delay_ms(const AudioFormat& fmt);

    void stream_started(int stream_type, const AudioFormat& fmt);
    // In any order; packets asked for again may come much later than their neighbours.
    void push_packet(int stream_type, const AudioFormat& fmt, uint16_t seq, const uint8_t* data, size_t len);
    void stream_stopped(int stream_type);
    void clear_all();

    // Mixes `frames` stereo 48kHz frames into `out_s16le` (length = frames * 2).
    // Returns true if a stream had something to play.
    bool render_s16le(int16_t* out_s16le, size_t frames);
    bool has_active_streams() const;
    bool has_queued_audio() const;
    size_t max_buffered_frames() const;

    struct Report {
        uint64_t played = 0;        // packets
        uint64_t missing = 0;       // silent: not there when their turn came
        uint64_t concealed = 0;     // the same in a call
        uint64_t late = 0;          // came after their turn
        uint64_t skipped = 0;       // thrown away because too much was waiting
        uint64_t interruptions = 0; // in the middle of the sound, whatever the reason
        double interrupted_ms = 0;
    };
    Report report() const; // of all streams so far

private:
    struct OpusDelete {
        void operator()(OpusDecoder* d) const;
    };

    struct Channel {
        int type = 0;
        AudioFormat fmt;
        std::unique_ptr<OpusDecoder, OpusDelete> opus;
        std::unique_ptr<AacDecoder> aac;
        bool ending = false;             // nothing more comes: play the rest

        std::map<int64_t, std::vector<uint8_t>> packets; // by number, counted on beyond 65535
        int64_t next = 0, newest = -1;   // to be played; the highest that came
        size_t packet_frames = 0;        // at the stream's own rate
        double delay_frames = 0;         // from here on at 48 kHz
        bool begun = false;              // the first packet has been played

        std::vector<float> pcm;          // decoded, L,R, at the stream's own rate; the first ones are played already
        size_t at = 0;                   // the next one to be played, in frames
        double part = 0.0;               // of the way to the one after it
        size_t waiting() const { return pcm.size() / 2 - at; }

        double speed = 1.0;              // follows the phone's clock
        double highest = 0, lowest = 1e18; // of the queue: since the last look at the speed; in all
        size_t measured = 0;             // frames since the last look

        uint64_t gap_missing = 0, gap_concealed = 0, gap_skipped = 0; // since the last packet that was there
        size_t gap_empty = 0;            // frames
        Report report;

        // Opus, for the log: how loud and how finely coded the phone sends it. No sound is kept.
        struct Level {
            uint64_t packets = 0, voiced = 0, voiced_bytes = 0; // voiced: louder than -50 dB
            double voiced_square = 0;
            float peak = 0;
        } level;
    };

    Channel& start_locked(int stream_type, const AudioFormat& fmt);
    Channel* open_channel_locked(int stream_type);
    void finish_locked(const Channel& ch);
    static double frames_of(const Channel& ch, double packets);
    static double queued_frames(const Channel& ch);
    static bool take_next(Channel& ch);
    static void end_gap(Channel& ch);
    static std::vector<float> decode(Channel& ch, const std::vector<uint8_t>& packet);
    static size_t play(Channel& ch, float* sum, size_t frames, const float* gains);
    static void follow_clock(Channel& ch, size_t frames);

    mutable std::mutex mu_;
    std::list<Channel> channels_; // of one type at most one that is not ending
    Report ended_;
    float main_duck_gain_ = 1.0f;
};

} // namespace carplay
