#include "audio/playback_route.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace carplay;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            std::exit(1);                                                        \
        }                                                                        \
    } while (0)

int main() {
    std::vector<std::string> calls;
    bool available = false;
    auto stream = [&](const char* scope, const char* cmd) {
        calls.push_back(std::string(scope) + ":" + cmd);
        return available;
    };

    // Model Y, issue #4: no AudiodService. Reopening ALSA must not keep calling D-Bus.
    PlaybackRoute media1(AudioMode::Media1, stream);
    CHECK(media1.select_device(false) == "app_out_media");
    CHECK(media1.shared());
    CHECK(media1.select_device(false) == "app_out_media");
    CHECK(media1.select_device(true) == "app_out_media1");
    CHECK(!media1.shared());
    media1.release();
    CHECK(calls == std::vector<std::string>{"audio-manager:enable chromium1 cabin"});

    // On the next playback the original service can be back.
    calls.clear();
    available = true;
    CHECK(media1.select_device(true) == "app_out_media1");
    CHECK(calls.empty());
    CHECK(media1.select_device(false) == "media1_out_loop");
    CHECK(!media1.shared());
    CHECK(media1.select_device(false) == "media1_out_loop");
    CHECK(media1.select_device(true) == "app_out_media1");
    media1.release();
    CHECK((calls == std::vector<std::string>{"audio-manager:enable chromium1 cabin",
                                              "audio-manager:disable chromium1"}));

    calls.clear();
    PlaybackRoute media0(AudioMode::Media0, stream);
    CHECK(media0.select_device(false) == "app_out_media");
    CHECK(!media0.shared());
    media0.release();
    CHECK((calls == std::vector<std::string>{"master-source-controller:disable chromium-app",
                                              "audio-manager:enable teslabeats cabin",
                                              "audio-manager:disable teslabeats",
                                              "master-source-controller:enable chromium-app cabin"}));
    calls.clear();
    available = false;
    CHECK(media0.select_device(false) == "app_out_media");
    CHECK(media0.shared());
    media0.release();
    CHECK(calls == std::vector<std::string>{"master-source-controller:disable chromium-app"});

    calls.clear();
    PlaybackRoute partial(AudioMode::Media0, [&](const char* scope, const char* cmd) {
        calls.emplace_back(cmd);
        return std::string(scope) != "audio-manager";
    });
    CHECK(partial.select_device(false) == "app_out_media");
    CHECK(partial.shared());
    partial.release();
    CHECK((calls == std::vector<std::string>{"disable chromium-app", "enable teslabeats cabin",
                                              "enable chromium-app cabin"}));

    calls.clear();
    PlaybackRoute interrupted(AudioMode::Media0, [&](const char*, const char* cmd) {
        calls.emplace_back(cmd);
        return calls.size() == 1 || calls.size() == 4;
    });
    CHECK(interrupted.select_device(false) == "app_out_media");
    interrupted.release();
    interrupted.release();
    CHECK((calls == std::vector<std::string>{"disable chromium-app", "enable teslabeats cabin",
                                              "enable chromium-app cabin", "enable chromium-app cabin"}));
    std::puts("[PASS] audio routes");
}
