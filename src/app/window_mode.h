#pragma once

#include <cstdint>
#include <functional>

namespace carplay {

// Card or full screen. QtCar takes an app out of full screen as soon as the car leaves P, unless the
// app is locked to it, and a locked app cannot become a card. So there are two apps: the visible
// tesla.carplay (card) and the hidden, locked tesla.carplayfull. This class decides when to ask QtCar
// for the other one. No I/O and no threads of its own: everything happens on the render thread.
class WindowMode {
public:
    struct Hooks {
        std::function<void(bool full)> start_app;    // ask QtCar to show that app instead
        std::function<void(bool full)> user_changed; // the user left full screen with the menu icon
        std::function<void()> failed;                // QtCar did not open the other app
    };
    explicit WindowMode(Hooks hooks) : hooks_(std::move(hooks)) {}

    // The mode from the settings. Before the first window it only gets remembered.
    void want(bool full, uint64_t now) {
        full_ = full;
        if (open_ && is_full_ != full) request(now);
    }

    void opened(bool full, uint64_t now) {
        open_ = true;
        is_full_ = full;
        if (pending_) {
            if (full == target_) pending_ = false;
            return;
        }
        if (full || !full_) return;
        // The icon opened the card although full screen is set. Right out of full screen that is the
        // user's way back to the card; otherwise it is just the way in.
        if (full_seen_ && now - full_seen_ < kLeaveMs) {
            full_ = false;
            hooks_.user_changed(false);
        } else {
            request(now);
        }
    }

    void closed() { open_ = false; }

    // Called all the time while a window is on screen.
    void visible(bool full, uint64_t now) {
        if (full) full_seen_ = now;
    }

    void tick(uint64_t now) {
        if (!pending_ || now - asked_ < kSwitchTimeoutMs) return;
        pending_ = false;
        hooks_.failed();
    }

    bool switching() const { return pending_; }
    bool target() const { return pending_ ? target_ : is_full_; }

    static constexpr uint64_t kLeaveMs = 2000;
    static constexpr uint64_t kSwitchTimeoutMs = 5000;

private:
    void request(uint64_t now) {
        target_ = full_;
        pending_ = true;
        asked_ = now;
        hooks_.start_app(target_);
    }

    Hooks hooks_;
    bool full_ = false;    // wanted
    bool open_ = false;
    bool is_full_ = false; // the window that is, or was last, open
    bool pending_ = false;
    bool target_ = false;
    uint64_t asked_ = 0;
    uint64_t full_seen_ = 0;
};

} // namespace carplay
