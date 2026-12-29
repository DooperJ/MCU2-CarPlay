#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace carplay::wireless {

struct WifiApInfo {
    std::string ifname;
    std::string ssid;
    std::string passphrase;
    std::array<uint8_t, 6> bssid{};
    uint8_t channel = 0; // the one it was really on when it came up
    std::string ip_address;
};

int channel_to_freq_mhz(int channel);

// The channel an interface is on according to the Wi-Fi chip, 0 = unknown. What iw says about the car's
// Wi-Fi client comes from the other side's beacons and has been wrong (36 for a network on 149).
int wifi_chip_channel(const std::string& ifname);
int parse_wl_chanspec(const std::string& wl_chanspec);
bool parse_wl_bss_down(const std::string& wl_bss); // of `wl bss`: the chip itself says that it is off

// A plain access point next to the car's own Wi-Fi client, run by the factory wpa_supplicant over D-Bus
// (loads libdbus-1.so.3 at run time). Single steps only; when to do what is up to Hotspot.
//
// Not a P2P group: the car's connmand 1.37 crashes when one starts, and the restarted one may be unable
// to use Wi-Fi at all until the chip is reset. It ignores interfaces whose name begins with "vtap".
class WifiAp {
public:
    WifiAp() = default;
    ~WifiAp();

    WifiAp(const WifiAp&) = delete;
    WifiAp& operator=(const WifiAp&) = delete;

    // Asks for `channel`; while the car is connected to a Wi-Fi, the chip puts it on that one's channel.
    // Configures `ip_addr`/24 and admits what CarPlay needs on its interface: DHCP, mDNS, AirPlay
    // (`airplay_port` and the port range of PosixNetStack). Anything else is up to the factory firewall.
    // A failure is not undone: see error(), then remove().
    bool create(int channel, const std::string& ip_addr, uint16_t airplay_port);
    const std::string& error() const { return error_; }

    // Whatever is left of it, also of a run that was killed.
    void remove();
    // P2P groups left behind by an earlier version that was killed.
    void remove_old_groups();

    // wpa_supplicant runs it and the chip sends it. One minute after the car joined a Wi-Fi that names another
    // country, the kernel may switch the access point off without telling wpa_supplicant (seen in the car).
    bool exists();
    const WifiApInfo& info() const { return info_; }

private:
    struct Entry { // of a{sv}
        const char* key;
        std::string text;
        int number = 0; // if there is no text
    };
    bool load_dbus();
    bool connect();
    bool fail(std::string why);
    // The reply, to unref; null if there was an error, which is in `error` then.
    void* send(void* request, int timeout_ms, std::string* error);
    bool call(const std::string& path, const char* iface, const char* method, const std::string& object_arg,
              std::string* error);
    // Returns the object path in the answer, "" if there is none.
    std::string call_dict(const std::string& path, const char* iface, const char* method,
                          const std::vector<Entry>& args, std::string* error);
    std::string find_interface(const std::string& ifname); // its object path
    void* get_property(const std::string& path, const char* iface, const char* prop); // DBusMessage*, to unref
    std::string get_string(const std::string& path, const char* iface, const char* prop);
    std::vector<std::string> interfaces();
    bool install_ip_and_firewall(const std::string& ifname, const std::string& ip_addr, uint16_t airplay_port);
    void remove_firewall();
    void shorten_scans();
    void restore_scans();

    void* dl_dbus_ = nullptr;
    struct DbusApi;
    DbusApi* dbus_ = nullptr;
    void* conn_ = nullptr; // DBusConnection*

    std::string factory_scan_times_; // while they are changed
    std::vector<std::string> firewall_rules_; // as installed, without the -A/-D
    std::string error_;
    std::string path_;              // of its interface
    WifiApInfo info_;
};

} // namespace carplay::wireless
