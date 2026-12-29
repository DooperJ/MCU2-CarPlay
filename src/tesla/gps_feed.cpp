#include "tesla/gps_feed.h"
#include "common/log.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <linux/filter.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <net/if.h>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace carplay {

namespace {
constexpr const char* kTag = "location";
constexpr const char* kInterface = "eth0"; // between the computers of the car
constexpr uint16_t kPort = 63277;
constexpr uint32_t kSenderA = 0xc0a85a67, kSenderB = 0xc0a85a69; // 192.168.90.103 and .105, Autopilot

std::vector<std::string> fields_of(const std::string& line) {
    const size_t star = line.find('*');
    if (line.empty() || line[0] != '$' || star == std::string::npos || star + 3 > line.size()) return {};
    unsigned sum = 0;
    for (size_t i = 1; i < star; ++i) sum ^= static_cast<unsigned char>(line[i]);
    if (std::strtoul(line.substr(star + 1, 2).c_str(), nullptr, 16) != sum) return {};
    std::vector<std::string> out;
    for (size_t at = 1; at <= star;) {
        const size_t end = std::min(line.find(',', at), star);
        out.push_back(line.substr(at, end - at));
        at = end + 1;
    }
    return out;
}

double number(const std::string& s) {
    char* end = nullptr;
    const double d = std::strtod(s.c_str(), &end);
    return s.empty() || *end ? NAN : d;
}

// "3130.5", "S" -> -31.508333
double degrees(const std::string& value, const std::string& side, double limit) {
    const double v = number(value);
    const double whole = std::floor(v / 100);
    const double d = whole + (v - whole * 100) / 60;
    if (!(v >= 0 && d <= limit) || side.size() != 1) return NAN;
    return side == "S" || side == "W" ? -d : d;
}

// "170405.00", "281226"
uint64_t utc_ms(const std::string& time, const std::string& date) {
    const double t = number(time), d = number(date);
    if (!(t >= 0 && t < 240000 && d >= 10100 && d < 320000) || date.size() != 6) return 0;
    const int hms = static_cast<int>(t), dmy = static_cast<int>(d);
    std::tm tm{};
    tm.tm_hour = hms / 10000, tm.tm_min = hms / 100 % 100, tm.tm_sec = hms % 100;
    tm.tm_mday = dmy / 10000, tm.tm_mon = dmy / 100 % 100 - 1, tm.tm_year = dmy % 100 + 100;
    const time_t s = ::timegm(&tm);
    return s <= 0 ? 0 : static_cast<uint64_t>(s) * 1000 + static_cast<uint64_t>(std::lround((t - hms) * 1000));
}
} // namespace

bool GpsSentences::feed(const std::string& line) {
    const std::vector<std::string> f = fields_of(line);
    if (f.empty() || f[0].size() != 5) return false;
    const std::string kind = f[0].substr(2); // after the satellite system: GP, GN, ...

    if (kind == "RMC" && f.size() >= 10) {
        rmc_ = {};
        rmc_time_.clear();
        rmc_.utc_ms = utc_ms(f[1], f[9]);
        rmc_.latitude = degrees(f[3], f[4], 90);
        rmc_.longitude = degrees(f[5], f[6], 180);
        const bool known = std::isfinite(rmc_.latitude) && std::isfinite(rmc_.longitude) &&
                           (rmc_.latitude != 0 || rmc_.longitude != 0);
        if (f[2] != "A" || rmc_.utc_ms == 0 || !known) {
            fix_.reset();
            return false;
        }
        rmc_.speed_mps = number(f[7]) * 1852 / 3600;
        if (rmc_.speed_mps >= 0.5) rmc_.course_deg = number(f[8]); // standing still it is noise
        rmc_time_ = f[1];
        return false;
    }
    if (kind != "GGA" || f.size() < 10 || rmc_time_.empty() || f[1] != rmc_time_) return false;
    rmc_time_.clear();
    const int quality = std::atoi(f[6].c_str());
    if (quality < 1 || quality > 6) { // 7 and 8: typed in, simulated
        fix_.reset();
        return false;
    }
    rmc_.estimated = quality == 6;
    const int satellites = std::atoi(f[7].c_str());
    if (satellites > 0 && satellites < 100) rmc_.satellites = satellites;
    rmc_.hdop = number(f[8]);
    rmc_.altitude_m = number(f[9]);
    fix_ = rmc_;
    return true;
}

std::string gps_packet_text(const uint8_t* ip, size_t len) {
    if (len < 20 || ip[0] >> 4 != 4) return "";
    const size_t header = (ip[0] & 15) * 4u;
    if (header < 20 || len < header + 8) return "";
    const size_t udp = static_cast<size_t>(ip[header + 4] << 8 | ip[header + 5]);
    if (udp < 8 || header + udp > len) return "";
    return std::string(reinterpret_cast<const char*>(ip) + header + 8, udp - 8);
}

bool GpsFeed::open() {
    close();
    // Protocol 0: nothing arrives before the filter is in place. The camera streams use this card too.
    sock_ = ::socket(AF_PACKET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    sock_filter code[] = {
        BPF_STMT(BPF_LD | BPF_B | BPF_ABS, 9), // protocol
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 17, 0, 9),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 12), // sender
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, kSenderA, 1, 0),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, kSenderB, 0, 6),
        BPF_STMT(BPF_LD | BPF_H | BPF_ABS, 6), // a later fragment has no port
        BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, 0x1fff, 4, 0),
        BPF_STMT(BPF_LDX | BPF_B | BPF_MSH, 0),
        BPF_STMT(BPF_LD | BPF_H | BPF_IND, 2),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, kPort, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, 2048),
        BPF_STMT(BPF_RET | BPF_K, 0),
    };
    const sock_fprog filter{static_cast<unsigned short>(sizeof(code) / sizeof(code[0])), code};
    sockaddr_ll at{};
    at.sll_family = AF_PACKET;
    at.sll_protocol = htons(ETH_P_IP);
    at.sll_ifindex = static_cast<int>(::if_nametoindex(kInterface));
    if (sock_ >= 0 && at.sll_ifindex != 0 &&
        ::setsockopt(sock_, SOL_SOCKET, SO_ATTACH_FILTER, &filter, sizeof(filter)) == 0 &&
        ::bind(sock_, reinterpret_cast<const sockaddr*>(&at), sizeof(at)) == 0) {
        return true;
    }
    LOGW(kTag, "cannot listen for the car's position: %s", std::strerror(errno));
    close();
    return false;
}

void GpsFeed::close() {
    if (sock_ >= 0) ::close(sock_);
    sock_ = -1;
}

bool GpsFeed::receive(std::string& text) {
    uint8_t buf[2048];
    const ssize_t n = sock_ < 0 ? -1 : ::recv(sock_, buf, sizeof(buf), 0);
    if (n < 0) return false;
    text = gps_packet_text(buf, static_cast<size_t>(n));
    return true;
}

} // namespace carplay
