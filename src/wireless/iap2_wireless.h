#pragma once

#include "apple/iap2_link.h"
#include "apple/iap2_session.h"
#include "apple/iap2_stream.h"
#include "apple/mfi_auth.h"
#include "wireless/bsa_client.h"

#include <array>
#include <cstdint>
#include <functional>
#include <string>

namespace carplay::wireless {

class BsaRfcommStream : public IByteStream {
public:
    explicit BsaRfcommStream(BsaClient& client) : client_(client) {}
    int read(uint8_t* dst, size_t max_len, int timeout_ms) override {
        return client_.rfcomm_read(dst, max_len, timeout_ms);
    }
    bool write(const uint8_t* data, size_t len) override {
        return client_.rfcomm_write(data, len);
    }
    bool is_closed() const override { return !client_.is_rfcomm_open(); }

private:
    BsaClient& client_;
};

struct Iap2WirelessConfig {
    std::string name = "Tesla CarPlay";
    std::string model = "TeslaCarPlay1,1";
    std::string manufacturer = "Tesla";
    std::string serial = "TESLACARPLAY001";
    std::string fw_version = "1.0.0";
    std::string hw_version = "1.0";

    BdAddr bt_mac{};                     // Local car Bluetooth MAC (from BSA_DmGetConfig)
    std::string wifi_ssid;               // of our access point
    std::string wifi_passphrase;         // WPA2-PSK
    std::array<uint8_t, 6> wifi_bssid{}; // Optional AP BSSID
    uint8_t wifi_channel = 149;          // 5 GHz channel (149 = 5745 MHz)
    uint8_t wifi_security = 2;           // 2 = WPA/WPA2
    std::string wifi_ip = "192.168.77.1";

    uint16_t airplay_port = 7000;
    std::string device_identifier;       // e.g. "AA:BB:CC:DD:EE:FF"
    std::string airplay_pubkey_hex;
    std::string airplay_source_version = "366.0";
};

// Apple Wireless CarPlay iAP2 bootstrap over Bluetooth RFCOMM:
//   0x1D00 -> 0x1D01 (BluetoothTransport + WirelessCarPlayTransport)
//   0xAA00 -> 0xAA01, 0xAA02 -> 0xAA03, 0xAA05
//   5 subscriptions (no 0xAE03 PowerSourceUpdate)
//   0x5702 -> 0x5703 AccessoryWiFiConfiguration (also re-sent on 0x4E0E)
//   0x4300 -> wireless 0x4301 CarPlayStartSession
class Iap2WirelessBootstrap {
public:
    using Callback = std::function<void()>;

    Iap2WirelessBootstrap(IByteStream& stream, const MfiAuth& mfi, const Iap2WirelessConfig& cfg);

    // Pure frame builders (public so offline unit tests can verify exact wire TLV layout).
    static Iap2Frame build_wireless_identification(const Iap2WirelessConfig& cfg, bool location = false);
    static Iap2Frame build_wifi_config(const Iap2WirelessConfig& cfg);
    static Iap2Frame build_wireless_carplay_start(const Iap2WirelessConfig& cfg);
    // The same answers for the link inside the running session (IapTunnel). Only that one offers the car's
    // position: the Bluetooth link is gone soon after the start, and the phone takes it from one link only.
    static Iap2WirelessFrames tunnel_frames(const Iap2WirelessConfig& cfg) {
        return {build_wireless_identification(cfg), build_wireless_identification(cfg, true), build_wifi_config(cfg),
                build_wireless_carplay_start(cfg)};
    }

    // Runs until handoff sent (plus optional linger_after_handoff_ms), EOF, timeout, or cancel.
    bool run(const std::function<bool()>& cancelled,
             int timeout_ms = 30000,
             int linger_after_handoff_ms = 2000,
             Callback on_wifi_config_sent = nullptr,
             Callback on_handoff_sent = nullptr);

    bool identified() const { return identified_; }
    bool authenticated() const { return authenticated_; }
    bool wifi_config_sent() const { return wifi_config_sent_; }
    bool carplay_start_sent() const { return carplay_start_sent_; }
    bool not_allowed() const { return refused_since_ != 0 && !carplay_start_sent_; } // CarPlay, by the phone

private:
    bool flush_output();
    bool send_csm(const Iap2Frame& frame);
    void handle_csm_frame(const Iap2Frame& frame);
    void maybe_send_subscriptions();

    IByteStream& stream_;
    const MfiAuth& mfi_;
    Iap2WirelessConfig cfg_;
    Iap2LinkEngine link_;
    Iap2CsmFramer framer_;

    Callback on_wifi_config_sent_;
    Callback on_handoff_sent_;

    bool identified_ = false;
    bool authenticated_ = false;
    bool subscribed_ = false;
    uint64_t refused_since_ = 0;
    bool wifi_config_sent_ = false;
    bool carplay_start_sent_ = false;
    bool tx_failed_ = false;
    uint64_t handoff_sent_ms_ = 0;
};

} // namespace carplay::wireless
