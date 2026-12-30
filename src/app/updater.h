#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace carplay {

struct UpdateState {
    enum class Phase {
        None,        // nobody has looked yet, or without an answer
        Checking,    // these three only after check()
        UpToDate,    // (this one also after look())
        CheckFailed,
        Available,
        Downloading,
        Restarting,  // this program is about to be replaced
        NotParked,   // the last three after a try; it is still available
        InCall,
        Failed,
    };
    Phase phase = Phase::None;
    std::string version;
    std::vector<std::string> notes; // what is new, a few words each
    uint64_t size = 0;              // of the package, in bytes
    int percent = 0;                // while downloading
    bool operator==(const UpdateState& o) const {
        return phase == o.phase && version == o.version && notes == o.notes && size == o.size && percent == o.percent;
    }
    bool busy() const { return phase == Phase::Checking || phase == Phase::Downloading || phase == Phase::Restarting; }
    bool offered() const { return phase >= Phase::Available; } // there is a new version, whatever became of it
};

// The output of `update.sh check`; its last line counts.
UpdateState parse_update(const std::string& output);

// Runs deploy/update.sh in the background: asks for a new version, and installs it when the user wants it.
// Knows nothing about the app it belongs to.
class Updater {
public:
    enum class News { Available, Updated, WentBack }; // the last: that version does not run in this car
    struct Setup {
        std::string script;    // update.sh; empty: nothing is done at all
        std::string version;   // of this program
        std::string state_dir; // STATE in update.conf
        std::string log;       // for the installation, which outlives this program
        std::string package;   // where update.sh downloads to, to see how far it is
    };
    struct Hooks {
        std::function<void(const UpdateState&)> on_state;
        std::function<void(News, const std::string& version)> on_news; // to be said once
        std::function<bool()> in_call; // unset: does not matter
    };
    Updater(Setup setup, Hooks hooks);
    ~Updater(); // does not wait

    void look();     // the user opened the window. The script asks GitHub only once a day
    void check();    // the user wants to know now
    void install();
    void poll(uint64_t now_ms); // from the main loop: how far a download is, what came of the last installation

private:
    struct Shared {
        std::mutex mu;
        Hooks hooks;
        UpdateState state;
        std::string told_path; // the version the user has been told about
        bool busy = false;
        bool asked = false;    // by the user, who gets an answer in any case
        bool gone = false;
        void set(UpdateState::Phase phase);
    };
    const Setup setup_;
    std::shared_ptr<Shared> shared_;
    void ask(bool now);

    uint64_t looked_ms_ = 0, started_ms_ = 0, polled_ms_ = 0, progress_ms_ = 0;
};

} // namespace carplay
