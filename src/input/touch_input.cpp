#include "input/touch_input.h"
#include "common/display_layout.h"
#include "common/log.h"
#include "input/three_finger_swipe.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace carplay {

namespace {
constexpr const char* kTag = "touch";
constexpr int kMaxSlots = 16;
constexpr int kDispW = 1920;
constexpr int kDispH = 1200;

struct Slot {
    int tracking_id = -1;
    int sx = 0;
    int sy = 0;
    bool active = false;
    bool captured = false; // true if touch-down landed inside active CarPlay card
    bool dirty = false;
    bool is_new = false;
    bool is_up = false;
};

int map_axis(int raw, int amin, int amax, int screen_max) {
    if (amax <= amin) return std::clamp(raw, 0, screen_max);
    long long num = static_cast<long long>(raw - amin) * screen_max;
    long long den = static_cast<long long>(amax - amin);
    return std::clamp(static_cast<int>(num / den), 0, screen_max);
}
} // namespace

TouchInput::TouchInput(std::string evdev_path, const EglRenderer& renderer, TouchCb on_touch, SwipeCb on_swipe)
    : evdev_path_(std::move(evdev_path)), renderer_(renderer), on_touch_(std::move(on_touch)),
      on_swipe_(std::move(on_swipe)) {}

TouchInput::~TouchInput() {
    stop();
}

bool TouchInput::start() {
    if (worker_.joinable()) return true;
    stop_.store(false);
    worker_ = std::thread(&TouchInput::run_loop, this);
    return true;
}

void TouchInput::stop() {
    stop_.store(true);
    if (worker_.joinable()) worker_.join();
}

