#include "tesla/car_location.h"
#include "common/exec.h"
#include "common/log.h"
#include "tesla/data_value.h"
#include "tesla/gps_feed.h"

#include <algorithm>
#include <cstdlib>
#include <poll.h>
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

std::string read_car() {
    return run_output("timeout 3 sh -c 'for v in VAPI_vehicleSpeed VAPI_shiftState; do "
                      "echo \"$v=$(/usr/local/bin/lv $v)\"; done' 2>/dev/null");
}
} // namespace

CarMotion parse_car_speed(const std::string& raw, uint64_t now) {
    CarMotion m;
    m.at_ms = now;
    const std::string gear = data_value(raw, "VAPI_shiftState");
    if (gear == "P" || gear == "R" || gear == "N" || gear == "D") m.gear = gear[0];
    // Miles per hour whatever the display shows.
    const double mph = std::fabs(number(raw, "VAPI_vehicleSpeed"));
    if (mph <= 250) m.wheel_speed_mps = mph * kMphToMps;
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
    const bool speed = speed_.at_ms != 0 && now - speed_.at_ms <= kFreshMs;
    const bool fix = fix_ && now - fix_at_ms_ <= kFreshMs;
    if (!speed && !fix) return false;
    out = speed ? speed_ : CarMotion{};
    if (fix) out.fix = fix_;
    return true;
}

void CarLocation::run() {
    GpsFeed feed;
    GpsSentences sentences;
    std::unique_lock<std::mutex> lk(mu_);
    while (!stop_) {
        const uint64_t begin = now_ms();
        if (asked_ms_ == 0 || begin - asked_ms_ >= kWantedMs) {
            feed.close();
            fix_.reset();
            sentences = {};
            cv_.wait(lk, [&] { return stop_ || (asked_ms_ != 0 && now_ms() - asked_ms_ < kWantedMs); });
            if (!stop_) {
                lk.unlock();
                feed.open(); // without it there is still the speed
                lk.lock();
            }
            continue;
        }
        lk.unlock();
        const CarMotion speed = parse_car_speed(read_car(), now_ms());
        lk.lock();
        speed_ = speed;

        // The position, as it comes in, until the next look at the speed.
        for (uint64_t now = now_ms(); !stop_ && now < begin + 1000; now = now_ms()) {
            lk.unlock();
            // Short, so that stop() need not wait long.
            pollfd p{feed.fd(), POLLIN, 0}; // poll() skips -1
            ::poll(&p, 1, static_cast<int>(std::min<uint64_t>(200, begin + 1000 - now)));
            bool heard = false;
            for (std::string text; feed.receive(text);) heard = sentences.feed(text) || heard;
            lk.lock();
            if (heard) fix_at_ms_ = now_ms();
            fix_ = sentences.fix();
        }
    }
}

} // namespace carplay
