#pragma once

#include "apple/iap2_location.h"

#include <condition_variable>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace carplay {

// Wheel speed and gear, from "name=value" lines as the car's `lv` printed the values.
CarMotion parse_car_speed(const std::string& raw, uint64_t now);

// The car's own position and speed for the phone. Follows them while somebody asks, sleeps
// otherwise.
class CarLocation {
public:
    ~CarLocation() { stop(); }

    static bool available(); // is this the car?
    void start();
    void stop();
    bool latest(CarMotion& out); // any thread, returns at once

private:
    void run();

    std::mutex mu_;
    std::condition_variable cv_;
    bool stop_ = false;
    uint64_t asked_ms_ = 0;
    CarMotion speed_; // without a position
    std::optional<CarMotion::Fix> fix_;
    uint64_t fix_at_ms_ = 0; // when it came in
    std::thread worker_;
};

} // namespace carplay
