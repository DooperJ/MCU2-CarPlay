#pragma once

#include "common/bytes.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>

namespace carplay {

// Asks the phone for lost audio packets again (RTCP type 85, answered with type 86, as AirPlay speakers do) and
// writes down whether it answers. A TRIAL: what comes back is checked and counted, not played.
// As losses are rare, it first asks for packets that did arrive, so that every song gives a result.
class ResendRequests {
public:
    // from_data: send from the socket the audio comes to instead of the control socket
    using SendFn = std::function<bool(const uint8_t* data, size_t len, bool from_data)>;

    ResendRequests(int stream_type, uint16_t phone_port, Bytes key32, SendFn send);

    void on_packet(uint16_t seq, uint64_t now);                 // arrived in order
    void on_missing(uint16_t first, size_t count, uint64_t now);
    void on_late(uint16_t seq, uint64_t now);                   // on the audio port, behind its place
    void on_control(uint16_t from_port, const uint8_t* data, size_t len, uint64_t now);
    void finish();                                              // the summary, once

    static bool is_answer(const uint8_t* data, size_t len) { return len >= 4 && (data[1] & 0x7f) == 86; }

    struct Stats {
        int tests = 0, tests_answered = 0;
        int lost = 0, not_asked = 0, requests = 0;
        int recovered = 0, late_by_itself = 0, given_up = 0;
        int refused = 0, unreadable = 0, unexpected = 0;
        uint64_t delay_sum = 0, delay_max = 0; // first request to answer, tests included
    };
    const Stats& stats() const { return stats_; }

private:
    struct Pending {
        uint64_t since = 0, asked = 0;
        int times = 0, test = -1; // test: index of its way of asking
    };

    void request(uint16_t first, uint16_t count, int way);
    void tick(uint64_t now);
    void answered(std::map<uint16_t, Pending>::iterator it, uint64_t now, size_t len);
    bool readable(const uint8_t* rtp, size_t len) const;

    int type_;
    uint16_t phone_port_;
    Bytes key_;
    SendFn send_;
    std::map<uint16_t, Pending> pending_;
    Stats stats_;
    uint64_t packets_ = 0, next_test_ms_ = 0;
    int way_ = 0;
    int logged_control_ = 0, logged_recovered_ = 0;
    bool works_ = false, verdict_ = false, finished_ = false;
};

} // namespace carplay
