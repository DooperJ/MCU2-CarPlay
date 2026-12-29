#include "app/wireless_link.h"

#include "common/exec.h"
#include "common/log.h"
#include "net/posix_stack.h"
#include "wireless/iap2_wireless.h"
#include "wireless/mini_dhcp_mdns.h"
#include "wireless/wifi_ap.h"

#include <algorithm>
#include <arpa/inet.h>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <future>
#include <memory>
#include <utility>

namespace carplay {

using namespace carplay::wireless;

namespace {
constexpr const char* kTag = "wl_link";
constexpr int kCallMs = 45000;           // a cold RFCOMM setup can take well over 15 s
constexpr int kBootstrapMs = 30000;
constexpr int kLingerMs = 2000;          // Bluetooth stays up this long after the invitation
constexpr int kJoinMs = 30000;           // from there to CarPlay over Wi-Fi
constexpr uint64_t kStartMs = 8000;       // to CarPlay for a phone that is on our Wi-Fi: 2 to 6 s
constexpr int kPairingMs = 60000;
constexpr uint64_t kStableMs = 30000;
constexpr uint32_t kSilenceMs = 15000;
constexpr int kMaxOverlayTries = 3;      // every one may interrupt the car's Bluetooth
constexpr int kMaxHotspotFailures = 3;
constexpr uint64_t kCheckMs = 2000;      // for something the user has to do in the car
constexpr uint64_t kWatchMs = 5000;
constexpr uint64_t kWifiGoneMs = 8000;     // the car may only be changing to another Wi-Fi
constexpr uint64_t kNotAllowedMs = 60000; // until a phone that refuses CarPlay is called again
constexpr uint64_t kUpsetMs = 10000;      // a service that goes away so soon after a call did so because of it
constexpr int64_t kResetSeconds = 20;     // the car's own reset takes some 5 s; after a longer time it slept
constexpr uint64_t kExplainMs = 30000;   // to read why the phone just paired was not added

const char* phase_text(WirelessPhase p) {
    switch (p) {
        case WirelessPhase::Off: return "off";
        case WirelessPhase::NoPhone: return "no phone";
        case WirelessPhase::Waiting: return "waiting";
        case WirelessPhase::Connecting: return "connecting";
        case WirelessPhase::Unavailable: return "unavailable";
        case WirelessPhase::Pairing: return "pairing";
    }
    return "?";
}

const char* issue_text(WirelessIssue i) {
    switch (i) {
        case WirelessIssue::None: return "";
        case WirelessIssue::BluetoothStarting: return ": waiting for the car's Bluetooth service";
        case WirelessIssue::Bluetooth: return ": the car's Bluetooth service does not respond";
        case WirelessIssue::Hotspot: return ": no access point";
        case WirelessIssue::WifiOff: return ": the car's Wi-Fi is off";
        case WirelessIssue::PhoneForgot: return ": the phone has forgotten its pairing with this car";
        case WirelessIssue::NotAllowed: return ": the phone does not allow CarPlay in this car";
        case WirelessIssue::FactoryPairing: return ": the phone is also paired with the car's own Bluetooth";
    }
    return "";
}

std::array<uint8_t, 4> ipv4_bytes(const std::string& s) {
    std::array<uint8_t, 4> out{};
    ::inet_pton(AF_INET, s.c_str(), out.data());
    return out;
}
} // namespace

// Song information arrives on a link of its own inside the session. The phone may open it again.
struct WirelessLink::Tunnel {
    Tunnel(const MfiAuth& mfi, Iap2CarPlayConfig cfg, const Hooks& hooks)
        : thread_([this, &mfi, cfg = std::move(cfg), &hooks] { run(mfi, cfg, hooks); }) {}
    ~Tunnel() {
        cancel_.store(true);
        cv_.notify_all();
        thread_.join();
    }
    void offer(std::shared_ptr<IapTunnel> stream) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            next_ = std::move(stream);
        }
        cv_.notify_all();
    }

private:
    void run(const MfiAuth& mfi, const Iap2CarPlayConfig& cfg, const Hooks& hooks) {
        while (!cancel_.load()) {
            std::shared_ptr<IapTunnel> stream;
            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait_for(lk, std::chrono::milliseconds(500), [&] { return cancel_.load() || next_; });
                stream = std::move(next_);
                next_.reset();
            }
            if (!stream || cancel_.load()) continue;
            Iap2SessionRunner runner(*stream, mfi, cfg);
            runner.set_callbacks([] { LOGI(kTag, "iAP2 tunnel ready"); }, hooks.on_now_playing, hooks.on_artwork);
            runner.run(cancel_);
            LOGI(kTag, "iAP2 tunnel ended");
        }
    }

    std::mutex mu_;
    std::condition_variable cv_;
    std::shared_ptr<IapTunnel> next_;
    std::atomic<bool> cancel_{false};
    std::thread thread_; // last: it uses the rest
};

