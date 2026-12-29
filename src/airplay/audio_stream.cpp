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
constexpr int kMaxLatePackets = 8;           // more in a row: the phone counts from another number now
constexpr uint64_t kLostLogIntervalMs = 10000;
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
    rx_lost_ = 0;
    missing_ = 0;
    late_ = 0;
    logged_lost_ = 0;
    last_lost_log_ms_ = 0;
    last_rx_ms_ = 0;
    longest_wait_ms_ = 0;
    long_waits_ = 0;

    data_sock_ = stack_.bind_udp(0, [this](const Ip6Endpoint& from, const uint8_t* data, size_t len) {
        on_data_udp(from, data, len);
    });
    ctrl_sock_ = stack_.bind_udp(0, [this](const Ip6Endpoint& from, const uint8_t* data, size_t len) {
        if (resend_) resend_->on_control(from.port, data, len, now_ms());
    });
    if (!data_sock_ || !ctrl_sock_) {
        close();
        return {0, 0};
    }
    resend_ = std::make_unique<ResendRequests>(
        fmt_.stream_type, phone_control.port, key_,
        [this, phone_control](const uint8_t* data, size_t len, bool from_data) {
            const auto& sock = from_data ? data_sock_ : ctrl_sock_;
            return sock && sock->send_to_now(phone_control, data, len);
        });
    return {data_sock_->local_port(), ctrl_sock_->local_port()};
}

void AudioStream::close() {
    if (data_sock_ && rx_ok_ > 0) {
        LOGI(kTag, "audio type=%d ended: %llu packets, %llu lost, %llu not decrypted, longest wait %llu ms, %llu waits over 60 ms",
             fmt_.stream_type,
             static_cast<unsigned long long>(rx_ok_), static_cast<unsigned long long>(rx_lost_),
             static_cast<unsigned long long>(rx_err_), static_cast<unsigned long long>(longest_wait_ms_),
             static_cast<unsigned long long>(long_waits_));
        if (resend_) resend_->finish();
    }
    resend_.reset();
    if (data_sock_) { data_sock_->close_now(); data_sock_.reset(); }
    if (ctrl_sock_) { ctrl_sock_->close_now(); ctrl_sock_.reset(); }
}

void AudioStream::on_data_udp(const Ip6Endpoint& from, const uint8_t* wire, size_t len) {
    if (resend_ && ResendRequests::is_answer(wire, len)) { // to a request sent from this port
        resend_->on_control(from.port, wire, len, now_ms());
        return;
    }
    if (len < kRtpHdrLen + kTagLen + kNonceLen) return;
    size_t sealed_len = len - kRtpHdrLen - kNonceLen;
    const uint8_t* aad = wire + 4; // timestamp + SSRC (8 bytes)
    Bytes nonce(12, 0);
    std::memcpy(nonce.data() + 4, wire + len - kNonceLen, kNonceLen);
    uint32_t sample = read_u32_be(wire + 4);
    const uint16_t seq = read_u16_be(wire + 2);
    const uint16_t gap = static_cast<uint16_t>(seq - next_seq_);
    if (rx_ok_ == 0) {
        next_seq_ = static_cast<uint16_t>(seq + 1);
    } else if (gap < 0x8000) {
        if (gap > 0 && resend_) resend_->on_missing(next_seq_, gap, now_ms());
        rx_lost_ += gap;
        missing_ += gap;
        late_ = 0;
        next_seq_ = static_cast<uint16_t>(seq + 1);
    } else if (++late_ <= kMaxLatePackets) {
        if (resend_) resend_->on_late(seq, now_ms());
        return; // a duplicate, or its place has been filled already
    } else {
        late_ = 0;
        missing_ = 0;
        next_seq_ = static_cast<uint16_t>(seq + 1);
    }

    auto plain = chacha_open(key_, nonce, wire + kRtpHdrLen, sealed_len, aad, 8);
    if (!plain) {
        if (rx_ok_ > 0) ++missing_;
        if (++rx_err_ == 1) {
            LOGW(kTag, "audio type=%d decrypt failed len=%zu", fmt_.stream_type, len);
        }
        return;
    }
    const uint64_t now = now_ms();
    if (last_rx_ms_ != 0) {
        longest_wait_ms_ = std::max(longest_wait_ms_, now - last_rx_ms_);
        if (now - last_rx_ms_ > kLongWaitMs) ++long_waits_;
    }
    last_rx_ms_ = now;
    if (resend_) resend_->on_packet(seq, now);
    if (++rx_ok_ <= 2) {
        LOGI(kTag, "audio type=%d (%s) pkt=%llu payload=%zuB rate=%d ch=%d",
             fmt_.stream_type, fmt_.audio_type.c_str(),
             static_cast<unsigned long long>(rx_ok_), plain->size(),
             fmt_.sample_rate, fmt_.channels);
    }
    if (rx_lost_ > logged_lost_ && now_ms() - last_lost_log_ms_ >= kLostLogIntervalMs) {
        LOGI(kTag, "audio type=%d: %llu packets lost (%llu of %llu so far)", fmt_.stream_type,
             static_cast<unsigned long long>(rx_lost_ - logged_lost_), static_cast<unsigned long long>(rx_lost_),
             static_cast<unsigned long long>(rx_lost_ + rx_ok_));
        logged_lost_ = rx_lost_;
        last_lost_log_ms_ = now_ms();
    }
    if (!started_) {
        started_ = true;
        if (on_started_) on_started_(sample);
    }
    const int lost = std::exchange(missing_, 0);
    if (on_payload_) on_payload_(plain->data(), plain->size(), sample, lost);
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
