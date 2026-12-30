#pragma once

#include <string>
#include <vector>

namespace carplay {

// Something outside of this program that keeps CarPlay from working, found before a phone gets involved.
// The page shows the texts as they are.
struct Problem {
    bool blocks = false;            // CarPlay is not offered until it is solved; otherwise a line on the waiting page
    std::string title;              // only shown if it blocks
    std::vector<std::string> lines;
    bool operator==(const Problem& o) const { return blocks == o.blocks && title == o.title && lines == o.lines; }
};

// The files that work, as the README and install.sh name them. No others are accepted.
constexpr const char* kCertificateMd5 = "1c086dbd6461cf7852e1491d85df1bfe"; // certificate.p7b
constexpr const char* kIdentityMd5 = "8686bc96c046f7c1cea589d99cb1f225";    // identity.pk8

// Every check, in one place: a new one is a function in self_check.cpp and a line in run().
class SelfCheck {
public:
    struct Setup {
        std::string mfi_dir;
        std::string cpuinfo = "/proc/cpuinfo";
        std::string web_apps = "/usr/tesla/UI/assets/web-apps";     // the apps the car knows
        std::string store_switches = "/run/appstore/switches";      // PlaidBox: which of its apps are on
        std::string certificate_md5 = kCertificateMd5;
        std::string identity_md5 = kIdentityMd5;
    };

    explicit SelfCheck(Setup setup) : setup_(std::move(setup)) {}

    // Runs them all; the problems that block come first. Reads a few small files, nothing else. Logs what changed
    // since the last time. Not thread-safe.
    std::vector<Problem> run();

private:
    struct Result {
        const char* name;
        std::string log; // the outcome in a few words
        std::vector<Problem> problems;
    };
    Result processor() const;
    Result certificate() const;
    Result other_carplay() const;

    Setup setup_;
    std::vector<std::string> logged_;
};

bool any_blocks(const std::vector<Problem>& problems);

} // namespace carplay