WirelessLink::WirelessLink(const MfiAuth& mfi, AirPlayPairingStore& hap_store, AirPlayServerConfig cfg,
                           Params params, Hooks hooks)
    : mfi_(mfi), hap_store_(hap_store), cfg_([&] { cfg.peer_timeout_ms = kSilenceMs; return std::move(cfg); }()),
      params_(std::move(params)), hooks_(std::move(hooks)),
      store_path_(params_.state_dir + "/wireless_bt.properties"),
      service_(params_.bluetooth, params_.bluetooth_timing),
      car_wifi_(params_.ap_ip, cfg_.port),
      hotspot_(car_wifi_, params_.channel) {
    store_.load(store_path_);
}

WirelessLink::~WirelessLink() {
    stop();
}

void WirelessLink::start() {
    if (thread_.joinable()) return;
    stop_.store(false);
    thread_ = std::thread([this] { worker(); });
}

void WirelessLink::request_stop() {
    stop_.store(true);
    kick();
}

void WirelessLink::stop() {
    request_stop();
    if (thread_.joinable()) thread_.join();
}

void WirelessLink::kick() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        kicked_ = true;
    }
    cv_.notify_all();
}

void WirelessLink::pause(int ms) {
    std::unique_lock<std::mutex> lk(mu_);
    cv_.wait_for(lk, std::chrono::milliseconds(ms), [&] { return kicked_; });
    kicked_ = false;
}

void WirelessLink::restart_session() {
    restart_.store(true);
    kick();
}

void WirelessLink::call_now() {
    call_now_.store(true);
    kick();
}

void WirelessLink::switch_wifi_on() {
    switch_wifi_on_.store(true);
    kick();
}

void WirelessLink::connect_now() {
    connect_now_.store(true);
    kick();
}

void WirelessLink::set_pairing(bool on) {
    if (on && session_live_.load()) return;
    pairing_.store(on);
    kick();
}

bool WirelessLink::interrupted() const {
    return stop_.load() || restart_.load() || (pairing_.load() && !session_live_.load()) ||
           hooks_.permit() != LinkArbiter::Permit::Go;
}

bool WirelessLink::wait_closed(int timeout_ms) {
    std::unique_lock<std::mutex> lk(mu_);
    return cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] { return !open_; });
}

// --- Phones -----------------------------------------------------------------------------------

std::vector<PairedPhone> WirelessLink::phones() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<PairedPhone> out;
    for (const auto& d : store_.list()) out.push_back({d.name, "", kWirelessIdPrefix + format_bd_addr(d.addr)});
    return out;
}

std::string WirelessLink::current_phone_id() const {
    std::lock_guard<std::mutex> lk(mu_);
    return current_ ? kWirelessIdPrefix + format_bd_addr(*current_) : std::string();
}

void WirelessLink::forget(const std::string& id) {
    if (id.rfind(kWirelessIdPrefix, 0) != 0) return;
    const auto addr = parse_bd_addr(id.substr(std::strlen(kWirelessIdPrefix)));
    if (!addr) return;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!store_.remove(*addr)) return;
        if (!store_.save(store_path_)) LOGE(kTag, "cannot save %s", store_path_.c_str());
        forgotten_.push_back(*addr);
    }
    LOGI(kTag, "wireless phone removed at the user's request");
    kick();
}

// Not one that is blocked.
std::vector<BdAddr> WirelessLink::targets() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<BdAddr> all;
    const auto only = parse_bd_addr(params_.bt_mac);
    for (const auto& d : store_.list()) {
        if ((!only || d.addr == *only) && !blocked_.count(d.addr) && !d.forgotten) all.push_back(d.addr);
    }
    return all;
}

// The phone that worked last, otherwise one after the other.
std::optional<BdAddr> WirelessLink::next_target() {
    const std::vector<BdAddr> all = targets();
    if (all.empty()) return std::nullopt;
    auto it = last_target_ ? std::find(all.begin(), all.end(), *last_target_) : all.end();
    if (it == all.end()) return all.front();
    if (target_worked_ || ++it != all.end()) return *it;
    return all.front();
}

// --- Worker -----------------------------------------------------------------------------------

void WirelessLink::set_status(WirelessPhase phase, WirelessIssue issue, std::string phone) {
    WirelessStatus s;
    s.phase = phase;
    s.issue = issue;
    s.phone = std::move(phone);
    publish(std::move(s));
}

void WirelessLink::publish(WirelessStatus s) {
    if (s == status_) return;
    if (s.phase != status_.phase || s.issue != status_.issue) {
        LOGI(kTag, "state: %s%s", phase_text(s.phase), issue_text(s.issue));
    }
    if (s.phase != WirelessPhase::Waiting) asked_left_ = 0; // the user sees something else now
    status_ = s;
    if (hooks_.on_status) hooks_.on_status(s);
}

WirelessIssue WirelessLink::issue_of(Hotspot::Result r) {
    return r == Hotspot::Result::WifiOff ? WirelessIssue::WifiOff : WirelessIssue::Hotspot;
}

