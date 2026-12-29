#include "wireless/wifi_ap.h"
#include "common/exec.h"
#include "common/log.h"
#include "net/posix_stack.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <net/if.h>
#include <sstream>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace carplay::wireless {

namespace {
constexpr const char* kTag = "wifi_ap";
constexpr const char* kIfname = "vtapcp0"; // "vtap*" is on the ignore list of the car's connmand

// Stable libdbus-1 C ABI definitions (unchanged since D-Bus 1.0)
constexpr int kDbusBusSystem = 1;
constexpr int kDbusTypeInt32 = 'i';
constexpr int kDbusTypeString = 's';
constexpr int kDbusTypeObjectPath = 'o';
constexpr int kDbusTypeArray = 'a';
constexpr int kDbusTypeVariant = 'v';
constexpr int kDbusTypeDictEntry = 'e';

struct DBusConnection;
struct DBusMessage;

struct DBusError {
    const char* name;
    const char* message;
    unsigned int dummy1 : 1;
    unsigned int dummy2 : 1;
    unsigned int dummy3 : 1;
    unsigned int dummy4 : 1;
    unsigned int dummy5 : 1;
    void* padding1;
};

struct DBusMessageIter {
    void* dummy1;
    void* dummy2;
    uint32_t dummy3;
    int dummy4;
    int dummy5;
    int dummy6;
    int dummy7;
    int dummy8;
    int dummy9;
    int dummy10;
    int dummy11;
    int pad1;
    void* pad2;
    void* pad3;
};

constexpr const char* kWpaDest = "fi.w1.wpa_supplicant1";
constexpr const char* kWpaRootPath = "/fi/w1/wpa_supplicant1";
constexpr const char* kWpaRootIface = "fi.w1.wpa_supplicant1";
constexpr const char* kWpaIface = "fi.w1.wpa_supplicant1.Interface";
constexpr const char* kWpaP2pIface = "fi.w1.wpa_supplicant1.Interface.P2PDevice";
constexpr const char* kDbusPropsIface = "org.freedesktop.DBus.Properties";

int run_cmd(const std::string& cmd) {
    LOGD(kTag, "exec: %s", cmd.c_str());
    return std::system(cmd.c_str());
}

bool read_iface_mac(const std::string& ifname, std::array<uint8_t, 6>& out_mac) {
    int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return false;
    struct ifreq ifr{};
    std::strncpy(ifr.ifr_name, ifname.c_str(), IFNAMSIZ - 1);
    bool ok = (::ioctl(fd, SIOCGIFHWADDR, &ifr) == 0);
    ::close(fd);
    if (ok) std::memcpy(out_mac.data(), ifr.ifr_hwaddr.sa_data, 6);
    return ok;
}

std::string random_hex(size_t bytes) {
    std::vector<uint8_t> raw(bytes);
    const int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    const bool ok = fd >= 0 && ::read(fd, raw.data(), raw.size()) == static_cast<ssize_t>(raw.size());
    if (fd >= 0) ::close(fd);
    if (!ok) return {};
    std::string out;
    char two[3];
    for (const uint8_t b : raw) {
        std::snprintf(two, sizeof(two), "%02x", b);
        out += two;
    }
    return out;
}

bool link_exists(const std::string& ifname) {
    return ::access(("/sys/class/net/" + ifname).c_str(), F_OK) == 0;
}
void sleep_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// While the car looks for Wi-Fis (every 30 s without one, all the time while its list is open), the chip leaves
// our channel for up to 130 ms at a time, and the phone gives up on some of its packets: measured 30 lost in
// 8 scans with the factory times, none in 12 with ours. A scan takes as long and finds as much as before.
// home, active, home + away, passive: milliseconds, the parameters of wl in the order of kScanTimes.
constexpr const char* kScanTimes[] = {"scan_home_time", "scan_unassoc_time", "scan_home_away_time", "scan_passive_time"};
constexpr const char* kShortScans = "80 20 45 50";
constexpr const char* kFactoryScans = "45 40 100 130";

std::string read_scan_times() {
    std::string out;
    for (const char* name : kScanTimes) {
        const int ms = std::atoi(run_output(std::string("timeout 3 wl -i wlan0 ") + name + " 2>/dev/null").c_str());
        if (ms <= 0) return {};
        out += (out.empty() ? "" : " ") + std::to_string(ms);
    }
    return out;
}

bool write_scan_times(const std::string& times) {
    std::istringstream in(times);
    std::string cmd, ms;
    for (const char* name : kScanTimes) {
        in >> ms;
        cmd += (cmd.empty() ? "" : " && ") + std::string("timeout 3 wl -i wlan0 ") + name + " " + ms;
    }
    return run_cmd(cmd) == 0;
}
} // namespace

