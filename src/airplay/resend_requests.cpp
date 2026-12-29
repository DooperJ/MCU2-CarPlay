#include "airplay/resend_requests.h"
#include "airplay/hap_crypto.h"
#include "common/log.h"

#include <algorithm>
#include <cstring>
#include <iterator>
#include <utility>

namespace carplay {

namespace {
constexpr const char* kTag = "resend";
constexpr size_t kRtpHdrLen = 12, kTagLen = 16, kNonceLen = 8;
constexpr size_t kMaxPending = 64;
constexpr int kMaxTimes = 3;
constexpr uint64_t kAskAgainMs = 150;
constexpr uint64_t kGiveUpMs = 1000;
constexpr uint64_t kTestIntervalMs = 1000;
constexpr uint64_t kFirstTestPacket = 50;
constexpr uint16_t kTestDistance = 10; // packets ago: the phone surely still has it

// How AirPlay speakers ask, twice; then variations, in case CarPlay differs. The first way that works stays.
struct Way {
    uint8_t type;
    bool from_data;
};
constexpr Way kWays[] = {{0xd5, false}, {0xd5, false}, {0x55, false}, {0xd5, true}};
} // namespace

ResendRequests::ResendRequests(int stream_type, uint16_t phone_port, Bytes key32, SendFn send)
    : type_(stream_type), phone_port_(phone_port), key_(std::move(key32)), send_(std::move(send)) {
    if (phone_port_ == 0) LOGI(kTag, "type=%d: the phone named no control port, lost packets cannot be asked for", type_);
    else LOGI(kTag, "type=%d: trial of asking the phone again, its control port is %u", type_, phone_port_);
}

void ResendRequests::request(uint16_t first, uint16_t count, int way) {
    uint8_t p[8] = {0x80, kWays[way].type, 0, 1};
    write_u16_be(p + 4, first);
    write_u16_be(p + 6, count);
    ++stats_.requests;
    if (!send_ || !send_(p, sizeof(p), kWays[way].from_data)) LOGW(kTag, "type=%d: request not sent", type_);
}

void ResendRequests::on_packet(uint16_t seq, uint64_t now) {
    if (phone_port_ == 0) return;
    ++packets_;
    tick(now);
    if (verdict_ || packets_ < kFirstTestPacket || now < next_test_ms_) return;
    if (stats_.tests == static_cast<int>(std::size(kWays))) {
        verdict_ = true;
        LOGW(kTag, "type=%d RESULT: the phone did NOT answer any of %d test requests", type_, stats_.tests);
        return;
    }
    const uint16_t wanted = static_cast<uint16_t>(seq - kTestDistance);
    if (pending_.count(wanted)) return; // really lost: asked for already
    const int way = stats_.tests++;
    pending_[wanted] = {now, now, 1, way};
    next_test_ms_ = now + kTestIntervalMs;
    LOGI(kTag, "type=%d test %d: asking for packet %u, which has arrived (request type 0x%02x, from the %s port)", type_,
         way + 1, wanted, kWays[way].type, kWays[way].from_data ? "audio" : "control");
    request(wanted, 1, way);
}

void ResendRequests::on_missing(uint16_t first, size_t count, uint64_t now) {
    stats_.lost += static_cast<int>(count);
    if (phone_port_ == 0 || count > kMaxPending || pending_.size() + count > kMaxPending) {
        stats_.not_asked += static_cast<int>(count);
        return;
    }
    for (size_t i = 0; i < count; ++i) pending_[static_cast<uint16_t>(first + i)] = {now, now, 1, -1};
    request(first, static_cast<uint16_t>(count), way_);
}

void ResendRequests::tick(uint64_t now) {
    for (auto it = pending_.begin(); it != pending_.end();) {
        Pending& p = it->second;
        if (now - p.since >= kGiveUpMs) {
            if (p.test < 0) ++stats_.given_up;
            it = pending_.erase(it);
            continue;
        }
        if (p.test < 0 && p.times < kMaxTimes && now - p.asked >= kAskAgainMs) {
            ++p.times;
            p.asked = now;
            request(it->first, 1, way_);
        }
        ++it;
    }
}

void ResendRequests::answered(std::map<uint16_t, Pending>::iterator it, uint64_t now, size_t len) {
    const Pending p = it->second;
    const uint16_t seq = it->first;
    const uint64_t delay = now - p.since;
    pending_.erase(it);
    stats_.delay_sum += delay;
    stats_.delay_max = std::max(stats_.delay_max, delay);
    if (p.test >= 0) {
        ++stats_.tests_answered;
        way_ = p.test;
    } else {
        ++stats_.recovered;
    }
    if (!works_) {
        works_ = verdict_ = true;
        LOGI(kTag, "type=%d RESULT: the phone ANSWERS, packet %u came back after %llu ms and can be decrypted", type_, seq,
             static_cast<unsigned long long>(delay));
    }
    if (p.test < 0 && logged_recovered_ < 5) {
        ++logged_recovered_;
        LOGI(kTag, "type=%d lost packet %u came back after %llu ms, asked %d times, %zu bytes", type_, seq,
             static_cast<unsigned long long>(delay), p.times, len);
    }
}

void ResendRequests::on_late(uint16_t seq, uint64_t now) {
    const auto it = pending_.find(seq);
    if (it == pending_.end()) return;
    if (it->second.test >= 0) { // it had arrived before, so this copy is the answer
        answered(it, now, 0);
        return;
    }
    // Either an answer on this port or the packet itself, overtaken by others: cannot be told apart.
    ++stats_.late_by_itself;
    pending_.erase(it);
}

bool ResendRequests::readable(const uint8_t* rtp, size_t len) const {
    if (len < kRtpHdrLen + kTagLen + kNonceLen) return false;
    Bytes nonce(12, 0);
    std::memcpy(nonce.data() + 4, rtp + len - kNonceLen, kNonceLen);
    return chacha_open(key_, nonce, rtp + kRtpHdrLen, len - kRtpHdrLen - kNonceLen, rtp + 4, 8).has_value();
}

void ResendRequests::on_control(uint16_t from_port, const uint8_t* data, size_t len, uint64_t now) {
    if (logged_control_ < 5) { // the beginning only: headers, no sound
        ++logged_control_;
        LOGI(kTag, "type=%d control packet from port %u: type %d, %zu bytes, %s", type_, from_port,
             len >= 2 ? data[1] & 0x7f : -1, len, hex_encode(data, std::min<size_t>(len, 16)).c_str());
    }
    if (!is_answer(data, len)) return;
    if (len < 4 + kRtpHdrLen) {
        ++stats_.refused; // too short for a packet: the phone does not have it any more
        return;
    }
    const uint8_t* rtp = data + 4;
    if (!readable(rtp, len - 4)) {
        ++stats_.unreadable;
        return;
    }
    const auto it = pending_.find(read_u16_be(rtp + 2));
    if (it == pending_.end()) ++stats_.unexpected; // a second copy, or after we gave up
    else answered(it, now, len - 4);
}

void ResendRequests::finish() {
    if (finished_) return;
    finished_ = true;
    const int answers = stats_.recovered + stats_.tests_answered;
    int open = 0;
    for (const auto& kv : pending_) open += kv.second.test < 0;
    LOGI(kTag, "type=%d summary: %s; tests %d of %d answered; %d lost: %d came back, %d late on the audio port, "
               "%d never, %d open at the end, %d not asked for; %d requests; answers after %llu ms on average, %llu ms at most; "
               "%d refused, %d unreadable, %d unexpected",
         type_, phone_port_ == 0 ? "no control port" : works_ ? "ANSWERS" : verdict_ ? "NO ANSWER" : "too short to tell",
         stats_.tests_answered, stats_.tests, stats_.lost, stats_.recovered, stats_.late_by_itself, stats_.given_up, open,
         stats_.not_asked, stats_.requests,
         static_cast<unsigned long long>(answers ? stats_.delay_sum / static_cast<uint64_t>(answers) : 0),
         static_cast<unsigned long long>(stats_.delay_max), stats_.refused, stats_.unreadable, stats_.unexpected);
}

} // namespace carplay
