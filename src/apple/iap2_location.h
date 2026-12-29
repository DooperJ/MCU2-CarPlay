#pragma once

#include "apple/iap2_link.h"

#include <cmath>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace carplay {

// What the car knows about where it is and how it moves. NAN and 0 mean "not known": such a value is
// left out rather than sent as zero, which the phone would take for a real one (north, standing still).
struct CarMotion {
    struct Fix {
        uint64_t utc_ms = 0;
        double latitude = NAN, longitude = NAN; // WGS-84
        double altitude_m = NAN, hdop = NAN;
        double speed_mps = NAN, course_deg = NAN; // by satellite; course over true north
        int satellites = 0;
        bool estimated = false; // from wheels and gyroscope, without satellites
    };
    std::optional<Fix> fix;
    double wheel_speed_mps = NAN;
    char gear = 0; // P R N D
    uint64_t at_ms = 0; // when it was read, now_ms()
};

// Asked while the phone wants to know, never otherwise. False: nothing recent.
using CarMotionSource = std::function<bool(CarMotion&)>;

constexpr uint16_t kMsgStartLocation = 0xfffa;
constexpr uint16_t kMsgLocation = 0xfffb;
constexpr uint16_t kMsgStopLocation = 0xfffc;

// Group 22 of the identification: position as $GPGGA and $GPRMC, wheel speed and gear as $PASCD.
Iap2Builder iap2_location_component();

std::string nmea_gga(const CarMotion::Fix& fix);
std::string nmea_rmc(const CarMotion::Fix& fix);
std::string nmea_wheel_speed(const CarMotion& m);

// Which of those the phone has asked for on one iAP2 link, and when the next is due.
class LocationReporter {
public:
    void start(const Bytes& payload); // 0xfffa
    void stop();
    bool active() const { return gga_.on || rmc_.on || speed_.on; }

    std::vector<Iap2Frame> poll(const CarMotionSource& read, uint64_t now);

private:
    struct Sentence {
        bool on = false;
        uint64_t interval_ms = 1000, next_ms = 0;
        uint64_t last = 0; // time stamp of the value sent last
        bool due(uint64_t now, uint64_t stamp) const { return on && now >= next_ms && stamp > last; }
        void sent(uint64_t now, uint64_t stamp) { next_ms = now + interval_ms, last = stamp; }
    };
    Sentence gga_, rmc_, speed_;
    uint64_t next_read_ms_ = 0;
    uint64_t last_fix_ms_ = 0; // when a new one was sent
    int had_fix_ = -1;
    bool had_speed_ = false;
};

} // namespace carplay
