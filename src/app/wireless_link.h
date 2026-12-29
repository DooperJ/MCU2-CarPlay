#pragma once

// The wireless side of carplayd: calls the paired iPhone over Bluetooth, has a 5 GHz access point for it
// once it answers (see Hotspot), and runs an AirPlayServer there on real sockets (PosixNetStack).
//
//   BsaClient (RFCOMM) -> Iap2WirelessBootstrap (iAP2, Wi-Fi credentials, CarPlayStartSession)
//   Hotspot + MiniDhcpServer + MiniMdnsAdvertiser -> AirPlayServer -> IapTunnel (song information)
//
// A phone that is also paired with the car's own Bluetooth is not called: the user is asked to remove
// it there and on the phone, and then to pair it here.
//
// One worker thread does all of it, over and over: while the phone is away it is called at growing
// intervals. They start anew, with a call at once, when somebody seems to be there: the car woke up (its
// Bluetooth starts again), the user opened the card or asked for it, or the cable was pulled. Whether it may work at all is asked of Hooks::permit (see LinkArbiter), also in the middle
// of things, so it gives way to the cable within a fraction of a second.

#include "airplay/airplay_session.h"
#include "airplay/hap_crypto.h"
#include "app/link_arbiter.h"
#include "apple/iap2_session.h"
#include "apple/mfi_auth.h"
#include "common/link_phase.h"
#include "config/phone_book.h"
#include "tesla/factory_bluetooth.h"
#include "wireless/bluetooth_service.h"
#include "wireless/bsa_client.h"
#include "wireless/hotspot.h"
#include "wireless/lost_key.h"
#include "wireless/mini_dhcp_mdns.h"

#include <atomic>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace carplay {

class WirelessLink {
public:
    struct Params {
        std::string state_dir = "/home/thirdparty/carplay/state";
        std::string bt_mac;            // only ever call this phone; empty = any paired one
        std::string bt_overlay_script; // run once before Bluetooth is used; empty = none
        int channel = 149;             // 5 GHz, no radar; the car's own Wi-Fi may force another one
        std::string ap_ip = "192.168.77.1";
        const FactoryBluetooth* factory = nullptr; // optional: the car's own pairings
        wireless::BluetoothService::Probe bluetooth = wireless::BluetoothService::car();
        wireless::BluetoothService::Timing bluetooth_timing = {};
        uint64_t overlay_retry_ms = 60000;
        wireless::LostKeyCheck lost_key = wireless::LostKeyCheck::car();
        // The car's Bluetooth restarting right after a call, again and again: the pauses before the next one.
        std::vector<uint64_t> upset_pauses_ms = {0, 15000, 60000, 300000};
    };
    struct Display {
        PhysicalSizeMm size;
        int fps = 60;
        bool hevc = false;
        DockPosition dock = DockPosition::Auto;
    };
    // Called on the worker or an I/O thread.
    struct Hooks {
        std::function<LinkArbiter::Permit()> permit;
        std::function<Display()> display; // asked before every session
        AirPlayCallbacks session;
        std::function<void(AirPlayServer*)> on_server; // null before the server goes away
        std::function<void(const WirelessStatus&)> on_status;
        std::function<void(bool added)> on_pairing_done; // not after set_pairing(false)
        std::function<bool()> in_call; // over CarPlay: not to be interrupted
        std::function<void()> on_back_to_5ghz; // the session is interrupted for that
        std::function<void()> on_wifi_stays_off; // after switch_wifi_on()
        std::function<void()> on_no_answer; // after connect_now(): no phone answered
        // CarPlay shares a 2.4 GHz channel with the car's Wi-Fi: counts the times; 0 = not (any more)
        std::function<void(int time)> on_slow_wifi;
        std::function<void(const std::string& id)> on_unblocked; // removed from the car: pair it again here
        std::function<void(const NowPlayingInfo&)> on_now_playing;
        std::function<void(const Bytes&)> on_artwork;
        CarMotionSource motion; // optional, see Iap2CarPlayConfig
    };

    WirelessLink(const MfiAuth& mfi, AirPlayPairingStore& hap_store, AirPlayServerConfig cfg,
                 Params params, Hooks hooks);
    ~WirelessLink();

    WirelessLink(const WirelessLink&) = delete;
    WirelessLink& operator=(const WirelessLink&) = delete;

    void start();
    void request_stop(); // does not wait
    void stop();

    // Any thread:
    void restart_session();       // reconnect, e.g. with new display settings
    void call_now();              // the user is looking: do not sit out the pause between calls
    void switch_wifi_on();        // the car's; the user asked for it
    void connect_now();           // the user asked for it, and hears if no phone answers
    // Makes the car visible to new phones for a minute, or stops that. Ignored during a session.
    void set_pairing(bool on);
    std::vector<PairedPhone> phones() const; // only their wireless side
    std::string current_phone_id() const; // "" unless a phone is being connected or is connected
    void forget(const std::string& id);
    // Waits until no wireless session is in the phone's way. False on timeout.
    bool wait_closed(int timeout_ms);

private:
    struct Tunnel; // the iAP2 link inside a session
    using BdAddr = wireless::BdAddr;