void WirelessLink::call_soon(const char* why, uint64_t delay_ms) {
    LOGI(kTag, "calling soon: %s", why);
    failures_ = 0;
    quiet_since_ = now_ms();
    next_call_ = quiet_since_ + delay_ms;
}

void WirelessLink::retry_later() {
    const uint64_t now = now_ms();
    next_call_ = now + wireless_retry_ms(++failures_, now - quiet_since_);
}

// Without it a phone cannot be called. Does nothing when it is already in place; otherwise the car's
// Bluetooth starts again.
void WirelessLink::apply_overlay() {
    if (overlay_done_ || params_.bt_overlay_script.empty() || overlay_tries_ >= kMaxOverlayTries ||
        now_ms() < next_overlay_) return;
    drop_bluetooth();
    const int rc = std::system(("sh '" + params_.bt_overlay_script + "' apply").c_str());
    overlay_done_ = rc == 0;
    ++overlay_tries_;
    next_overlay_ = now_ms() + params_.overlay_retry_ms;
    if (rc != 0) {
        LOGE(kTag, "the Bluetooth overlay could not be applied (%d), try %d of %d", rc, overlay_tries_, kMaxOverlayTries);
    }
}

// Its connections end with it. A new one usually means that the car woke up, with somebody getting in.
void WirelessLink::notice_bluetooth_restart() {
    const uint64_t server = service_.server();
    if (known_server_ == server) return;
    const bool first = !known_server_;
    known_server_ = server;
    if (first) return;
    drop_bluetooth();
    next_connect_ = 0;
    connect_failures_ = 0;
    const int64_t clock = std::time(nullptr);
    if (server == 0 || gone_at_ == 0) {
        gone_at_ = clock;
        gone_after_call_ = calls_ > 0 && now_ms() - last_call_ < kUpsetMs;
    }
    if (server == 0) return call_soon("the car's Bluetooth service has stopped");
    // A call that upsets it must not be repeated at once each time it is back.
    upsets_ = gone_after_call_ && std::abs(clock - gone_at_) <= kResetSeconds ? upsets_ + 1 : 0;
    gone_at_ = 0;
    const auto& pauses = params_.upset_pauses_ms;
    const uint64_t wait = upsets_ == 0 || pauses.empty() ? 0 : pauses[std::min(upsets_, pauses.size()) - 1];
    call_soon("the car's Bluetooth service was started again", wait);
    if (wait != 0) {
        LOGW(kTag, "it restarted right after a call, %zu times in a row: next call in %llu s", upsets_,
             static_cast<unsigned long long>(wait / 1000));
        if (!pairing_.load()) show_waiting();
    }
    hotspot_failures_ = std::min(hotspot_failures_, kMaxHotspotFailures - 1); // Wi-Fi slept as well
}

void WirelessLink::wait_for_bluetooth() {
    const uint64_t now = now_ms();
    const bool error = service_.waiting(now);
    next_call_ = now + 250;
    if (pairing_.load() && !error) {
        WirelessStatus s;
        s.phase = WirelessPhase::Pairing;
        s.issue = WirelessIssue::BluetoothStarting;
        publish(std::move(s));
        return;
    }
    pairing_.store(false);
    set_status(WirelessPhase::Unavailable, error ? WirelessIssue::Bluetooth : WirelessIssue::BluetoothStarting);
}

bool WirelessLink::ensure_bluetooth() {
    if (service_.check(now_ms()) != BluetoothService::State::Ready) return false;
    apply_overlay();
    if (bluetooth_lost()) return false; // the overlay did that: until it is ready again
    if (bsa_.is_connected()) return true;
    if (now_ms() < next_connect_) return false;
    // It has to answer as well: that takes a moment longer than accepting us.
    if (!bsa_.connect() || !bsa_.get_local_config(car_mac_, &car_name_) || car_mac_ == BdAddr{}) {
        next_connect_ = now_ms() + (++connect_failures_ < 20 ? 1000 : 10000);
        LOGE(kTag, "cannot use the car's Bluetooth service yet");
        drop_bluetooth();
        return false;
    }
    connect_failures_ = 0;
    service_.usable(now_ms());
    std::vector<PairedBtDevice> devices;
    {
        std::lock_guard<std::mutex> lk(mu_);
        devices = store_.list();
    }
    for (const auto& d : devices) if (d.has_link_key && !d.forgotten) bsa_.add_device_link_key(d);
    return true;
}

void WirelessLink::drop_bluetooth() {
    if (bsa_.is_connected()) bsa_.disconnect();
}

// Says so during a session. A session that ends and comes back is still the same time.
void WirelessLink::tell_about_slow_wifi(bool session) {
    if (session) {
        const bool slow = hotspot_.slowed_by_wifi();
        if (slow && !slow_wifi_) ++slow_wifi_times_;
        slow_wifi_ = slow;
    }
    const int tell = session && slow_wifi_ ? slow_wifi_times_ : 0;
    if (tell != std::exchange(slow_wifi_told_, tell) && hooks_.on_slow_wifi) hooks_.on_slow_wifi(tell);
}

