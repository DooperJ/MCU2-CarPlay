#include "app/feedback.h"

#include "common/exec.h"
#include "common/log.h"

#include <sstream>
#include <thread>

namespace carplay {
namespace {
constexpr const char* kTag = "feedback";
}

FeedbackResult parse_feedback(const std::string& output) {
    FeedbackResult r;
    std::istringstream lines(output);
    std::string line, last;
    while (std::getline(lines, line)) if (!line.empty()) last = line;
    std::istringstream words(last);
    std::string ok, number, log;
    words >> ok >> number >> log;
    if (ok == "refused") r.refused = number == "car" ? FeedbackResult::Refused::Car : FeedbackResult::Refused::Full;
    if (ok != "ok" || number.empty() || number.size() > 8) return r;
    r.ok = true;
    r.number = number;
    r.log = log == "sent" ? FeedbackResult::Log::Sent : log == "full" ? FeedbackResult::Log::Full : FeedbackResult::Log::Missing;
    return r;
}

FeedbackSender::FeedbackSender(std::string script, std::function<void(const FeedbackResult&)> on_done)
    : script_(std::move(script)), shared_(std::make_shared<Shared>()) {
    shared_->on_done = std::move(on_done);
}

FeedbackSender::~FeedbackSender() {
    std::lock_guard<std::mutex> lk(shared_->mu);
    shared_->on_done = nullptr;
}

void FeedbackSender::send(const std::string& kind, const std::string& link) {
    {
        std::lock_guard<std::mutex> lk(shared_->mu);
        if (shared_->busy) return;
        shared_->busy = true;
    }
    LOGI(kTag, "sending a report: %s", kind.c_str());
    const std::string command = "timeout 200 sh '" + script_ + "' " + kind + " " CARPLAY_VERSION " " + link + " 2>&1";
    std::thread([command, shared = shared_] {
        const std::string out = run_output(command);
        const FeedbackResult r = parse_feedback(out);
        if (r.ok) LOGI(kTag, "report %s taken, logs: %s", r.number.c_str(),
                       r.log == FeedbackResult::Log::Sent ? "sent" : r.log == FeedbackResult::Log::Missing ? "not sent" : "not wanted today");
        else if (r.refused != FeedbackResult::Refused::No) LOGI(kTag, "no more reports today");
        else LOGW(kTag, "report not sent: %s", out.c_str());
        std::lock_guard<std::mutex> lk(shared->mu);
        shared->busy = false;
        if (shared->on_done) shared->on_done(r);
    }).detach();
}

} // namespace carplay
