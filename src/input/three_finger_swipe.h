#pragma once

#include <array>
#include <cstdlib>

namespace carplay {

// Three fingers moved sideways together. CarPlay itself knows at most two, so from the third finger on
// the touch is ours until all of them are lifted.
class ThreeFingerSwipe {
public:
    static constexpr int kSlots = 16;
    static constexpr int kDistance = 180; // px on the 1920 px wide screen, average of the three

    struct Finger {
        bool down = false;
        int x = 0, y = 0;
    };
    using Fingers = std::array<Finger, kSlots>;

    enum class Result { None, Left, Right };

    // Call for every touch report. True from the third finger until the last one is gone.
    bool active() const { return active_; }

    Result update(const Fingers& f) {
        int down = 0;
        for (const Finger& x : f) down += x.down ? 1 : 0;
        if (down == 0) {
            active_ = done_ = false;
            return Result::None;
        }
        if (!active_) {
            if (down < 3) return Result::None;
            active_ = true;
            start_ = f;
        }
        if (done_ || down != 3) { // a fourth finger or one lifted too early: not this gesture
            done_ = true;
            return Result::None;
        }
        int dx = 0, dy = 0;
        for (int i = 0; i < kSlots; ++i) {
            if (f[i].down != start_[i].down) {
                done_ = true;
                return Result::None;
            }
            if (!f[i].down) continue;
            dx += f[i].x - start_[i].x;
            dy += f[i].y - start_[i].y;
        }
        dx /= 3;
        dy /= 3;
        if (std::abs(dx) < kDistance || std::abs(dy) * 2 > std::abs(dx)) return Result::None;
        done_ = true;
        return dx < 0 ? Result::Left : Result::Right;
    }

private:
    Fingers start_{};
    bool active_ = false;
    bool done_ = false; // recognized, or it cannot become one any more
};

} // namespace carplay