void WirelessLink::close_hotspot() {
    dhcp_.reset();
    hotspot_.stop();
}

// The car would keep calling this phone with a link key of its own. Its entry only does no harm if it
// has the very key we use.
bool WirelessLink::blocked(const PairedBtDevice& dev) {
    if (!params_.factory) return false;
    const std::string addr = format_bd_addr(dev.addr);
    const auto listed = params_.factory->paired(addr);
    const bool same = listed == FactoryBluetooth::Listed::Yes && dev.has_link_key &&
                      params_.factory->same_key(addr, hex_encode(dev.link_key.data(), dev.link_key.size()));
    LOGI(kTag, "phone %s in the car's own Bluetooth list: %s%s", mask_bt_address(addr).c_str(), listed_text(listed),
         same ? ", with the same key as ours" : listed == FactoryBluetooth::Listed::Yes ? ", with another key" : "");
    if (listed != FactoryBluetooth::Listed::Yes || same) return false;
    std::string name = dev.name;
    for (const auto& p : params_.factory->phones()) if (p.address == addr && !p.name.empty()) name = p.name;
    blocked_[dev.addr] = {name, 0};
    last_blocked_ = dev.addr;
    next_blocked_check_ = now_ms() + 1000;
    return true;
}

void WirelessLink::show_blocked() {
    const auto it = blocked_.find(last_blocked_);
    set_status(WirelessPhase::Unavailable, WirelessIssue::FactoryPairing,
               (it != blocked_.end() ? it : blocked_.begin())->second.name);
}

void WirelessLink::show_waiting() {
    if (blocked_.empty()) set_status(WirelessPhase::Waiting);
    else show_blocked();
}

void WirelessLink::note_forgotten(const BdAddr& addr) {
    LOGW(kTag, "phone %s has forgotten its pairing with this car: not called any more", mask_bt_address(format_bd_addr(addr)).c_str());
    close_hotspot(); // it knows the password and would stay on it for nothing
    std::lock_guard<std::mutex> lk(mu_);
    if (auto dev = store_.find(addr)) {
        dev->forgotten = true;
        store_.upsert(*dev);
        if (!store_.save(store_path_)) LOGE(kTag, "cannot save %s", store_path_.c_str());
    }
}

std::optional<PairedBtDevice> WirelessLink::forgotten_phone() const {
    std::lock_guard<std::mutex> lk(mu_);
    for (const auto& d : store_.list()) if (d.forgotten) return d;
    return std::nullopt;
}

bool WirelessLink::call_forgotten_again() {
    bool any = false;
    std::lock_guard<std::mutex> lk(mu_);
    for (auto d : store_.list()) {
        if (!d.forgotten) continue;
        d.forgotten = false;
        store_.upsert(d);
        any = true;
    }
    if (any) {
        LOGI(kTag, "the user wants a phone called that had forgotten this car");
        store_.save(store_path_);
        if (bsa_.is_connected()) for (const auto& d : store_.list()) if (d.has_link_key) bsa_.add_device_link_key(d);
    }
    return any;
}

void WirelessLink::check_blocked() {
    if (blocked_.empty() || now_ms() < next_blocked_check_) return;
    next_blocked_check_ = now_ms() + 1000;
    for (auto it = blocked_.begin(); it != blocked_.end();) {
        const std::string addr = format_bd_addr(it->first);
        const bool gone = params_.factory->paired(addr) == FactoryBluetooth::Listed::No;
        it->second.clear = gone ? it->second.clear + 1 : 0;
        if (it->second.clear < 2) { ++it; continue; } // the service may just be restarting
        LOGI(kTag, "phone %s was removed from the car's own Bluetooth; it has to be paired here again",
             mask_bt_address(addr).c_str());
        if (bsa_.is_connected()) bsa_.remove_device(it->first);
        {
            // "Forget" on the phone means this car altogether, so our key is of no use any more.
            std::lock_guard<std::mutex> lk(mu_);
            if (store_.remove(it->first) && !store_.save(store_path_)) LOGE(kTag, "cannot save %s", store_path_.c_str());
        }
        it = blocked_.erase(it);
        next_call_ = 0;
        if (hooks_.on_unblocked) hooks_.on_unblocked(kWirelessIdPrefix + addr);
    }
}

// Why the car's Bluetooth chip lost or refused connections lately, in its own words.
void WirelessLink::log_bluetooth_reasons(uint64_t since_ms) {
    const std::string out = run_output(
        "tail -c 60000 /var/log/bsa_server/current 2>/dev/null | grep -aoE 'Reason : 0x[0-9a-fA-F]+ \\([^)]*\\)' "
        "| tail -n 4 | uniq -c | tr -s ' \n' ' '", 400);
    LOGI(kTag, "call ended after %llu ms with status %u; last disconnect reasons of the Bluetooth chip:%s",
         static_cast<unsigned long long>(now_ms() - since_ms), bsa_.last_open_status(), out.empty() ? " none" : out.c_str());
}

