#pragma once

#include "airplay/hid.h"
#include "video/egl_renderer.h"

#include <atomic>
#include <functional>
#include <string>
#include <thread>
#include <vector>

namespace carplay {

// Passive Mode 2 touch reader (/dev/input/event1, NO EVIOCGRAB).
class TouchInput {
public:
    using TouchCb = std::function<void(const std::vector<HidTouchContact>&)>;

    using SwipeCb = std::function<void(bool left)>; // three fingers

    TouchInput(std::string evdev_path, const EglRenderer& renderer, TouchCb on_touch, SwipeCb on_swipe = nullptr);
    ~TouchInput();

    bool start();
    void stop();
    // Thread-safe. Off: three fingers are nothing special.
    void set_swipes(bool on) { swipes_.store(on); }

private:
    void run_loop();

    std::string evdev_path_;
    const EglRenderer& renderer_;
    TouchCb on_touch_;
    SwipeCb on_swipe_;
    std::atomic<bool> swipes_{false};
    std::atomic<bool> stop_{false};
    std::thread worker_;
};

} // namespace carplay