int channel_to_freq_mhz(int channel) {
    return channel == 14 ? 2484 : channel < 14 ? 2407 + 5 * channel : 5000 + 5 * channel;
}

// "149/80 (0xe09b)", "149l (0xd897)", "6 (0x1006)"
int parse_wl_chanspec(const std::string& wl_chanspec) {
    return std::atoi(wl_chanspec.c_str());
}

bool parse_wl_bss_down(const std::string& wl_bss) { return wl_bss.rfind("down", 0) == 0; }

int wifi_chip_channel(const std::string& ifname) {
    return parse_wl_chanspec(run_output("timeout 3 wl -i " + ifname + " chanspec 2>/dev/null"));
}

struct WifiAp::DbusApi {
    void (*dbus_error_init)(DBusError*) = nullptr;
    void (*dbus_error_free)(DBusError*) = nullptr;
    uint32_t (*dbus_error_is_set)(const DBusError*) = nullptr;
    DBusConnection* (*dbus_bus_get)(int type, DBusError*) = nullptr;
    void (*dbus_connection_unref)(DBusConnection*) = nullptr;
    DBusMessage* (*dbus_message_new_method_call)(const char* bus_name, const char* path,
                                                 const char* iface, const char* method) = nullptr;
    void (*dbus_message_unref)(DBusMessage*) = nullptr;
    DBusMessage* (*dbus_connection_send_with_reply_and_block)(
        DBusConnection*, DBusMessage*, int timeout_ms, DBusError*) = nullptr;

    void (*dbus_message_iter_init_append)(DBusMessage*, DBusMessageIter*) = nullptr;
    uint32_t (*dbus_message_iter_append_basic)(DBusMessageIter*, int type, const void* val) = nullptr;
    uint32_t (*dbus_message_iter_open_container)(DBusMessageIter*, int type,
                                                 const char* sig, DBusMessageIter* sub) = nullptr;
    uint32_t (*dbus_message_iter_close_container)(DBusMessageIter*, DBusMessageIter* sub) = nullptr;

    uint32_t (*dbus_message_iter_init)(DBusMessage*, DBusMessageIter*) = nullptr;
    int (*dbus_message_iter_get_arg_type)(DBusMessageIter*) = nullptr;
    uint32_t (*dbus_message_iter_next)(DBusMessageIter*) = nullptr;
    void (*dbus_message_iter_recurse)(DBusMessageIter*, DBusMessageIter* sub) = nullptr;
    void (*dbus_message_iter_get_basic)(DBusMessageIter*, void* value) = nullptr;
};

WifiAp::~WifiAp() {
    if (conn_ && dbus_ && dbus_->dbus_connection_unref) {
        dbus_->dbus_connection_unref(static_cast<DBusConnection*>(conn_));
        conn_ = nullptr;
    }
    delete dbus_;
    dbus_ = nullptr;
}

