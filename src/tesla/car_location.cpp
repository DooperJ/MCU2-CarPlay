#include "tesla/car_location.h"
#include "common/exec.h"
#include "common/log.h"
#include "tesla/data_value.h"

#include <chrono>
#include <cstdlib>
#include <unistd.h>

namespace carplay {

namespace {
constexpr uint64_t kWantedMs = 3000; // keep reading for so long after the last question
constexpr uint64_t kFreshMs = 3000;  // a value older than this says nothing about now
constexpr double kMphToMps = 0.44704;

double number(const std::string& raw, const char* name) {
    const std::string v = data_value(raw, name);
    char* end = nullptr;
    const double d = std::strtod(v.c_str(), &end);
    return end == v.c_str() ? NAN : d;
}

// The time stamp is read again after the position: if it moved, the two halves of the position may
// belong to different fixes. One time limit for all, to start as few processes as possible.
std::string read_car() {
    return run_output(
        "timeout 3 sh -c 'r() { for v; do echo \"$v=$(/usr/local/bin/lv $v)\"; done; }; "
        "r LOC_geoTimestamp LOC_geoValidFix LOC_geoLat LOC_geoLon; "
        "echo \"again=$(/usr/local/bin/lv LOC_geoTimestamp)\"; "
        "r VAPI_vehicleSpeed VAPI_shiftState LOC_geoSpd LOC_geoHdg LOC_geoUsingTrueHeading LOC_geoElv LOC_geoHDOP "
        "LOC_geoSatellitesInUse' 2>/dev/null");
}
} // namespace

CarMotion CarLocationParser::parse(const std::string& raw, uint64_t now) {
    CarMotion m;
    m.at_ms = now;
    const std::string gear = data_value(raw, "VAPI_shiftState");
    if (gear == "P" || gear == "R" || gear == "N" || gear == "D") m.gear = gear[0];
    // Miles per hour whatever the display shows.
    const double mph = std::fabs(number(raw, "VAPI_vehicleSpeed"));
    if (mph <= 250) m.wheel_speed_mps = mph * kMphToMps;

    // The car's clock may be wrong, so a fix counts as current because its time stamp moves on.
    const double stamp = number(raw, "LOC_geoTimestamp");
    if (!(stamp > 1.7e9 && stamp < 4.2e9)) return m;
    if (stamp != stamp_) {
        stamp_since_ = stamp > stamp_ && stamp_ > 0 ? now : 0;
        stamp_ = stamp;
    }
    if (stamp_since_ == 0 || now - stamp_since_ > kFreshMs) return m;
    if (data_value(raw, "LOC_geoValidFix") != "true" || number(raw, "again") != stamp) return m;

    CarMotion::Fix f;
    f.utc_ms = static_cast<uint64_t>(stamp * 1000);
    f.latitude = number(raw, "LOC_geoLat");
    f.longitude = number(raw, "LOC_geoLon");
    if (!(std::fabs(f.latitude) <= 90 && std::fabs(f.longitude) <= 180) || (f.latitude == 0 && f.longitude == 0)) return m;
    f.altitude_m = number(raw, "LOC_geoElv");
    f.hdop = number(raw, "LOC_geoHDOP");
    const double satellites = number(raw, "LOC_geoSatellitesInUse");
    if (satellites >= 1 && satellites < 100) f.satellites = static_cast<int>(satellites);
    f.speed_mps = number(raw, "LOC_geoSpd");
    // Standing still, the direction by satellite is noise.
    if (f.speed_mps >= 0.5 && data_value(raw, "LOC_geoUsingTrueHeading") == "true") f.course_deg = number(raw, "LOC_geoHdg");
    m.fix = f;
    return m;
}

bool CarLocation::available() {
    return ::access("/usr/local/bin/lv", X_OK) == 0;
}

void CarLocation::start() {
    if (!worker_.joinable()) worker_ = std::thread(&CarLocation::run, this);
}

void CarLocation::stop() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        stop_ = true;
    }
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
}

bool CarLocation::latest(CarMotion& out) {
    const uint64_t now = now_ms();
    std::lock_guard<std::mutex> lk(mu_);
    if (now - asked_ms_ >= kWantedMs) cv_.notify_all();
    asked_ms_ = now;
    if (last_.at_ms == 0 || now - last_.at_ms > kFreshMs) return false;
    out = last_;
    return true;
}

void CarLocation::run() {
    CarLocationParser parser;
    std::unique_lock<std::mutex> lk(mu_);
    while (!stop_) {
        const uint64_t begin = now_ms();
        if (asked_ms_ == 0 || begin - asked_ms_ >= kWantedMs) {
            cv_.wait(lk, [&] { return stop_ || (asked_ms_ != 0 && now_ms() - asked_ms_ < kWantedMs); });
            parser = {};
            continue;
        }
        lk.unlock();
        const std::string raw = read_car();
        const CarMotion m = parser.parse(raw, now_ms());
        lk.lock();
        last_ = m;
        cv_.wait_until(lk, std::chrono::steady_clock::now() +
                               std::chrono::milliseconds(1000 - std::min<uint64_t>(900, now_ms() - begin)),
                       [&] { return stop_; });
    }
}

} // namespace carplay
