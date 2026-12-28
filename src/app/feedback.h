#pragma once

#include <functional>
#include <memory>
#include <mutex>
#include <string>

namespace carplay {

// What a user can report. `name` is what the server knows it as.
struct FeedbackKind {
    const char* name;
    const char* label;
};
inline constexpr FeedbackKind kFeedbackKinds[] = {
    {"connect", "连接不上"}, {"sound", "没有声音"}, {"call", "通话问题"},
    {"picture", "画面问题"}, {"touch", "触控问题"}, {"other", "其他问题"},
};
inline constexpr int kFeedbackKindCount = 6;

struct FeedbackResult {
    enum class Log { Sent, Full, Missing };
    enum class Refused { No, Car, Full }; // one report per car and day; too many from others
    bool ok = false;
    Refused refused = Refused::No;
    std::string number; // to be quoted by the user
    Log log = Log::Missing;
};

// The output of deploy/send-feedback.sh; its last line counts.
FeedbackResult parse_feedback(const std::string& output);

// Runs that script in the background, one report at a time.
class FeedbackSender {
public:
    FeedbackSender(std::string script, std::function<void(const FeedbackResult&)> on_done);
    ~FeedbackSender(); // does not wait: a report on its way is finished without us
    void send(const std::string& kind, const std::string& link);

private:
    struct Shared {
        std::mutex mu;
        bool busy = false;
        std::function<void(const FeedbackResult&)> on_done;
    };
    std::string script_;
    std::shared_ptr<Shared> shared_;
};

} // namespace carplay
