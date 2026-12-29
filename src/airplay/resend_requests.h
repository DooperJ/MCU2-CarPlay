#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>

namespace carplay {

// Asks the phone for lost audio packets again: RTCP type 85 to the control port it named, as AirPlay speakers
// do. Its answer is type 86: 4 bytes, then the packet as it was. In the car 119 of 120 came back, after 134 ms
// at most. In calls the phone names no such port.
class ResendRequests {
public:
    using SendFn = std::function<bool(const uint8_t* data, size_t len)>;

    explicit ResendRequests(SendFn send) : send_(std::move(send)) {} // empty: only counts

    void missing(uint16_t first, size_t count, uint64_t now);
    void arrived(uint16_t seq, uint64_t now); // whichever way it came
    void tick(uint64_t now);                  // asks once more for what has not come

    static bool is_answer(const uint8_t* data, size_t len) { return len >= 4 && (data[1] & 0x7f) == 86; }

    struct Stats {
        uint64_t lost = 0, came_back = 0, gave_up = 0, not_asked = 0, requests = 0;
        uint64_t slowest_ms = 0, sum_ms = 0;
    };
    const Stats& stats() const { return stats_; }

private:
    struct Pending {
        uint64_t since = 0, asked = 0;
        int times = 0;
    };
    void request(uint16_t first, uint16_t count);

    SendFn send_;
    std::map<uint16_t, Pending> pending_;
    Stats stats_;
};

} // namespace carplay
