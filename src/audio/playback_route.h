#pragma once

#include <functional>
#include <string>
#include <utility>

namespace carplay {

enum class AudioMode { Media1, Media0 };

// Owned by the playback thread. QtCar selects chromium-app for the media card.
class PlaybackRoute {
public:
    using Stream = std::function<bool(const char* scope, const char* cmd)>;

    PlaybackRoute(AudioMode mode, Stream stream) : mode_(mode), stream_(std::move(stream)) {}

    std::string select_device(bool bridge_up) {
        if (mode_ == AudioMode::Media1 && bridge_up) {
            release();
            return "app_out_media1";
        }
        if (owner_ == Owner::Idle) {
            owner_ = request_route() ? Owner::CarPlay : Owner::QtCar;
        }
        // Some Model Y firmware has no AudiodService. Leave QtCar's media source enabled
        // and feed its shared PCM instead of writing to a muted chromium1 loop.
        if (mode_ == AudioMode::Media1 && owner_ == Owner::CarPlay) return "media1_out_loop";
        return "app_out_media";
    }

    bool shared() const { return owner_ == Owner::QtCar; }

    void release() {
        if (std::exchange(owner_, Owner::Idle) == Owner::CarPlay) {
            stream_("audio-manager", mode_ == AudioMode::Media1 ? "disable chromium1" : "disable teslabeats");
        }
        if (std::exchange(restore_chromium_, false)) {
            stream_("master-source-controller", "enable chromium-app cabin");
        }
    }

private:
    bool request_route() {
        if (mode_ == AudioMode::Media1) return stream_("audio-manager", "enable chromium1 cabin");
        if (!stream_("master-source-controller", "disable chromium-app")) return false;
        restore_chromium_ = true;
        if (stream_("audio-manager", "enable teslabeats cabin")) return true;
        // Roll back immediately. If the service went away, try once more on release.
        restore_chromium_ = !stream_("master-source-controller", "enable chromium-app cabin");
        return false;
    }

    enum class Owner { Idle, QtCar, CarPlay };
    const AudioMode mode_;
    const Stream stream_;
    Owner owner_ = Owner::Idle;
    bool restore_chromium_ = false;
};

} // namespace carplay
