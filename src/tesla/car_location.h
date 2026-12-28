#pragma once

#include "apple/iap2_location.h"

#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>

namespace carplay {

// Makes sense of one reading of the car's values, see read_car() for the format.
class CarLocationParser {
public:
    CarMotion parse(const std::string& raw, uint64_t now);

private:
    double stamp_ = 0;       // of the satellite fix read last
    uint64_t stamp_since_ = 0; // when it was new; 0 = it has not moved yet, so it may be an old one
};

// The car's own position and speed for the phone. Reads them once a second while somebody asks,
// sleeps otherwise.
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
    CarMotion last_;
    std::thread worker_;
};

} // namespace carplay
