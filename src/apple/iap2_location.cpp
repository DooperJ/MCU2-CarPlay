#include "apple/iap2_location.h"
#include "common/log.h"

#include <algorithm>
#include <cstdio>
#include <ctime>

namespace carplay {

namespace {
constexpr const char* kTag = "location"; // positions themselves are never logged

constexpr uint16_t kComponentId = 43; // of our own choice, unlike those of the other components
constexpr uint64_t kReadMs = 200;     // how often to look for a new value
constexpr uint64_t kLostMs = 4000;    // no new position for so long: only worth a line in the log

template <typename... Args>
std::string print(const char* format, Args... args) {
    char buf[96];
    const int n = std::snprintf(buf, sizeof(buf), format, args...);
    return std::string(buf, static_cast<size_t>(std::clamp(n, 0, static_cast<int>(sizeof(buf)) - 1)));
}

std::string sentence(const std::string& body) {
    unsigned sum = 0;
    for (const unsigned char c : body) sum ^= c;
    return "$" + body + print("*%02X\r\n", sum);
}

std::string coordinate(double degrees, int width, char positive, char negative) {
    // Rounded first, so that 59.999999 minutes become the next degree.
    const long units = std::lround(std::fabs(degrees) * 60 * 100000);
    return print("%0*ld%02ld.%05ld,%c", width, units / 6000000, units / 100000 % 60, units % 100000,
                 degrees < 0 ? negative : positive);
}

std::string position(const CarMotion::Fix& f) {
    return coordinate(f.latitude, 2, 'N', 'S') + "," + coordinate(f.longitude, 3, 'E', 'W');
}

std::string number(const char* format, double v, double low, double high) {
    return v >= low && v <= high ? print(format, v) : ""; // NAN is neither
}

std::tm utc(const CarMotion::Fix& f) {
    const std::time_t t = static_cast<std::time_t>(f.utc_ms / 1000);
    std::tm out{};
    ::gmtime_r(&t, &out);
    return out;
}

std::string time_of_day(const CarMotion::Fix& f) {
    const std::tm t = utc(f);
    return print("%02d%02d%02d.%02d", t.tm_hour, t.tm_min, t.tm_sec, static_cast<int>(f.utc_ms % 1000 / 10));
}
} // namespace

Iap2Builder iap2_location_component() {
    Iap2Builder b;
    b.add_u16(0, kComponentId).add_string(1, "Location").add_void(17).add_void(18).add_void(20);
    return b;
}

std::string nmea_gga(const CarMotion::Fix& f) {
    return sentence("GPGGA," + time_of_day(f) + "," + position(f) + (f.estimated ? ",6," : ",1,") +
                    (f.satellites > 0 && f.satellites < 100 ? print("%02d", f.satellites) : "") + "," +
                    number("%.1f", f.hdop, 0.05, 99) + "," + number("%.1f", f.altitude_m, -1000, 20000) + ",M,,M,,");
}

std::string nmea_rmc(const CarMotion::Fix& f) {
    const std::tm t = utc(f);
    const double course = f.course_deg >= 359.95 && f.course_deg <= 360 ? 0 : f.course_deg;
    return sentence("GPRMC," + time_of_day(f) + ",A," + position(f) + "," +
                    number("%.2f", f.speed_mps * 3600 / 1852, 0, 1000) + "," + number("%.1f", course, 0, 360) + "," +
                    print("%02d%02d%02d", t.tm_mday, t.tm_mon + 1, t.tm_year % 100) + (f.estimated ? ",,,E" : ",,,A"));
}

std::string nmea_wheel_speed(const CarMotion& m) {
    // Seconds since some start, C, gear, 0, number of samples, then offset and m/s of each.
    return sentence(print("PASCD,%.3f,C,%c,0,1,0.00,%.3f", static_cast<double>(m.at_ms) / 1000, m.gear, m.wheel_speed_mps));
}

void LocationReporter::start(const Bytes& payload) {
    *this = {};
    for (const Iap2Param& p : iap2_parse_params(payload)) {
        // 1, 2 and 4 select a sentence, the same with the top bit set gives its interval.
        for (const auto& [id, s] : {std::pair{1, &gga_}, std::pair{2, &rmc_}, std::pair{4, &speed_}}) {
            if (p.id == id) s->on = true;
            else if (p.id == (0x8000 | id) && p.payload.size() == 4) {
                s->interval_ms = std::max<uint64_t>(1000, read_u32_be(p.payload.data()));
            }
        }
    }
    LOGI(kTag, "the phone asks for: position=%d/%d wheel speed=%d", gga_.on, rmc_.on, speed_.on);
}

void LocationReporter::stop() {
    if (active()) LOGI(kTag, "the phone needs it no longer");
    *this = {};
}

std::vector<Iap2Frame> LocationReporter::poll(const CarMotionSource& read, uint64_t now) {
    std::vector<Iap2Frame> out;
    if (!active() || now < next_read_ms_) return out;
    next_read_ms_ = now + kReadMs;
    if (last_fix_ms_ == 0) last_fix_ms_ = now;

    const auto add = [&](Sentence& s, uint64_t stamp, const std::string& text) {
        out.push_back(Iap2Builder().add_string(0, text).build(kMsgLocation));
        s.sent(now, stamp);
    };
    CarMotion m;
    if (read(m)) {
        if (m.fix) {
            if (gga_.due(now, m.fix->utc_ms)) add(gga_, m.fix->utc_ms, nmea_gga(*m.fix));
            if (rmc_.due(now, m.fix->utc_ms)) add(rmc_, m.fix->utc_ms, nmea_rmc(*m.fix));
            if (!out.empty()) last_fix_ms_ = now;
        }
        if (m.gear && m.wheel_speed_mps >= 0 && speed_.due(now, m.at_ms)) {
            add(speed_, m.at_ms, nmea_wheel_speed(m));
            if (!had_speed_) LOGI(kTag, "sending the wheel speed");
            had_speed_ = true;
        }
    }
    if (gga_.on || rmc_.on) {
        const uint64_t slowest = std::max(gga_.on ? gga_.interval_ms : 0, rmc_.on ? rmc_.interval_ms : 0);
        const int has_fix = last_fix_ms_ == now && !out.empty() ? 1 : now >= last_fix_ms_ + slowest + kLostMs ? 0 : had_fix_;
        if (has_fix != had_fix_) LOGI(kTag, has_fix ? "sending the car's position" : "the car has no position");
        had_fix_ = has_fix;
    }
    return out;
}

} // namespace carplay