void TouchInput::run_loop() {
    int fd = ::open(evdev_path_.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        LOGW(kTag, "cannot open %s (%s); touch input disabled",
             evdev_path_.c_str(), std::strerror(errno));
        return;
    }

    struct input_absinfo abs_x {}, abs_y {};
    ::ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &abs_x);
    ::ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &abs_y);
    LOGI(kTag, "passive touch opened %s (X=%d..%d Y=%d..%d, NO EVIOCGRAB)",
         evdev_path_.c_str(), abs_x.minimum, abs_x.maximum, abs_y.minimum, abs_y.maximum);

    Slot slots[kMaxSlots];
    int cur_slot = 0;
    bool was_visible = false;
    ThreeFingerSwipe swipe;
    std::vector<HidTouchContact> last_sent;

    while (!stop_.load()) {
        WindowLiveState ws = renderer_.live_state();
        if (was_visible && !ws.visible) {
            // Release any active CarPlay contacts when window auto-hides
            bool had_cap = false;
            for (int s = 0; s < kMaxSlots; ++s) {
                if (slots[s].captured) {
                    slots[s].captured = false;
                    had_cap = true;
                }
            }
            if (had_cap && on_touch_) {
                on_touch_({});
            }
        }
        was_visible = ws.visible;

        struct pollfd p { fd, POLLIN, 0 };
        int prc = ::poll(&p, 1, 50);
        if (prc <= 0) continue;

        struct input_event evs[64];
        for (;;) {
            ssize_t n = ::read(fd, evs, sizeof(evs));
            if (n <= 0) break;
            int cnt = static_cast<int>(n / static_cast<ssize_t>(sizeof(struct input_event)));
            for (int i = 0; i < cnt; ++i) {
                const auto& e = evs[i];
                if (e.type == EV_ABS) {
                    if (e.code == ABS_MT_SLOT) {
                        if (e.value >= 0 && e.value < kMaxSlots) cur_slot = e.value;
                    } else if (e.code == ABS_MT_TRACKING_ID) {
                        if (e.value >= 0) {
                            slots[cur_slot].tracking_id = e.value;
                            slots[cur_slot].active = true;
                            slots[cur_slot].captured = false;
                            slots[cur_slot].is_new = true;
                            slots[cur_slot].dirty = true;
                        } else {
                            if (slots[cur_slot].active) slots[cur_slot].is_up = true;
                            slots[cur_slot].tracking_id = -1;
                            slots[cur_slot].active = false;
                            slots[cur_slot].dirty = true;
                        }
                    } else if (e.code == ABS_MT_POSITION_X) {
                        slots[cur_slot].sx = map_axis(e.value, abs_x.minimum, abs_x.maximum, kDispW - 1);
                        slots[cur_slot].dirty = true;
                    } else if (e.code == ABS_MT_POSITION_Y) {
                        slots[cur_slot].sy = map_axis(e.value, abs_y.minimum, abs_y.maximum, kDispH - 1);
                        slots[cur_slot].dirty = true;
                    }
                } else if (e.type == EV_SYN && e.code == SYN_REPORT) {
                    ws = renderer_.live_state();
                    bool emit = false;
                    bool released_slots[kMaxSlots] = {false};
                    for (int s = 0; s < kMaxSlots; ++s) {
                        if (!slots[s].dirty) continue;
                        if (slots[s].is_new && slots[s].active) {
                            bool in = ws.visible && ws.rect.w > 0 && ws.rect.h > 0 &&
                                      slots[s].sx >= ws.rect.x && slots[s].sx < ws.rect.x + ws.rect.w &&
                                      slots[s].sy >= ws.rect.y && slots[s].sy < ws.rect.y + ws.rect.h;
                            // Do NOT capture touches landing inside any partial occlusion popup (App Launcher, HVAC, etc.)
                            if (in) {
                                for (const auto& occ : ws.occlusions) {
                                    if (slots[s].sx >= occ.x && slots[s].sx < occ.x + occ.w &&
                                        slots[s].sy >= occ.y && slots[s].sy < occ.y + occ.h) {
                                        in = false;
                                        break;
                                    }
                                }
                            }
                            slots[s].captured = in;
                            if (in) emit = true;
                        } else if (slots[s].is_up) {
                            if (slots[s].captured) {
                                emit = true;
                                released_slots[s] = true;
                            }
                            slots[s].captured = false;
                        } else if (slots[s].active && slots[s].captured) {
                            emit = true;
                        }
                        slots[s].dirty = false;
                        slots[s].is_new = false;
                        slots[s].is_up = false;
                    }

                    if (swipes_.load() || swipe.active()) {
                        ThreeFingerSwipe::Fingers f{};
                        static_assert(kMaxSlots == ThreeFingerSwipe::kSlots, "");
                        for (int s = 0; s < kMaxSlots; ++s) {
                            f[s] = {slots[s].active && slots[s].captured, slots[s].sx, slots[s].sy};
                        }
                        const bool was_active = swipe.active();
                        const ThreeFingerSwipe::Result res = swipe.update(f);
                        if (swipe.active() && !was_active && on_touch_) {
                            // The phone already has the first two. Lifted where they are, they could count
                            // as a tap, so they leave their button first.
                            const int h = view_area_size(ws.active_view_area).h;
                            for (HidTouchContact& c : last_sent) c.y = static_cast<uint16_t>(c.y < h / 2 ? h - 1 : 0);
                            if (!last_sent.empty()) on_touch_(last_sent);
                            for (HidTouchContact& c : last_sent) c.down = false;
                            if (!last_sent.empty()) on_touch_(last_sent);
                            last_sent.clear();
                        }
                        if (res != ThreeFingerSwipe::Result::None && on_swipe_) {
                            on_swipe_(res == ThreeFingerSwipe::Result::Left);
                        }
                        if (swipe.active() || was_active) emit = false;
                    }

                    if (emit && on_touch_ && ws.rect.w > 0 && ws.rect.h > 0) {
                        const PixelSize va = view_area_size(ws.active_view_area);
                        std::vector<HidTouchContact> contacts;
                        for (int s = 0; s < kMaxSlots && contacts.size() < 2; ++s) {
                            bool is_down = slots[s].active && slots[s].captured;
                            if (!is_down && !released_slots[s]) continue;
                            double nx = static_cast<double>(slots[s].sx - ws.rect.x) / ws.rect.w;
                            double ny = static_cast<double>(slots[s].sy - ws.rect.y) / ws.rect.h;
                            nx = std::clamp(nx, 0.0, 1.0);
                            ny = std::clamp(ny, 0.0, 1.0);
                            HidTouchContact c;
                            c.slot = static_cast<uint8_t>(contacts.size());
                            c.x = static_cast<uint16_t>(nx * va.w);
                            c.y = static_cast<uint16_t>(ny * va.h);
                            c.down = is_down;
                            contacts.push_back(c);
                        }
                        on_touch_(contacts);
                        last_sent.clear();
                        for (const HidTouchContact& c : contacts) if (c.down) last_sent.push_back(c);
                    }
                }
            }
        }
    }

    ::close(fd);
}

} // namespace carplay