    void worker();
    void run_session(const BdAddr& target);
    void run_pairing();
    // Connected to the car's Bluetooth service. False = not yet: see wait_for_bluetooth().
    bool ensure_bluetooth();
    void wait_for_bluetooth(); // shows it, and comes back soon
    void apply_overlay();
    void notice_bluetooth_restart();
    bool bluetooth_lost() const { return known_server_ && service_.server() != *known_server_; }
    void call_soon(const char* why, uint64_t delay_ms = 0);
    void retry_later(); // after a failure
    std::vector<BdAddr> targets() const; // whom to call
    bool blocked(const wireless::PairedBtDevice& dev); // also paired with the car's own Bluetooth?
    void check_blocked();
    void note_forgotten(const BdAddr& addr); // by the phone
    bool call_forgotten_again();             // the user wants it: once more
    std::optional<wireless::PairedBtDevice> forgotten_phone() const;
    void show_blocked();
    void show_waiting(); // or what the user has to do for a blocked phone, while others are called
    void close_hotspot();
    void tell_about_slow_wifi(bool session);
    void log_bluetooth_reasons(uint64_t since_ms);
    static WirelessIssue issue_of(wireless::Hotspot::Result r);
    void drop_bluetooth();
    std::optional<BdAddr> next_target();
    void set_status(WirelessPhase phase, WirelessIssue issue = WirelessIssue::None, std::string phone = "");
    void publish(WirelessStatus s);
    void pause(int ms); // or until something changes
    void kick();
    bool interrupted() const; // whatever is under way must end now

    const MfiAuth& mfi_;
    AirPlayPairingStore& hap_store_;
    const AirPlayServerConfig cfg_;
    const Params params_;
    const Hooks hooks_;
    const std::string store_path_;

    std::thread thread_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> restart_{false};
    std::atomic<bool> pairing_{false};
    std::atomic<bool> call_now_{false};
    std::atomic<bool> connect_now_{false};
    std::atomic<bool> switch_wifi_on_{false};
    std::atomic<bool> session_live_{false};

    mutable std::mutex mu_;
    std::condition_variable cv_;
    bool kicked_ = false;
    bool open_ = false; // a session exists or is being set up
    wireless::WirelessBtStore store_;
    std::optional<BdAddr> current_;
    std::vector<BdAddr> forgotten_; // for the worker to tell bsa_server

    // Worker thread only
    wireless::BsaClient bsa_;
    wireless::BluetoothService service_;
    std::optional<uint64_t> known_server_; // the service bsa_ belongs to
    uint64_t next_connect_ = 0;
    int connect_failures_ = 0; // with this service
    bool overlay_done_ = false;
    int overlay_tries_ = 0;
    uint64_t next_overlay_ = 0;
    bool was_off_ = true;
    uint64_t quiet_since_ = 0; // call_soon() was called last
    size_t asked_left_ = 0;    // phones to try before the user hears that none answers
    BdAddr car_mac_{};
    std::string car_name_;
    std::optional<BdAddr> last_target_;
    bool target_worked_ = false;
    int failures_ = 0;
    int bt_failures_ = 0;
    uint64_t last_call_ = 0; // when the last failed one ended
    bool gone_after_call_ = false; // the car's Bluetooth service, the last time it went away
    int64_t gone_at_ = 0;          // by the clock: the car may have slept meanwhile
    size_t upsets_ = 0;            // in a row
    int missed_ = 0; // invitations in a row that a phone on our Wi-Fi did not follow
    int hotspot_failures_ = 0; // in a row; too many = wait for the user
    int calls_ = 0;
    uint64_t next_call_ = 0;
    struct Blocked {
        std::string name;
        int clear = 0; // how often in a row it was not in the car's list any more
    };
    std::map<BdAddr, Blocked> blocked_;
    BdAddr last_blocked_{}; // the one to tell the user about
    uint64_t next_blocked_check_ = 0;
    wireless::CarHotspotBackend car_wifi_;
    wireless::Hotspot hotspot_;
    bool slow_wifi_ = false;
    int slow_wifi_times_ = 0, slow_wifi_told_ = 0;
    std::unique_ptr<wireless::MiniDhcpServer> dhcp_; // as long as the access point is up
    std::atomic<uint64_t> joined_at_{0};             // a phone got its address last
    int dhcp_for_ = 0;                               // its generation
    WirelessStatus status_;
};

} // namespace carplay