void WirelessLink::worker() {
    using Permit = LinkArbiter::Permit;
    bool held = false;
    while (!stop_.load()) {
        restart_.store(false);
        const Permit permit = hooks_.permit();
        if (permit == Permit::Off) {
            pairing_.store(false);
            close_hotspot();
            drop_bluetooth();
            blocked_.clear();
            hotspot_failures_ = 0;
            failures_ = 0;
            next_call_ = 0;
            overlay_done_ = false;
            overlay_tries_ = 0;
            next_overlay_ = next_connect_ = 0;
            connect_failures_ = 0;
            known_server_.reset();
            was_off_ = true;
            set_status(WirelessPhase::Off);
            pause(250);
            continue;
        }
        if (switch_wifi_on_.exchange(false)) {
            if (car_wifi_.switch_wifi_on([this] { return stop_.load(); })) call_soon("the car's Wi-Fi was switched on");
            else if (hooks_.on_wifi_stays_off) hooks_.on_wifi_stays_off();
        }
        if (std::exchange(was_off_, false)) call_soon("wireless is on");
        notice_bluetooth_restart();
        // Whoever pulls the cable is in the car with the phone: call at once.
        if (std::exchange(held, permit == Permit::Hold) && permit == Permit::Go) {
            hotspot_failures_ = 0;
            call_soon("the cable is gone");
        }
        std::vector<BdAddr> forgotten;
        {
            std::lock_guard<std::mutex> lk(mu_);
            forgotten.swap(forgotten_);
        }
        if (!forgotten.empty()) close_hotspot(); // the phone would stay on it
        for (const auto& a : forgotten) {
            blocked_.erase(a);
            if (bsa_.is_connected()) bsa_.remove_device(a);
        }

        if (pairing_.load()) {
            run_pairing();
            continue;
        }
        if (permit == Permit::Go) check_blocked();
        // Only if there is nobody else to call: every try may cost the car its Bluetooth for a moment.
        if (permit == Permit::Go && connect_now_.load() && targets().empty()) call_forgotten_again();
        const auto target = next_target();
        if (!target) {
            const auto forgot = forgotten_phone();
            if (forgot && blocked_.empty()) set_status(WirelessPhase::Unavailable, WirelessIssue::PhoneForgot, forgot->name);
            else if (!blocked_.empty() && permit == Permit::Go) show_blocked();
            else set_status(WirelessPhase::NoPhone);
            pause(250);
            continue;
        }
        const bool asked = connect_now_.exchange(false), opened = call_now_.exchange(false);
        if (asked || opened) {
            if (asked) {
                call_soon("the user asked for it");
                asked_left_ = targets().size();
            } else if (upsets_ > 1) {
                // The car's Bluetooth needs its rest.
            } else if (next_call_ > now_ms() + 500) {
                call_soon("the user is looking", 500);
            } else {
                quiet_since_ = now_ms();
            }
            if (hotspot_failures_ >= kMaxHotspotFailures) {
                LOGI(kTag, "the user is looking: one more try for the access point");
                hotspot_failures_ = kMaxHotspotFailures - 1;
            }
        }
        if (permit == Permit::Go && hotspot_failures_ >= kMaxHotspotFailures) {
            set_status(WirelessPhase::Unavailable, WirelessIssue::Hotspot);
            pause(250);
            continue;
        }
        if (permit == Permit::Hold || now_ms() < next_call_) {
            if (permit == Permit::Hold) set_status(WirelessPhase::Waiting);
            else if (status_.phase != WirelessPhase::Unavailable || status_.issue == WirelessIssue::FactoryPairing) show_waiting();
            pause(250);
            continue;
        }
        run_session(*target);
    }
    close_hotspot();
    drop_bluetooth();
    LOGI(kTag, "wireless link stopped");
}

