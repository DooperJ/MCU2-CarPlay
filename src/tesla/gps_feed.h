#pragma once

#include "apple/iap2_location.h"

#include <optional>
#include <string>

namespace carplay {

// Puts the car's NMEA sentences together: GGA and RMC of the same second make one fix.
class GpsSentences {
public:
    // True: the fix is new. Sentences that are damaged or of another kind are ignored.
    bool feed(const std::string& line);
    const std::optional<CarMotion::Fix>& fix() const { return fix_; } // none: the car says it has no position

private:
    std::string rmc_time_;
    CarMotion::Fix rmc_; // of that time, waiting for its GGA
    std::optional<CarMotion::Fix> fix_;
};

// The satellite receiver sits in the Autopilot computer, which sends its NMEA output (WGS-84) to the
// factory's QtCarGpsManager once a second, as unicast UDP. Opening that port as well would take the
// packets away from it, so this listens to copies at the network card. The car's data values are no
// source: `lv` prints <redacted> for every position.
class GpsFeed {
public:
    ~GpsFeed() { close(); }

    bool open();
    void close();
    int fd() const { return sock_; } // -1: closed
    bool receive(std::string& text); // false: nothing waiting

private:
    int sock_ = -1;
};

// The text of a UDP packet that starts with its IPv4 header, empty if it is cut short.
std::string gps_packet_text(const uint8_t* ip, size_t len);

} // namespace carplay
