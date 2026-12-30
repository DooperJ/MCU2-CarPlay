#include "airplay/audio_stream.h"
#include "airplay/hap_crypto.h"
#include "common/log.h"

#include <algorithm>
#include <cstring>
#include <utility>

namespace carplay {

namespace {
constexpr const char* kTag = "audio-rx";
constexpr size_t kRtpHdrLen = 12;
constexpr size_t kTagLen = 16;
constexpr size_t kNonceLen = 8;
constexpr int kFarAway = 256;                // packets ahead or behind: the phone counts from another number now
constexpr uint64_t kLongWaitMs = 60;
} // namespace

AudioFormat AudioFormat::from_bits(uint64_t bits, int stream_type, const std::string& audio_type) {
    AudioFormat f;
    f.stream_type = stream_type;
    f.audio_type = audio_type;
    if (bits & (0x10000000ULL | 0x20000000ULL | 0x40000000ULL)) {
        f.codec = AudioCodecKind::Opus;
        f.sample_rate = 48000;
        f.channels = 1;
        f.opus_rate = (bits & 0x10000000ULL) ? 16000 : (bits & 0x20000000ULL) ? 24000 : 48000;
        return f;
    }
    if (bits & (0x400000ULL | 0x800000ULL)) {
        f.codec = AudioCodecKind::AacLc;
        f.sample_rate = (bits & 0x800000ULL) ? 48000 : 44100;
        f.channels = 2;
        return f;
    }
    f.codec = AudioCodecKind::Lpcm;
    switch (bits) {
        case 0x4ULL:    f.sample_rate = 8000;  f.channels = 1; break;
        case 0x8ULL:    f.sample_rate = 8000;  f.channels = 2; break;
        case 0x10ULL:   f.sample_rate = 16000; f.channels = 1; break;
        case 0x20ULL:   f.sample_rate = 16000; f.channels = 2; break;
        case 0x40ULL:   f.sample_rate = 24000; f.channels = 1; break;
        case 0x80ULL:   f.sample_rate = 24000; f.channels = 2; break;
        case 0x100ULL:  f.sample_rate = 32000; f.channels = 1; break;
        case 0x200ULL:  f.sample_rate = 32000; f.channels = 2; break;
        case 0x400ULL:  f.sample_rate = 44100; f.channels = 1; break;
        case 0x800ULL:  f.sample_rate = 44100; f.channels = 2; break;
        case 0x4000ULL: f.sample_rate = 48000; f.channels = 1; break;
        case 0x8000ULL: f.sample_rate = 48000; f.channels = 2; break;
        default:        f.sample_rate = 48000; f.channels = 2; break;
    }
    return f;
}

int MicUplinkConfig::pcm_frame_ms(int sample_rate, int asked) {
    constexpr int kFits = 1500 - 40 - 8 - static_cast<int>(kRtpHdrLen + kTagLen + kNonceLen); // IPv6, UDP
    const int ms = asked > 0 ? std::clamp(asked, 5, 60) : 20;
    return sample_rate * ms / 1000 * 2 <= kFits ? ms : 10;
}

AudioStream::AudioStream(INetStack& stack, Bytes key32, AudioFormat fmt)
    : stack_(stack), key_(std::move(key32)), fmt_(std::move(fmt)) {}

AudioStream::~AudioStream() {
    close();
}

std::pair<uint16_t, uint16_t> AudioStream::open(StartedCb on_started, PayloadCb on_payload,
                                                 const Ip6Endpoint& phone_control) {
    close();
    on_started_ = std::move(on_started);
    on_payload_ = std::move(on_payload);
    started_ = false;
    rx_ok_ = 0;
    rx_err_ = 0;
    last_rx_ms_ = 0;
    longest_wait_ms_ = 0;
    long_waits_ = 0;

    // The phone may answer a request for lost packets on either port.
    const auto on_udp = [this](const Ip6Endpoint&, const uint8_t* data, size_t len) { this->on_udp(data, len); };
    data_sock_ = stack_.bind_udp(0, on_udp);
    ctrl_sock_ = stack_.bind_udp(0, on_udp);
    if (!data_sock_ || !ctrl_sock_) {
        close();
        return {0, 0};
    }
    ResendRequests::SendFn send;
    if (phone_control.port != 0) {
        send = [this, phone_control](const uint8_t* data, size_t len) {
            return ctrl_sock_ && ctrl_sock_->send_to_now(phone_control, data, len);
        };
    }
    resend_ = std::make_unique<ResendRequests>(std::move(send));
    return {data_sock_->local_port(), ctrl_sock_->local_port()};
}

void AudioStream::close() {
    if (resend_ && rx_ok_ > 0) {
        const auto n = [](uint64_t v) { return static_cast<unsigned long long>(v); };
        const auto& r = resend_->stats();
        LOGI(kTag, "audio type=%d ended: %llu packets, %llu not decrypted, longest wait %llu ms, %llu waits over 60 ms; "
                   "%llu lost, %llu came back (%llu ms on average, %llu at most), %llu never, %llu not asked for, %llu requests",
             fmt_.stream_type, n(rx_ok_), n(rx_err_), n(longest_wait_ms_), n(long_waits_), n(r.lost), n(r.came_back),
             n(r.came_back ? r.sum_ms / r.came_back : 0), n(r.slowest_ms), n(r.gave_up), n(r.not_asked), n(r.requests));
    }
    resend_.reset();
    if (data_sock_) { data_sock_->close_now(); data_sock_.reset(); }
    if (ctrl_sock_) { ctrl_sock_->close_now(); ctrl_sock_.reset(); }
}

void AudioStream::poll_timers(uint64_t now) {
    if (resend_) resend_->tick(now);
}

void AudioStream::on_udp(const uint8_t* data, size_t len) {
    if (ResendRequests::is_answer(data, len)) on_rtp(data + 4, len - 4);
    else on_rtp(data, len);
}

void AudioStream::on_rtp(const uint8_t* wire, size_t len) {
    if (len < kRtpHdrLen + kTagLen + kNonceLen) return; // or an answer without a packet: the phone has it no more
    const size_t sealed_len = len - kRtpHdrLen - kNonceLen;
    const uint8_t* aad = wire + 4; // timestamp + SSRC (8 bytes)
    Bytes nonce(12, 0);
    std::memcpy(nonce.data() + 4, wire + len - kNonceLen, kNonceLen);
    const auto plain = chacha_open(key_, nonce, wire + kRtpHdrLen, sealed_len, aad, 8);
    if (!plain) { // as good as lost
        if (++rx_err_ == 1) LOGW(kTag, "audio type=%d decrypt failed len=%zu", fmt_.stream_type, len);
        return;
    }

    const uint64_t now = now_ms();
    const uint16_t seq = read_u16_be(wire + 2);
    const auto ahead = static_cast<int16_t>(seq - next_seq_);
    if (rx_ok_ == 0 || ahead >= 0 || ahead < -kFarAway) {
        if (rx_ok_ > 0 && ahead > 0) resend_->missing(next_seq_, static_cast<size_t>(ahead), now);
        next_seq_ = static_cast<uint16_t>(seq + 1);
        if (last_rx_ms_ != 0) {
            longest_wait_ms_ = std::max(longest_wait_ms_, now - last_rx_ms_);
            if (now - last_rx_ms_ > kLongWaitMs) ++long_waits_;
        }
        last_rx_ms_ = now;
    } else {
        resend_->arrived(seq, now);
    }
    if (++rx_ok_ <= 2) {
        LOGI(kTag, "audio type=%d (%s) pkt=%llu payload=%zuB rate=%d ch=%d",
             fmt_.stream_type, fmt_.audio_type.c_str(),
             static_cast<unsigned long long>(rx_ok_), plain->size(),
             fmt_.clock_rate(), fmt_.channels);
    }
    if (!started_) {
        started_ = true;
        if (on_started_) on_started_(read_u32_be(wire + 4));
    }
    if (on_payload_) on_payload_(plain->data(), plain->size(), seq);
}

// --- MicPacketizer ---

MicPacketizer::MicPacketizer(Bytes key32, uint8_t payload_type)
    : key_(std::move(key32)), pt_(payload_type) {}

Bytes MicPacketizer::seal(const uint8_t* payload, size_t len, uint32_t rtp_samples) {
    uint8_t hdr[kRtpHdrLen] = {0};
    hdr[0] = 0x80;
    hdr[1] = static_cast<uint8_t>(pt_ & 0x7f);
    write_u16_be(hdr + 2, seq_);
    write_u32_be(hdr + 4, ts_);

    Bytes nonce = hap_nonce_u64(nonce_);
    Bytes sealed = chacha_seal(key_, nonce, payload, len, hdr + 4, 8);

    Bytes pkt;
    pkt.reserve(kRtpHdrLen + sealed.size() + kNonceLen);
    append_bytes(pkt, hdr, kRtpHdrLen);
    append_bytes(pkt, sealed);
    uint8_t ntail[8];
    write_u64_le(ntail, nonce_);
    append_bytes(pkt, ntail, 8);

    seq_ = static_cast<uint16_t>((seq_ + 1) & 0xffff);
    ts_ += rtp_samples;
    nonce_++;
    return pkt;
}

Bytes MicPacketizer::swap_pcm_le_to_be(const int16_t* samples, size_t count) {
    Bytes out(count * 2);
    for (size_t i = 0; i < count; ++i) {
        uint16_t v = static_cast<uint16_t>(samples[i]);
        out[i * 2] = static_cast<uint8_t>((v >> 8) & 0xff);
        out[i * 2 + 1] = static_cast<uint8_t>(v & 0xff);
    }
    return out;
}

} // namespace carplay
