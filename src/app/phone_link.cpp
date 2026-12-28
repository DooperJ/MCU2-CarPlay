#include "app/phone_link.h"
#include "apple/lockdown.h"
#include "common/log.h"

#include <unistd.h>

namespace carplay {

namespace {
constexpr const char* kTag = "phone";
constexpr int kMaxFailures = 5; // in a row
constexpr uint64_t kRetryMs = 500; // doubles each time
constexpr uint64_t kStableMs = 30000;
} // namespace

PhoneLink::PhoneLink(const MfiAuth& mfi, SendFn send) : mfi_(mfi), send_(std::move(send)) {}

PhoneLink::~PhoneLink() {
    stop();
}

void PhoneLink::set_callbacks(PhaseCb on_phase, NowPlayingCb on_now_playing, ArtworkCb on_artwork) {
    on_phase_ = std::move(on_phase);
    on_now_playing_ = std::move(on_now_playing);
    on_artwork_ = std::move(on_artwork);
}

void PhoneLink::start(const UsbDeviceInfo& info, Params params) {
    stop();
    auto mux = std::make_shared<UsbmuxHost>(send_);
    {
        std::lock_guard<std::mutex> lk(mu_);
        mux_ = mux;
        cancel_.store(false);
    }
    thread_ = std::thread(&PhoneLink::run, this, mux, info, std::move(params));
}

void PhoneLink::cancel() {
    std::lock_guard<std::mutex> lk(mu_);
    cancel_.store(true);
    if (mux_) mux_->close();
}

void PhoneLink::stop() {
    cancel();
    if (thread_.joinable()) thread_.join();
    std::lock_guard<std::mutex> lk(mu_);
    mux_.reset();
}

void PhoneLink::on_usb_rx(const uint8_t* data, size_t len) {
    std::shared_ptr<UsbmuxHost> mux;
    {
        std::lock_guard<std::mutex> lk(mu_);
        mux = mux_;
    }
    if (mux) mux->on_usb_rx(data, len);
}

void PhoneLink::report(LinkPhase p) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!cancel_.load() && on_phase_) on_phase_(p);
}

void PhoneLink::run(std::shared_ptr<UsbmuxHost> mux, UsbDeviceInfo info, Params params) {
    if (params.before_start) params.before_start();
    if (!mux->handshake(5000)) {
        LOGE(kTag, "USBMUX handshake failed");
        report(LinkPhase::Failed);
        return;
    }
    if (!run_iap2(*mux, info, params, false)) {
        report(LinkPhase::Failed);
        return;
    }
    int failures = 0;
    while (!cancel_.load() && !mux->is_closed()) {
        if (++failures > kMaxFailures) {
            LOGE(kTag, "iAP2 could not be restored; no song information until the phone is plugged in again");
            report(LinkPhase::Failed);
            return;
        }
        const uint64_t retry_at = now_ms() + (kRetryMs << (failures - 1));
        while (!cancel_.load() && now_ms() < retry_at) ::usleep(50000);
        if (cancel_.load()) return;
        LOGW(kTag, "iAP2 link lost, setting it up again (attempt %d)", failures);
        const uint64_t began = now_ms();
        if (run_iap2(*mux, info, params, true) && now_ms() - began >= kStableMs) failures = 0;
    }
}

bool PhoneLink::wait_unblocked(UsbmuxHost& mux, const Params& params) {
    report(LinkPhase::Blocked);
    int clear = 0; // twice in a row: the car's Bluetooth service may just be restarting
    for (int i = 1; !cancel_.load() && !mux.is_closed(); ++i) {
        ::usleep(100000);
        if (i % 10 != 0) continue;
        clear = params.still_blocked && params.still_blocked() ? 0 : clear + 1;
        if (clear < 2) continue;
        LOGI(kTag, "no longer blocked after about %d s, going on", i / 10);
        if (params.on_unblocked) params.on_unblocked();
        report(LinkPhase::Connecting);
        return true;
    }
    return false;
}

// Returns whether the link had been working when it ended.
bool PhoneLink::run_iap2(UsbmuxHost& mux, const UsbDeviceInfo& info, const Params& params, bool again) {
    LockdownClient ld(mux, params.pairings_dir, [&](const std::string& phase) {
        if (!again) report(phase == "trust" ? LinkPhase::WaitingTrust : LinkPhase::Connecting);
    });
    // Only before CarPlay: a link that is being repaired must not interrupt it.
    if (!again) ld.set_admit(params.admit);
    auto carkit = ld.open_carkit(info.serial, cancel_, !again);
    while (!carkit && ld.refused()) {
        if (!wait_unblocked(mux, params)) return false;
        carkit = ld.open_carkit(info.serial, cancel_, !again);
    }
    if (!carkit) {
        LOGW(kTag, "Lockdown/carkit open failed or cancelled");
        return false;
    }

    Iap2CarPlayConfig icfg;
    icfg.ncm_control_if = info.ncm_control_if;
    icfg.ipv6_address = params.ipv6_address;
    icfg.airplay_port = params.airplay_port;
    icfg.airplay_pubkey_hex = params.airplay_pubkey_hex;
    icfg.airplay_source_version = params.airplay_source_version;
    icfg.device_identifier = info.ncm_mac_str;
    icfg.carplay_active = params.carplay_active;
    icfg.motion = params.motion;

    Iap2SessionRunner runner(*carkit->carkit_stream, mfi_, icfg);
    runner.set_callbacks(
        []() { LOGI(kTag, "iAP2 ready, awaiting CarPlay AirPlay connection..."); },
        [this](const NowPlayingInfo& np) { if (on_now_playing_) on_now_playing_(np); },
        [this](const Bytes& jpg) { if (on_artwork_) on_artwork_(jpg); });
    runner.run(cancel_);
    LOGI(kTag, "iAP2 session runner exited");
    return runner.was_ready();
}

} // namespace carplay
