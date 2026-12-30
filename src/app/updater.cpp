#include "app/updater.h"

#include "common/exec.h"
#include "common/log.h"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <utility>

namespace carplay {
namespace {
constexpr const char* kTag = "update";
constexpr uint64_t kLookAgainMs = 3600 * 1000;   // the script itself knows about the day
constexpr uint64_t kResultWaitMs = 3 * 60 * 1000; // the outcome comes a while after the start

std::string last_line(const std::string& text) {
    std::istringstream lines(text);
    std::string line, last;
    while (std::getline(lines, line)) if (!line.empty()) last = line;
    return last;
}

std::string first_word(const std::string& path) {
    std::ifstream f(path);
    std::string s;
    f >> s;
    return s;
}
} // namespace

UpdateState parse_update(const std::string& output) {
    UpdateState s;
    const std::string result = last_line(output);
    if (result == "none") s.phase = UpdateState::Phase::UpToDate;
    if (result == "failed") s.phase = UpdateState::Phase::CheckFailed;
    if (result != "new") return s;
    std::istringstream lines(output);
    std::string line;
    while (std::getline(lines, line)) {
        if (line.rfind("version=", 0) == 0) s.version = line.substr(8);
        if (line.rfind("size=", 0) == 0) s.size = std::strtoull(line.c_str() + 5, nullptr, 10);
        if (line.rfind("note=", 0) == 0 && line.size() > 5 && s.notes.size() < 3) s.notes.push_back(line.substr(5));
    }
    if (s.version.empty() || s.version.size() > 16) return {};
    s.phase = UpdateState::Phase::Available;
    return s;
}

Updater::Updater(Setup setup, Hooks hooks) : setup_(std::move(setup)), shared_(std::make_shared<Shared>()) {
    shared_->hooks = std::move(hooks);
    shared_->told_path = setup_.state_dir + "/update_told";
}

Updater::~Updater() {
    std::lock_guard<std::mutex> lk(shared_->mu);
    shared_->gone = true;
}

void Updater::Shared::set(UpdateState::Phase phase) { // mu held
    state.phase = phase;
    if (!gone && hooks.on_state) hooks.on_state(state);
}

void Updater::look() {
    const uint64_t now = now_ms();
    if (setup_.script.empty() || (looked_ms_ && now - looked_ms_ < kLookAgainMs)) return;
    {
        std::lock_guard<std::mutex> lk(shared_->mu);
        if (shared_->busy) return;
        shared_->busy = true;
    }
    looked_ms_ = now;
    ask(false);
}

void Updater::check() {
    if (setup_.script.empty()) return;
    {
        std::lock_guard<std::mutex> lk(shared_->mu);
        if (shared_->state.busy()) return;
        shared_->asked = true;
        shared_->set(UpdateState::Phase::Checking);
        if (shared_->busy) return; // look() is at it: its answer will do
        shared_->busy = true;
    }
    ask(true);
}

void Updater::ask(bool now) {
    std::thread([command = "timeout 100 sh '" + setup_.script + "' check '" + setup_.version + "'" + (now ? " now" : "") + " 2>/dev/null",
                 version = setup_.version, shared = shared_] {
        const std::string out = run_output(command);
        UpdateState s = parse_update(out);
        LOGI(kTag, "installed %s, check: %s %s", version.c_str(), last_line(out).c_str(), s.version.c_str());
        std::lock_guard<std::mutex> lk(shared->mu);
        shared->busy = false;
        const bool asked = std::exchange(shared->asked, false);
        if (asked && s.phase == UpdateState::Phase::None) s.phase = UpdateState::Phase::CheckFailed;
        if (!asked && s.phase == UpdateState::Phase::CheckFailed) return; // the user did not ask, and need not know
        if (shared->gone || s == shared->state) return;
        shared->state = s;
        shared->set(s.phase);
        if (s.phase != UpdateState::Phase::Available || first_word(shared->told_path) == s.version) return;
        std::ofstream(shared->told_path) << s.version << "\n";
        if (shared->hooks.on_news && !asked) shared->hooks.on_news(News::Available, s.version);
    }).detach();
}

void Updater::install() {
    using Phase = UpdateState::Phase;
    {
        std::lock_guard<std::mutex> lk(shared_->mu);
        if (setup_.script.empty() || shared_->busy || !shared_->state.offered()) return;
        shared_->busy = true;
        shared_->state.percent = 0;
        shared_->set(Phase::Downloading);
    }
    std::thread([script = "sh '" + setup_.script + "' ", path = setup_.script, log = setup_.log, shared = shared_] {
        const auto end = [&](Phase p, const char* why) {
            LOGW(kTag, "not installed: %s", why);
            std::lock_guard<std::mutex> lk(shared->mu);
            shared->busy = false;
            shared->set(p);
        };
        // Asked again after the download: that may take minutes.
        const auto allowed = [&] {
            if (last_line(run_output("timeout 8 " + script + "parked 2>/dev/null")) != "yes") { end(Phase::NotParked, "not in P"); return false; }
            bool call;
            {
                std::lock_guard<std::mutex> lk(shared->mu);
                if (shared->gone) return false;
                call = shared->hooks.in_call && shared->hooks.in_call();
            }
            if (call) end(Phase::InCall, "a call is running");
            return !call;
        };
        if (!allowed()) return;
        LOGI(kTag, "downloading");
        const std::string out = run_output("timeout 960 " + script + "fetch 2>&1");
        const std::string got = last_line(out);
        if (got != "ready") {
            LOGW(kTag, "%s", out.c_str());
            end(Phase::Failed, got == "bad" ? "the package is not in order" : "download failed");
            return;
        }
        if (!allowed()) return;
        {
            std::lock_guard<std::mutex> lk(shared->mu);
            shared->set(Phase::Restarting);
        }
        LOGI(kTag, "installing; this program gets stopped now");
        // It outlives us, and must not hold our ports and devices for the program that comes next.
        if (!run_detached({"/bin/sh", path, "apply"}, log)) { end(Phase::Failed, "cannot start the script"); return; }
        ::sleep(60);
        end(Phase::Failed, "nothing happened"); // still here
    }).detach();
}

void Updater::poll(uint64_t now) {
    if (setup_.script.empty()) return;
    if (now - progress_ms_ >= 1000) {
        progress_ms_ = now;
        std::lock_guard<std::mutex> lk(shared_->mu);
        struct stat st{};
        if (shared_->state.phase == UpdateState::Phase::Downloading && shared_->state.size > 0 &&
            ::stat(setup_.package.c_str(), &st) == 0) {
            const int percent = static_cast<int>(std::min<uint64_t>(99, static_cast<uint64_t>(st.st_size) * 100 / shared_->state.size));
            if (percent != std::exchange(shared_->state.percent, percent)) shared_->set(UpdateState::Phase::Downloading);
        }
    }
    if (!started_ms_) started_ms_ = now;
    if (now - started_ms_ > kResultWaitMs || now - polled_ms_ < 2000) return;
    polled_ms_ = now;
    const std::string path = setup_.state_dir + "/update_result";
    std::ifstream f(path);
    std::string what, version;
    if (!(f >> what >> version)) return;
    ::unlink(path.c_str());
    LOGI(kTag, "last installation: %s %s", what.c_str(), version.c_str());
    std::lock_guard<std::mutex> lk(shared_->mu);
    if (shared_->hooks.on_news) shared_->hooks.on_news(what == "ok" ? News::Updated : News::WentBack, version);
}

} // namespace carplay
