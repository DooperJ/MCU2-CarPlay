#pragma once

#include "airplay/resend_requests.h"
#include "common/bytes.h"
#include "net/net_stack.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace carplay {

enum class AudioCodecKind { Lpcm, Opus, AacLc };

struct AudioFormat {
    AudioCodecKind codec = AudioCodecKind::Lpcm;
    int sample_rate = 48000; // of the decoded sound; Opus: always 48000, whatever the phone encodes
    int channels = 2;
    int stream_type = 100; // 100=MainAudio, 101=AltAudio, 102=MainHighAudio
    std::string audio_type = "media";
    int opus_rate = 0;       // what the phone encodes, 16000, 24000 or 48000; its RTP clock runs at that rate

    int clock_rate() const { return opus_rate ? opus_rate : sample_rate; }

    static AudioFormat from_bits(uint64_t bits, int stream_type, const std::string& audio_type);
};

struct MicUplinkConfig {
    std::string audio_type;
    AudioCodecKind codec = AudioCodecKind::Lpcm;
    int sample_rate = 48000;
    int clock_rate = 48000;
    int channels = 1;
    int payload_type = 100;
    int frame_ms = 20;
    int opus_bitrate = 48000;
    Ip6Endpoint peer;
    Bytes key32;

    // Length of a PCM packet, `asked` by the phone or 0. One that does not fit into a network packet would be
    // split on its way, and the phone drops those: the other side of a call hears nothing.
    static int pcm_frame_ms(int sample_rate, int asked);
};

class AudioStream {
public:
    using StartedCb = std::function<void(uint32_t first_sample)>;
    // In the order they arrive: one that was lost and asked for again comes after its successors.
    using PayloadCb = std::function<void(const uint8_t* payload, size_t len, uint16_t seq)>;

    AudioStream(INetStack& stack, Bytes key32, AudioFormat fmt);
    ~AudioStream();

    // Must be called on the I/O thread; returns (data_port, control_port)
    // `phone_control`: where the phone takes requests for lost packets; port 0 = it named none
    std::pair<uint16_t, uint16_t> open(StartedCb on_started, PayloadCb on_payload, const Ip6Endpoint& phone_control = {});
    void close();
    void poll_timers(uint64_t now); // lost packets are asked for again

    const AudioFormat& format() const { return fmt_; }

private:
    void on_udp(const uint8_t* data, size_t len);
    void on_rtp(const uint8_t* rtp, size_t len);

    INetStack& stack_;
    Bytes key_;
    AudioFormat fmt_;
    std::shared_ptr<IUdpSocket> data_sock_;
    std::shared_ptr<IUdpSocket> ctrl_sock_;
    std::unique_ptr<ResendRequests> resend_;
    StartedCb on_started_;
    PayloadCb on_payload_;
    bool started_ = false;
    uint64_t rx_ok_ = 0;
    uint64_t rx_err_ = 0;
    uint16_t next_seq_ = 0;
    uint64_t last_rx_ms_ = 0, longest_wait_ms_ = 0, long_waits_ = 0; // between two packets
};

// Microphone uplink packetizer (seals PCM BE or Opus into AirPlay RTP + ChaCha20-Poly1305)
class MicPacketizer {
public:
    MicPacketizer(Bytes key32, uint8_t payload_type);
    Bytes seal(const uint8_t* payload, size_t len, uint32_t rtp_samples);
    static Bytes swap_pcm_le_to_be(const int16_t* samples, size_t count);

private:
    Bytes key_;
    uint8_t pt_ = 100;
    uint16_t seq_ = 0;
    uint32_t ts_ = 0;
    uint64_t nonce_ = 0;
};

} // namespace carplay
