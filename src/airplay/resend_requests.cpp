#include "airplay/resend_requests.h"
#include "common/bytes.h"

#include <algorithm>

namespace carplay {

namespace {
constexpr size_t kMaxPending = 256; // 5 s of music: more than the player waits for
constexpr int kMaxTimes = 5;
constexpr uint64_t kAskAgainMs = 150;
} // namespace

void ResendRequests::request(uint16_t first, uint16_t count) {
    uint8_t p[8] = {0x80, 0xd5, 0, 1};
    write_u16_be(p + 4, first);
    write_u16_be(p + 6, count);
    ++stats_.requests;
    send_(p, sizeof(p)); // not sent: asked again soon
}

void ResendRequests::missing(uint16_t first, size_t count, uint64_t now) {
    stats_.lost += count;
    if (!send_ || pending_.size() + count > kMaxPending) {
        stats_.not_asked += count;
        return;
    }
    for (size_t i = 0; i < count; ++i) pending_[static_cast<uint16_t>(first + i)] = {now, now, 1};
    request(first, static_cast<uint16_t>(count));
}

void ResendRequests::arrived(uint16_t seq, uint64_t now) {
    const auto it = pending_.find(seq);
    if (it == pending_.end()) return;
    const uint64_t ms = now - it->second.since;
    ++stats_.came_back;
    stats_.sum_ms += ms;
    stats_.slowest_ms = std::max(stats_.slowest_ms, ms);
    pending_.erase(it);
}

void ResendRequests::tick(uint64_t now) {
    uint16_t first = 0, count = 0; // neighbours go into one request
    const auto flush = [&] {
        if (count > 0) request(first, count);
        count = 0;
    };
    for (auto it = pending_.begin(); it != pending_.end();) {
        Pending& p = it->second;
        if (now - p.asked < kAskAgainMs) {
            ++it;
            continue;
        }
        if (p.times == kMaxTimes) {
            ++stats_.gave_up;
            it = pending_.erase(it);
            continue;
        }
        ++p.times;
        p.asked = now;
        if (count > 0 && it->first != static_cast<uint16_t>(first + count)) flush();
        if (count++ == 0) first = it->first;
        ++it;
    }
    flush();
}

} // namespace carplay