void WirelessLink::run_pairing() {
    if (!ensure_bluetooth()) {
        wait_for_bluetooth();
        pause(250);
        return;
    }
    WirelessStatus shown;
    shown.phase = WirelessPhase::Pairing;
    shown.car_name = car_name_;
    if (params_.factory) {
        const auto known = params_.factory->phones();
        for (const auto& p : known) shown.phone += (shown.phone.empty() ? "" : "、") + (p.name.empty() ? "iPhone" : p.name);
        LOGI(kTag, "pairing opened; the car's own Bluetooth knows %zu phone(s)", known.size());
    }
    publish(shown);
    if (const auto forgot = forgotten_phone()) bsa_.remove_device(forgot->addr); // its old key would be in the way
    const auto dev = bsa_.listen_for_pair(
        std::nullopt, kPairingMs,
        [this] { return stop_.load() || !pairing_.load() || hooks_.permit() == LinkArbiter::Permit::Off || bluetooth_lost(); },
        [this, shown](const std::string&, const std::string& code) {
            // On a Bluetooth thread while this one waits: status_ is not touched.
            WirelessStatus s = shown;
            s.passkey = code;
            hooks_.on_status(s);
        });
    if (!dev && pairing_.load() && bluetooth_lost()) {
        LOGW(kTag, "the car's Bluetooth service went away during pairing: starting over when it is back");
        return;
    }
    const bool wanted = pairing_.exchange(false);
    LOGI(kTag, "pairing ended: %s", dev ? "paired with a phone" : wanted ? "no phone" : "cancelled");
    // Two pairings of one phone with this car cannot both work. Ours is not kept then: the user is told
    // to remove the other one, on the phone as well, which ends both.
    const bool twice = dev && blocked(*dev);
    if (twice) {
        // Neither another phone's CarPlay nor an older problem may cover the explanation.
        next_call_ = now_ms() + kExplainMs;
        hotspot_failures_ = 0;
    }
    if (dev && !twice) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            store_.upsert(*dev);
            if (!store_.save(store_path_)) LOGE(kTag, "cannot save %s", store_path_.c_str());
        }
        blocked_.erase(dev->addr);
        hotspot_failures_ = 0;
        last_target_ = dev->addr;
        target_worked_ = true;
        call_soon("a phone was paired");
    }
    if ((dev || wanted) && !twice && hooks_.on_pairing_done) hooks_.on_pairing_done(dev.has_value());
    // Gives pairing requests back to the car's own Bluetooth screen, and reloads the Link Keys.
    drop_bluetooth();
    status_ = WirelessStatus{}; // whatever comes next is news
    status_.phase = WirelessPhase::Pairing;
}

