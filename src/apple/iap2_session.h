#pragma once

#include "apple/iap2_link.h"
#include "apple/iap2_location.h"
#include "apple/iap2_stream.h"
#include "apple/mfi_auth.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>

namespace carplay {

struct NowPlayingInfo {
    uint64_t track_id = 0;
    std::string title;
    std::string artist;
    std::string album;
    std::string app_name;
    // 0 = stopped, 1 = playing, 2 = paused
    uint8_t playback_status = 0;
    int artwork_transfer_id = -1;
};

// What a phone on Wi-Fi is told instead of the USB answers (see Iap2WirelessBootstrap).
struct Iap2WirelessFrames {
    Iap2Frame identification;
    Iap2Frame identification_with_location;
    Iap2Frame wifi_config;
    Iap2Frame carplay_start;
};

struct Iap2CarPlayConfig {
    std::string name = "Tesla CarPlay";
    std::string model = "TeslaCarPlay1,1";
    std::string manufacturer = "Tesla";
    std::string serial = "TESLACARPLAY001";
    std::string fw_version = "1.0.0";
    std::string hw_version = "1.0";
    uint8_t ncm_control_if = 0;
    std::string ipv6_address = "fe80::2";
    uint16_t airplay_port = 7000;
    std::string airplay_pubkey_hex;
    std::string airplay_source_version = "366.0";
    std::string device_identifier; // NCM MAC
    std::function<bool()> carplay_active; // optional: a CarPlay session is running right now
    CarMotionSource motion; // optional: offers the phone the position and speed of the car
    std::optional<Iap2WirelessFrames> wireless; // set for the tunnel inside a wireless session
};

// The iAP2 control session next to a running CarPlay session, over the cable or the wireless tunnel:
// identification, authentication, song information and artwork, the car's position.
class Iap2SessionRunner {
public:
    using NowPlayingCb = std::function<void(const NowPlayingInfo&)>;
    using ArtworkCb = std::function<void(const Bytes& jpeg_data)>;
    using ReadyCb = std::function<void()>;

    Iap2SessionRunner(IByteStream& stream, const MfiAuth& mfi, const Iap2CarPlayConfig& cfg);

    void set_callbacks(ReadyCb on_ready, NowPlayingCb on_now_playing, ArtworkCb on_artwork);

    // Runs blocking until stream closes or cancel_flag becomes true.
    void run(const std::atomic<bool>& cancel_flag);
    bool was_ready() const { return subscribed_; }

private:
    bool flush_output();
    bool send_csm(const Iap2Frame& frame);
    void handle_csm_frame(const Iap2Frame& frame);
    void maybe_send_post_auth_subscriptions();
    void start_carplay();
    void handle_now_playing_update(const Bytes& payload);
    void handle_file_transfer(const Bytes& pkt);
    void ft_reply(uint8_t id, uint8_t kind);
    void ft_expect(int id);

    void send_identification();
    void handle_rejection(const Bytes& payload);
    Iap2Frame build_identification() const;
    Iap2Frame build_carplay_start() const;

    IByteStream& stream_;
    const MfiAuth& mfi_;
    Iap2CarPlayConfig cfg_;
    Iap2LinkEngine link_;
    Iap2CsmFramer framer_;

    ReadyCb on_ready_;
    NowPlayingCb on_now_playing_;
    ArtworkCb on_artwork_;

    LocationReporter location_;
    bool offer_location_ = false;

    bool identified_ = false;
    bool authenticated_ = false;
    bool subscribed_ = false;
    bool start_deferred_ = false;
    bool tx_failed_ = false;
    NowPlayingInfo np_;

    // Artwork FileTransfer state (iAP2 FileTransfer v1/v2)
    int expected_art_id_ = -1;
    bool art_active_ = false;
    uint8_t art_id_ = 0;
    uint64_t art_expected_size_ = 0;
    bool art_first_ = true;
    Bytes art_buf_;
    std::map<uint8_t, Bytes> pending_art_setups_;
};

} // namespace carplay