bool WifiAp::load_dbus() {
    if (dbus_) return true;
    dl_dbus_ = ::dlopen("libdbus-1.so.3", RTLD_LAZY);
    if (!dl_dbus_) dl_dbus_ = ::dlopen("/usr/lib64/libdbus-1.so.3", RTLD_LAZY);
    if (!dl_dbus_) dl_dbus_ = ::dlopen("/lib64/libdbus-1.so.3", RTLD_LAZY);
    if (!dl_dbus_) {
        LOGE(kTag, "dlopen(libdbus-1.so.3) failed: %s", ::dlerror());
        return false;
    }

    auto* api = new DbusApi();
#define LOAD_DBUS(fn) \
    do { \
        api->fn = reinterpret_cast<decltype(api->fn)>(::dlsym(dl_dbus_, #fn)); \
        if (!api->fn) { \
            LOGE(kTag, "dlsym(%s) failed", #fn); \
            delete api; \
            return false; \
        } \
    } while (0)

    LOAD_DBUS(dbus_error_init);
    LOAD_DBUS(dbus_error_free);
    LOAD_DBUS(dbus_error_is_set);
    LOAD_DBUS(dbus_bus_get);
    LOAD_DBUS(dbus_connection_unref);
    LOAD_DBUS(dbus_message_new_method_call);
    LOAD_DBUS(dbus_message_unref);
    LOAD_DBUS(dbus_connection_send_with_reply_and_block);
    LOAD_DBUS(dbus_message_iter_init_append);
    LOAD_DBUS(dbus_message_iter_append_basic);
    LOAD_DBUS(dbus_message_iter_open_container);
    LOAD_DBUS(dbus_message_iter_close_container);
    LOAD_DBUS(dbus_message_iter_init);
    LOAD_DBUS(dbus_message_iter_get_arg_type);
    LOAD_DBUS(dbus_message_iter_next);
    LOAD_DBUS(dbus_message_iter_recurse);
    LOAD_DBUS(dbus_message_iter_get_basic);
#undef LOAD_DBUS

    dbus_ = api;
    return true;
}

bool WifiAp::connect() {
    if (conn_) return true;
    if (!load_dbus()) return false;
    DBusError err{};
    dbus_->dbus_error_init(&err);
    conn_ = dbus_->dbus_bus_get(kDbusBusSystem, &err);
    if (!conn_ || dbus_->dbus_error_is_set(&err)) {
        LOGE(kTag, "dbus_bus_get(SYSTEM) failed: %s", err.message ? err.message : "unknown");
        dbus_->dbus_error_free(&err);
        conn_ = nullptr;
        return false;
    }
    return true;
}

bool WifiAp::fail(std::string why) {
    error_ = std::move(why);
    return false;
}

void* WifiAp::send(void* request, int timeout_ms, std::string* error) {
    auto* req = static_cast<DBusMessage*>(request);
    DBusError err{};
    dbus_->dbus_error_init(&err);
    DBusMessage* rep = dbus_->dbus_connection_send_with_reply_and_block(static_cast<DBusConnection*>(conn_), req, timeout_ms, &err);
    dbus_->dbus_message_unref(req);
    if (rep && dbus_->dbus_error_is_set(&err)) {
        dbus_->dbus_message_unref(rep);
        rep = nullptr;
    }
    if (!rep && error) *error = err.message ? err.message : "no reply";
    dbus_->dbus_error_free(&err);
    return rep;
}

bool WifiAp::call(const std::string& path, const char* iface, const char* method, const std::string& object_arg,
                  std::string* error) {
    DBusMessage* req = dbus_->dbus_message_new_method_call(kWpaDest, path.c_str(), iface, method);
    if (!req) return false;
    if (!object_arg.empty()) {
        DBusMessageIter it{};
        dbus_->dbus_message_iter_init_append(req, &it);
        const char* obj = object_arg.c_str();
        dbus_->dbus_message_iter_append_basic(&it, kDbusTypeObjectPath, &obj);
    }
    void* rep = send(req, 3000, error);
    if (rep) dbus_->dbus_message_unref(static_cast<DBusMessage*>(rep));
    return rep != nullptr;
}

std::string WifiAp::call_dict(const std::string& path, const char* iface, const char* method,
                              const std::vector<Entry>& args, std::string* error) {
    DBusMessage* req = dbus_->dbus_message_new_method_call(kWpaDest, path.c_str(), iface, method);
    if (!req) return {};
    DBusMessageIter it{}, dict{};
    dbus_->dbus_message_iter_init_append(req, &it);
    dbus_->dbus_message_iter_open_container(&it, kDbusTypeArray, "{sv}", &dict);
    for (const Entry& e : args) {
        DBusMessageIter entry{}, var{};
        dbus_->dbus_message_iter_open_container(&dict, kDbusTypeDictEntry, nullptr, &entry);
        dbus_->dbus_message_iter_append_basic(&entry, kDbusTypeString, &e.key);
        dbus_->dbus_message_iter_open_container(&entry, kDbusTypeVariant, e.text.empty() ? "i" : "s", &var);
        const char* text = e.text.c_str();
        const int32_t number = e.number;
        if (e.text.empty()) dbus_->dbus_message_iter_append_basic(&var, kDbusTypeInt32, &number);
        else dbus_->dbus_message_iter_append_basic(&var, kDbusTypeString, &text);
        dbus_->dbus_message_iter_close_container(&entry, &var);
        dbus_->dbus_message_iter_close_container(&dict, &entry);
    }
    dbus_->dbus_message_iter_close_container(&it, &dict);
    auto* rep = static_cast<DBusMessage*>(send(req, 5000, error));
    if (!rep) return {};
    std::string out;
    if (dbus_->dbus_message_iter_init(rep, &it) && dbus_->dbus_message_iter_get_arg_type(&it) == kDbusTypeObjectPath) {
        const char* p = nullptr;
        dbus_->dbus_message_iter_get_basic(&it, &p);
        if (p) out = p;
    }
    dbus_->dbus_message_unref(rep);
    return out;
}

void* WifiAp::get_property(const std::string& path, const char* iface, const char* prop) {
    DBusMessage* req = dbus_->dbus_message_new_method_call(kWpaDest, path.c_str(), kDbusPropsIface, "Get");
    if (!req) return nullptr;
    DBusMessageIter it{};
    dbus_->dbus_message_iter_init_append(req, &it);
    dbus_->dbus_message_iter_append_basic(&it, kDbusTypeString, &iface);
    dbus_->dbus_message_iter_append_basic(&it, kDbusTypeString, &prop);
    return send(req, 4000, nullptr);
}

std::string WifiAp::get_string(const std::string& path, const char* iface, const char* prop) {
    auto* rep = static_cast<DBusMessage*>(get_property(path, iface, prop));
    if (!rep) return {};
    std::string out;
    DBusMessageIter it{}, var{};
    if (dbus_->dbus_message_iter_init(rep, &it) &&
        dbus_->dbus_message_iter_get_arg_type(&it) == kDbusTypeVariant) {
        dbus_->dbus_message_iter_recurse(&it, &var);
        const int vt = dbus_->dbus_message_iter_get_arg_type(&var);
        if (vt == kDbusTypeString || vt == kDbusTypeObjectPath) {
            const char* s = nullptr;
            dbus_->dbus_message_iter_get_basic(&var, &s);
            if (s) out = s;
        }
    }
    dbus_->dbus_message_unref(rep);
    return out;
}

std::vector<std::string> WifiAp::interfaces() {
    std::vector<std::string> out;
    auto* rep = static_cast<DBusMessage*>(get_property(kWpaRootPath, kWpaRootIface, "Interfaces"));
    if (!rep) return out;
    DBusMessageIter it{}, var{}, arr{};
    if (dbus_->dbus_message_iter_init(rep, &it) &&
        dbus_->dbus_message_iter_get_arg_type(&it) == kDbusTypeVariant) {
        dbus_->dbus_message_iter_recurse(&it, &var);
        if (dbus_->dbus_message_iter_get_arg_type(&var) == kDbusTypeArray) {
            dbus_->dbus_message_iter_recurse(&var, &arr);
            while (dbus_->dbus_message_iter_get_arg_type(&arr) == kDbusTypeObjectPath) {
                const char* p = nullptr;
                dbus_->dbus_message_iter_get_basic(&arr, &p);
                if (p) out.emplace_back(p);
                dbus_->dbus_message_iter_next(&arr);
            }
        }
    }
    dbus_->dbus_message_unref(rep);
    return out;
}

std::string WifiAp::find_interface(const std::string& ifname) {
    for (const auto& p : interfaces()) if (get_string(p, kWpaIface, "Ifname") == ifname) return p;
    return {};
}

bool WifiAp::create(int channel, const std::string& ip_addr, uint16_t airplay_port) {
    info_ = WifiApInfo{};
    error_.clear();
    if (!connect()) return fail("no system D-Bus");
    // Right after Wi-Fi was switched on it takes a moment.
    bool wlan0 = false;
    for (int i = 0; i < 15 && !(wlan0 = !find_interface("wlan0").empty()); ++i) sleep_ms(200);
    if (!wlan0) {
        return fail("wpa_supplicant does not have wlan0 (is the car's Wi-Fi on? switching it off and on may help)");
    }
    // Another name every time: a phone that has not noticed yet that the last one is gone takes one of the
    // same name for that, does not look for it, and misses the invitation.
    const std::string id = random_hex(2), passphrase = random_hex(12);
    if (id.empty() || passphrase.empty()) return fail("no random numbers");
    const std::string ssid = "CarPlay-" + id;
    // Created as a client that wpa_supplicant turns into an access point: one created as an access point
    // never starts on this chip (BCM4359).
    if (run_cmd(std::string("timeout 10 iw dev wlan0 interface add ") + kIfname + " type managed") != 0) {
        return fail("the driver refused another interface");
    }
    info_.ifname = kIfname;
    std::string err;
    path_ = call_dict(kWpaRootPath, kWpaRootIface, "CreateInterface", {{"Ifname", kIfname}, {"Driver", "nl80211"}}, &err);
    if (path_.empty()) return fail("CreateInterface: " + err);
    const std::string network = call_dict(path_, kWpaIface, "AddNetwork",
        {{"ssid", ssid}, {"mode", "", 2}, {"frequency", "", channel_to_freq_mhz(channel)}, {"key_mgmt", "WPA-PSK"},
         {"proto", "RSN"}, {"pairwise", "CCMP"}, {"psk", passphrase}}, &err);
    if (network.empty()) return fail("AddNetwork: " + err);
    if (!call(path_, kWpaIface, "SelectNetwork", network, &err)) return fail("SelectNetwork: " + err);

    // About a second; the driver itself gives up after 10.
    std::string state;
    for (int i = 0; i < 120 && state != "completed"; ++i) {
        sleep_ms(100);
        state = get_string(path_, kWpaIface, "State");
    }
    if (state != "completed") return fail("it did not come up (state: " + (state.empty() ? "none" : state) + ")");

    // It may be moved to the channel of the car's Wi-Fi a moment after it came up.
    int now = 0;
    for (int i = 0; i < 6; ++i) {
        sleep_ms(200);
        const int before = std::exchange(now, wifi_chip_channel(kIfname));
        if (now != 0 && now == before) break;
    }
    info_.channel = static_cast<uint8_t>(now ? now : channel);
    info_.ssid = ssid;
    info_.passphrase = passphrase;
    info_.ip_address = ip_addr;
    if (!read_iface_mac(kIfname, info_.bssid)) return fail("it has no address");
    if (!install_ip_and_firewall(kIfname, ip_addr, airplay_port)) return fail("address or firewall refused");
    shorten_scans();
    LOGI(kTag, "access point ready: if=%s channel %u (asked for %d) ip=%s", kIfname, info_.channel, channel, ip_addr.c_str());
    return true;
}

bool WifiAp::exists() {
    if (path_.empty() || !link_exists(kIfname) || !connect() || get_string(path_, kWpaIface, "Ifname") != kIfname ||
        get_string(path_, kWpaIface, "State") != "completed") {
        return false;
    }
    const auto off = [] { return parse_wl_bss_down(run_output(std::string("timeout 3 wl -i ") + kIfname + " bss 2>/dev/null")); };
    if (!off()) return true;
    ::usleep(500000); // not just in the middle of a change of channel
    if (!off()) return true;
    LOGW(kTag, "the Wi-Fi chip has switched the access point off");
    return false;
}

bool WifiAp::install_ip_and_firewall(const std::string& ifname, const std::string& ip_addr,
                                        uint16_t airplay_port) {
    if (run_cmd("ip addr flush dev " + ifname + " && ip addr add " + ip_addr +
                "/24 dev " + ifname + " && ip link set " + ifname + " up") != 0) {
        LOGE(kTag, "Failed to assign %s/24 to %s", ip_addr.c_str(), ifname.c_str());
        return false;
    }
    // Earlier versions admitted everything on the interface, and a killed run leaves its rule behind.
    run_cmd("while iptables -D INPUT -i " + ifname + " -j ACCEPT 2>/dev/null; do :; done");
    const std::string range = std::to_string(kPosixPortFirst) + ":" + std::to_string(kPosixPortLast);
    for (const std::string& match : {std::string("-p udp --dport 67"), std::string("-p udp --dport 5353"),
                                     "-p tcp --dport " + std::to_string(airplay_port),
                                     "-p tcp --dport " + range, "-p udp --dport " + range}) {
        const std::string rule = "INPUT -i " + ifname + " " + match + " -j ACCEPT";
        if (run_cmd("iptables -C " + rule + " 2>/dev/null || iptables -I " + rule) != 0) {
            LOGE(kTag, "iptables refused: %s", rule.c_str());
            remove_firewall();
            return false;
        }
        firewall_rules_.push_back(rule);
    }
    return true;
}

void WifiAp::remove_firewall() {
    for (const auto& rule : firewall_rules_) run_cmd("iptables -D " + rule + " 2>/dev/null || true");
    firewall_rules_.clear();
}

void WifiAp::shorten_scans() {
    const std::string now = read_scan_times();
    if (now.empty()) {
        LOGW(kTag, "the chip does not tell its scan times, leaving them");
        return;
    }
    // Ours already: of a run that was killed.
    factory_scan_times_ = now == kShortScans ? kFactoryScans : now;
    if (write_scan_times(kShortScans)) LOGI(kTag, "scan times %s -> %s", factory_scan_times_.c_str(), kShortScans);
    else LOGW(kTag, "the chip refused other scan times");
}

void WifiAp::restore_scans() {
    if (factory_scan_times_.empty() && read_scan_times() == kShortScans) factory_scan_times_ = kFactoryScans;
    if (factory_scan_times_.empty()) return;
    if (!write_scan_times(factory_scan_times_)) LOGW(kTag, "scan times not restored (is Wi-Fi off?)");
    factory_scan_times_.clear();
}

void WifiAp::remove() {
    restore_scans();
    remove_firewall();
    const uint64_t t = now_ms();
    std::string err;
    const std::string path = connect() ? find_interface(kIfname) : std::string();
    if (!path.empty() && !call(kWpaRootPath, kWpaRootIface, "RemoveInterface", path, &err)) {
        LOGW(kTag, "RemoveInterface: %s", err.c_str());
    }
    if (link_exists(kIfname)) {
        // wpa_supplicant leaves it as a client, which this driver refuses to delete.
        const std::string dev = std::string("timeout 10 iw dev ") + kIfname;
        run_cmd(std::string("ip link set ") + kIfname + " down");
        run_cmd(dev + " set type __ap");
        run_cmd(dev + " del");
        for (int i = 0; i < 20 && link_exists(kIfname); ++i) sleep_ms(100);
        LOGI(kTag, "%s %s after %llu ms", kIfname, link_exists(kIfname) ? "COULD NOT BE REMOVED" : "removed",
             static_cast<unsigned long long>(now_ms() - t));
    }
    path_.clear();
    info_ = WifiApInfo{};
}

// P2PDevice.Disconnect on the group's own interface is wpa_supplicant's regular removal: it also has the
// driver remove its interface. On wlan0 the same call would only disconnect the car from its Wi-Fi.
void WifiAp::remove_old_groups() {
    if (connect()) {
        for (const auto& p : interfaces()) {
            const std::string ifn = get_string(p, kWpaIface, "Ifname");
            if (ifn.rfind("p2p-wlan0-", 0) != 0) continue;
            LOGW(kTag, "%s is left over from an earlier version, removing it", ifn.c_str());
            call(p, kWpaP2pIface, "Disconnect", "", nullptr);
            for (int i = 0; i < 20 && link_exists(ifn); ++i) sleep_ms(100);
        }
    }
    if (DIR* d = ::opendir("/sys/class/net")) { // what wpa_supplicant does not know (any more)
        std::vector<std::string> left;
        while (const dirent* e = ::readdir(d)) if (std::string(e->d_name).rfind("p2p-wlan0-", 0) == 0) left.push_back(e->d_name);
        ::closedir(d);
        for (const auto& ifn : left) run_cmd("timeout 10 iw dev " + ifn + " del 2>/dev/null || true");
    }
}

} // namespace carplay::wireless