void WirelessLink::run_session(const BdAddr& target) {
    if (last_target_ != target) target_worked_ = false;
    last_target_ = target;
    PairedBtDevice device;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto& d : store_.list()) if (d.addr == target) device = d;
    }
    const auto unavailable = [&](WirelessIssue issue) {
        retry_later();
        set_status(WirelessPhase::Unavailable, issue);
    };
    const auto cancelled = [this] { return interrupted(); };

    // 1. Everything that would stop us later on, before the phone is bothered.
    if (service_.check(now_ms()) != BluetoothService::State::Ready) return wait_for_bluetooth();
    if (blocked(device)) return show_blocked();
    const Hotspot::Result possible = hotspot_.check();
    if (possible != Hotspot::Result::Ready) {
        if (status_.issue != issue_of(possible)) LOGW(kTag, "not calling the phone: %s", hotspot_result_text(possible));
        next_call_ = now_ms() + kCheckMs;
        set_status(WirelessPhase::Unavailable, issue_of(possible));
        return;
    }
    if (!ensure_bluetooth()) return wait_for_bluetooth();
    // The car's own Bluetooth works with the same service and may have replaced it meanwhile.
    if (device.has_link_key) bsa_.add_device_link_key(device);

    {
        std::lock_guard<std::mutex> lk(mu_);
        open_ = true;
    }
    const auto closed = [this] {
        {
            std::lock_guard<std::mutex> lk(mu_);
            open_ = false;
            current_.reset();
        }
        cv_.notify_all();
    };

    // 2. Call the phone. Only one that answers is worth an access point.
    show_waiting();
    const uint64_t called = now_ms();
    LOGI(kTag, "call %d to phone %s", ++calls_, mask_bt_address(format_bd_addr(target)).c_str());
    if (params_.lost_key.mark) params_.lost_key.mark();
    if (!bsa_.open_rfcomm(target, kAppleIap2PhoneServerUuid, kCallMs,
                          [this] { return interrupted() || bluetooth_lost(); })) {
        closed();
        last_call_ = now_ms();
        const bool forgot = !interrupted() && params_.lost_key.lost && params_.lost_key.lost(target, cancelled);
        if (forgot) {
            note_forgotten(target);
            connect_now_.store(false); // this was the answer
            asked_left_ = 0;
            target_worked_ = false;
            next_call_ = now_ms() + 1000;
            return;
        }
        if (interrupted()) {
            LOGI(kTag, "call broken off");
            next_call_ = 0;
            return;
        }
        if (bluetooth_lost()) {
            LOGI(kTag, "call broken off: the car's Bluetooth service went away");
            return;
        }
        log_bluetooth_reasons(called);
        // Usually the phone is away. A fresh connection now and then, in case it is ours that is broken.
        if (++bt_failures_ % 10 == 0) drop_bluetooth();
        target_worked_ = false;
        retry_later();
        if (connect_now_.exchange(false)) asked_left_ = targets().size(); // asked during this very call
        if (asked_left_ > 0) {
            if (--asked_left_ > 0) next_call_ = now_ms();
            else if (hooks_.on_no_answer) hooks_.on_no_answer();
        }
        LOGI(kTag, "the phone does not answer; next call in %llu s",
             static_cast<unsigned long long>((next_call_ - now_ms() + 999) / 1000));
        return;
    }
    bt_failures_ = 0;
    upsets_ = 0;
    LOGI(kTag, "the phone answered after %llu ms", static_cast<unsigned long long>(now_ms() - called));
    {
        std::lock_guard<std::mutex> lk(mu_);
        current_ = target;
    }
    set_status(WirelessPhase::Connecting);

    // 3. The access point, with DHCP (no router/DNS, so the phone keeps using its mobile data).
    const uint64_t asked = now_ms();
    const Hotspot::Result hotspot = hotspot_.ensure(cancelled);
    if (hotspot != Hotspot::Result::Ready) {
        LOGE(kTag, "no access point after %llu ms: %s", static_cast<unsigned long long>(now_ms() - asked),
             hotspot_result_text(hotspot));
        bsa_.close_rfcomm();
        closed();
        if (hotspot == Hotspot::Result::Cancelled) { next_call_ = 0; return; }
        if (hotspot == Hotspot::Result::Failed && ++hotspot_failures_ >= kMaxHotspotFailures) {
            LOGE(kTag, "%d failures in a row: no more tries until the user looks", hotspot_failures_);
        }
        if (hotspot == Hotspot::Result::Failed) return unavailable(WirelessIssue::Hotspot);
        // The user has to do something about the car's Wi-Fi. Step 1 waits for it without calling the phone.
        next_call_ = now_ms() + kCheckMs;
        return set_status(WirelessPhase::Unavailable, issue_of(hotspot));
    }
    hotspot_failures_ = 0;
    const WifiApInfo info = hotspot_.info();
    const std::string dev_id = format_bd_addr(info.bssid);

    if (!dhcp_ || dhcp_for_ != hotspot_.generation() || !dhcp_->is_running()) {
        dhcp_for_ = hotspot_.generation();
        DhcpConfig dcfg;
        dcfg.ifname = info.ifname;
        dcfg.server_ip = ipv4_bytes(info.ip_address);
        dhcp_.reset();
        dhcp_ = std::make_unique<MiniDhcpServer>(dcfg);
        if (!dhcp_->start([this](const std::string&, const std::string& ip) {
                LOGI(kTag, "phone joined with address %s", ip.c_str());
                joined_at_.store(now_ms());
            })) {
            LOGE(kTag, "no DHCP server on %s", info.ifname.c_str());
            dhcp_.reset();
            bsa_.close_rfcomm();
            closed();
            return unavailable(WirelessIssue::Hotspot);
        }
    }

    MdnsConfig mcfg;
    mcfg.ifname = info.ifname;
    mcfg.port = cfg_.port;
    mcfg.ipv4 = ipv4_bytes(info.ip_address);
    mcfg.device_id = dev_id;
    mcfg.pairing_id = hap_store_.identity().pairing_id;
    mcfg.public_key_hex = hap_store_.identity().public_key_hex();
    mcfg.srcvers = cfg_.source_version;
    MiniMdnsAdvertiser mdns(mcfg);
    // The invitation carries our address as well, so this one is not essential.
    if (!mdns.start()) LOGW(kTag, "no mDNS; the phone has to rely on the invitation");

    // 4. The AirPlay server there.
    Iap2WirelessConfig wcfg;
    wcfg.bt_mac = car_mac_;
    wcfg.wifi_ssid = info.ssid;
    wcfg.wifi_passphrase = info.passphrase;
    wcfg.wifi_bssid = info.bssid;
    wcfg.wifi_channel = static_cast<uint8_t>(hotspot_.channel()); // it may have moved since it was made
    wcfg.wifi_ip = info.ip_address;
    wcfg.airplay_port = cfg_.port;
    wcfg.device_identifier = dev_id;
    wcfg.airplay_pubkey_hex = hap_store_.identity().public_key_hex();
    wcfg.airplay_source_version = cfg_.source_version;

    Iap2CarPlayConfig tunnel_cfg;
    tunnel_cfg.wireless = Iap2WirelessBootstrap::tunnel_frames(wcfg);
    tunnel_cfg.motion = hooks_.motion;
    auto tunnel = std::make_unique<Tunnel>(mfi_, std::move(tunnel_cfg), hooks_);
    AirPlayCallbacks cbs = hooks_.session;
    cbs.on_iap_tunnel = [t = tunnel.get()](std::shared_ptr<IapTunnel> stream) { t->offer(std::move(stream)); };

    PosixNetStack net(info.ip_address);
    AirPlayServerConfig server_cfg = cfg_;
    server_cfg.bluetooth_id = format_bd_addr(car_mac_);
    AirPlayServer airplay(net, mfi_, hap_store_, server_cfg, std::move(cbs));
    airplay.update_device_id(dev_id);
    const Display d = hooks_.display();
    airplay.configure_display(d.size, d.fps, d.hevc, d.dock);
    net.set_tick([&airplay] { airplay.poll_timers(now_ms()); }, 5);
    net.start();
    std::promise<bool> listening;
    net.post([&] { listening.set_value(airplay.start_listening()); });
    const bool ready = listening.get_future().get();
    if (ready) hooks_.on_server(&airplay);

    // 5. Hand the phone over to Wi-Fi.
    bool invited = false;
    bool not_allowed = false;
    bool was_live = false;
    bool invite_again = false;
    bool to_5ghz = false; // we end the session to get off 2.4 GHz
    uint64_t live_since = 0;
    if (ready) {
        BsaRfcommStream stream(bsa_);
        Iap2WirelessBootstrap boot(stream, mfi_, wcfg);
        invited = boot.run(cancelled, kBootstrapMs, kLingerMs);
        LOGI(kTag, "invitation: sent=%d id=%d auth=%d wifi=%d start=%d (%llu ms after the phone answered)", invited ? 1 : 0,
             boot.identified() ? 1 : 0, boot.authenticated() ? 1 : 0, boot.wifi_config_sent() ? 1 : 0,
             boot.carplay_start_sent() ? 1 : 0, static_cast<unsigned long long>(now_ms() - asked));
        not_allowed = boot.not_allowed() && !interrupted();
        invited = invited && !not_allowed;
    } else {
        LOGE(kTag, "the AirPlay server did not start");
    }
    bsa_.close_rfcomm();
    if (invited) {
        const uint64_t sent = now_ms(), deadline = sent + kJoinMs;
        // A phone that joined too late has missed the invitation: it is there, but nothing happens.
        const auto missed = [&] {
            const uint64_t joined = joined_at_.load();
            return joined >= asked && now_ms() - std::max(joined, sent) >= kStartMs;
        };
        while (!interrupted() && !airplay.is_session_active() && now_ms() < deadline && !missed()) pause(100);
        if (airplay.is_session_active()) {
            was_live = true;
            missed_ = 0;
            live_since = now_ms();
            session_live_.store(true);
            // Everything runs over Wi-Fi from here on.
            bsa_.close_acl(target);
            LOGI(kTag, "wireless CarPlay is running");
            tell_about_slow_wifi(true);
            uint64_t next_watch = now_ms() + kWatchMs;
            uint64_t stranded_since = 0;
            while (!interrupted() && airplay.is_session_active()) {
                pause(100);
                if (now_ms() < next_watch) continue;
                if (!hotspot_.watch()) break;
                tell_about_slow_wifi(true);
                // A phone cannot follow from one band to the other without losing CarPlay for some 15 s;
                // calling it again is faster.
                if (!hotspot_.stranded()) stranded_since = 0;
                else if (stranded_since == 0) stranded_since = now_ms();
                else if (now_ms() - stranded_since >= kWifiGoneMs && !(hooks_.in_call && hooks_.in_call())) {
                    LOGI(kTag, "the car's 2.4 GHz Wi-Fi is gone: reconnecting on 5 GHz");
                    if (hooks_.on_back_to_5ghz) hooks_.on_back_to_5ghz();
                    to_5ghz = true;
                    break;
                }
                next_watch = now_ms() + kWatchMs;
            }
            tell_about_slow_wifi(false);
            LOGI(kTag, "wireless CarPlay ended after %llu s (%s)",
                 static_cast<unsigned long long>((now_ms() - live_since) / 1000),
                 interrupted() || to_5ghz ? "by us" : airplay.is_session_active() ? "access point lost" : "by the phone");
        } else if (!interrupted()) {
            invite_again = missed() && now_ms() < deadline;
            LOGW(kTag, "the phone took the invitation but did not start CarPlay within %llu s%s",
                 static_cast<unsigned long long>((now_ms() - sent) / 1000), invite_again ? ", although it is on our Wi-Fi" : "");
            hotspot_.watch();
        }
    }

    // 6. Tear down, except for the access point: first nobody may call the server any more, then its I/O thread ends, then its
    // session, and with that the tunnel's thread, which still uses the network stack.
    hooks_.on_server(nullptr);
    net.stop();
    airplay.stop_listening();
    tunnel.reset();
    session_live_.store(false);
    closed();
    if (not_allowed) set_status(WirelessPhase::Unavailable, WirelessIssue::NotAllowed, device.name);
    else if (ready) set_status(WirelessPhase::Waiting);
    else set_status(WirelessPhase::Unavailable, WirelessIssue::Hotspot);

    const bool ours_to_end = to_5ghz || restart_.load() || hooks_.permit() != LinkArbiter::Permit::Go;
    target_worked_ = was_live || (target_worked_ && ours_to_end);
    if (not_allowed) {
        next_call_ = now_ms() + kNotAllowedMs;
    } else if (invite_again && ++missed_ <= 2) {
        call_soon("the phone missed the invitation");
    } else if (ours_to_end) { // nothing went wrong
        next_call_ = 0;
    } else if (was_live && now_ms() - live_since >= kStableMs) {
        call_soon("the phone may come right back", 1000);
    } else {
        retry_later();
    }
}

} // namespace carplay
