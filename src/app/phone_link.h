#pragma once

#include "apple/iap2_session.h"
#include "apple/mfi_auth.h"
#include "apple/usbmux_tcp.h"
#include "common/link_phase.h"
#include "usb/usb_host.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace carplay {

// The Apple control session of one USB attachment: USBMUX handshake -> Lockdown pairing ->
// carkit -> iAP2. Runs on its own thread until the phone goes away or it is stopped. If iAP2 breaks
// later on it is set up again: CarPlay itself runs on without it, but song information would not.
class PhoneLink {
public:
    struct Params {
        std::string pairings_dir;
        std::string ipv6_address;
        uint16_t airplay_port = 0;
        std::string airplay_pubkey_hex;
        std::string airplay_source_version;
        std::function<bool()> carplay_active;
        CarMotionSource motion; // optional, see Iap2CarPlayConfig
        std::function<void()> before_start; // optional; may block, on the link's own thread
        // Optional: may CarPlay start with this phone? While not, LinkPhase::Blocked is reported and
        // still_blocked asked every second; CarPlay goes on by itself afterwards.
        std::function<bool(const std::string& bt_address)> admit;
        std::function<bool()> still_blocked;
        std::function<void()> on_unblocked;
    };
    using SendFn = std::function<bool(const uint8_t* data, size_t len)>;
    using PhaseCb = std::function<void(LinkPhase)>;
    using NowPlayingCb = std::function<void(const NowPlayingInfo&)>;
    using ArtworkCb = std::function<void(const Bytes&)>;

    PhoneLink(const MfiAuth& mfi, SendFn send);
    ~PhoneLink();

    void set_callbacks(PhaseCb on_phase, NowPlayingCb on_now_playing, ArtworkCb on_artwork);

    // Ends any previous session, then starts one for this attachment.
    void start(const UsbDeviceInfo& info, Params params);
    // The phone is gone: unblocks the session thread without waiting for it.
    void cancel();
    // cancel() and wait for the thread.
    void stop();
    void on_usb_rx(const uint8_t* data, size_t len);

private:
    void run(std::shared_ptr<UsbmuxHost> mux, UsbDeviceInfo info, Params params);
    bool wait_unblocked(UsbmuxHost& mux, const Params& params);
    bool run_iap2(UsbmuxHost& mux, const UsbDeviceInfo& info, const Params& params, bool again);
    void report(LinkPhase p); // dropped once cancelled

    const MfiAuth& mfi_;
    SendFn send_;
    PhaseCb on_phase_;
    NowPlayingCb on_now_playing_;
    ArtworkCb on_artwork_;

    std::mutex mu_;
    std::shared_ptr<UsbmuxHost> mux_;
    std::atomic<bool> cancel_{false};
    std::thread thread_;
};

} // namespace carplay
