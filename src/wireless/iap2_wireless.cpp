#include "wireless/iap2_wireless.h"
#include "apple/iap2_location.h"
#include "common/log.h"

#include <algorithm>
#include <cstring>

namespace carplay::wireless {

namespace {
constexpr const char* kTag = "iap2_wl";

constexpr uint16_t kMsgStartIdentification = 0x1d00;
constexpr uint16_t kMsgIdentificationInfo = 0x1d01;
constexpr uint16_t kMsgIdentificationAccepted = 0x1d02;
constexpr uint16_t kMsgIdentificationRejected = 0x1d03;

constexpr uint16_t kMsgReqAuthCert = 0xaa00;
constexpr uint16_t kMsgAuthCert = 0xaa01;
constexpr uint16_t kMsgReqAuthChallenge = 0xaa02;
constexpr uint16_t kMsgAuthResponse = 0xaa03;
constexpr uint16_t kMsgAuthFailed = 0xaa04;
constexpr uint16_t kMsgAuthSucceeded = 0xaa05;

constexpr uint16_t kMsgStartNowPlaying = 0x5000;
constexpr uint16_t kMsgStartRouteGuidance = 0x5200;
constexpr uint16_t kMsgStartPowerUpdates = 0xae00;
constexpr uint16_t kMsgStartCommUpdates = 0x4157;
constexpr uint16_t kMsgStartCallState = 0x4154;

constexpr uint64_t kRefusedMs = 3000; // it may think again
constexpr uint16_t kMsgWirelessCarPlayUpdate = 0x4e0d;
constexpr uint16_t kMsgDeviceTransportIdNotif = 0x4e0e;
constexpr uint16_t kMsgReqAccessoryWifiConfig = 0x5702;
constexpr uint16_t kMsgAccessoryWifiConfig = 0x5703;

constexpr uint16_t kMsgCarPlayAvailability = 0x4300;
constexpr uint16_t kMsgCarPlayStartSession = 0x4301;
} // namespace

Iap2WirelessBootstrap::Iap2WirelessBootstrap(IByteStream& stream, const MfiAuth& mfi,
                                             const Iap2WirelessConfig& cfg)
    : stream_(stream), mfi_(mfi), cfg_(cfg) {}

Iap2Frame Iap2WirelessBootstrap::build_wireless_identification(const Iap2WirelessConfig& cfg, bool location) {
    // Wireless CarPlay Identification:
    // - Removes 0xAE03 (PowerSourceUpdate), adds 0x5703 (AccessoryWiFiConfigurationInformation).
    // - Receives 0x4E0D, 0x4E0E, 0x5702 in addition to standard CarPlay messages.
    std::vector<uint16_t> sent_msgs = {
        0xaa01, 0xaa03, 0x5000, 0x5002, 0x5200, 0x5203,
        0xae00, 0xae02, 0x4157, 0x4159, 0x4154, 0x4156,
        0x5703, 0x4301
    };
    std::vector<uint16_t> rx_msgs = {
        0xaa00, 0xaa02, 0xaa04, 0xaa05, 0xea00, 0xea01,
        0x5001, 0x5201, 0x5202, 0xae01, 0x4158, 0x4155,
        0x4e0d, 0x4e0e, 0x5702, 0x4300
    };
    if (location) {
        sent_msgs.push_back(kMsgLocation);
        rx_msgs.insert(rx_msgs.end(), {kMsgStartLocation, kMsgStopLocation});
    }

    Iap2Builder ea;
    ea.add_u8(0, 1).add_string(1, "com.tesla.carplay.v1").add_u8(2, 0);

    // Group 17: BluetoothTransportComponent
    Bytes bt_mac_bytes(cfg.bt_mac.begin(), cfg.bt_mac.end());
    Iap2Builder bt_transport;
    bt_transport.add_u16(0, 0)
                .add_string(1, "blue")
                .add_void(2)
                .add_bytes(3, bt_mac_bytes)
                .add_string(4, "blue")
                .add_void(5);

    // Group 24: WirelessCarPlayTransportComponent
    Iap2Builder wifi_transport;
    wifi_transport.add_u16(0, 1)
                  .add_string(1, cfg.wifi_ssid)
                  .add_void(2)
                  .add_u16(3, 1)
                  .add_void(4)
                  .add_void(5);

    Iap2Builder rg;
    rg.add_u16(0, 42).add_string(1, "RouteGuidance").add_u16(2, 64).add_u16(4, 64).add_u16(6, 8);

    Iap2Builder b;
    b.add_string(0, cfg.name)
     .add_string(1, cfg.model)
     .add_string(2, cfg.manufacturer)
     .add_string(3, cfg.serial)
     .add_string(4, cfg.fw_version)
     .add_string(5, cfg.hw_version)
     .add_u16_list(6, sent_msgs)
     .add_u16_list(7, rx_msgs)
     .add_u8(8, 0) // PowerProvidingCapability: None (wireless)
     .add_u16(9, 0)
     .add_group(10, ea)
     .add_string(12, "en")
     .add_strings(13, {"en"})
     .add_group(17, bt_transport);
    if (location) b.add_group(22, iap2_location_component());
    b.add_group(24, wifi_transport)
     .add_group(30, rg);
    return b.build(kMsgIdentificationInfo);
}

Iap2Frame Iap2WirelessBootstrap::build_wifi_config(const Iap2WirelessConfig& cfg) {
    Iap2Builder b;
    bool has_bssid = std::any_of(cfg.wifi_bssid.begin(), cfg.wifi_bssid.end(),
                                 [](uint8_t v) { return v != 0; });
    if (has_bssid) {
        b.add_bytes(0, Bytes(cfg.wifi_bssid.begin(), cfg.wifi_bssid.end()));
    }
    b.add_string(1, cfg.wifi_ssid)
     .add_string(2, cfg.wifi_passphrase)
     .add_u8(3, cfg.wifi_security) // 2 = WPA/WPA2
     .add_u8(4, cfg.wifi_channel); // e.g. 149 (5745 MHz)
    return b.build(kMsgAccessoryWifiConfig);
}

Iap2Frame Iap2WirelessBootstrap::build_wireless_carplay_start(const Iap2WirelessConfig& cfg) {
    Iap2Builder wireless;
    wireless.add_string(0, cfg.wifi_ssid)
            .add_string(1, cfg.wifi_passphrase)
            .add_u8(2, cfg.wifi_channel)
            .add_string(3, cfg.wifi_ip)
            .add_u8(4, cfg.wifi_security);

    Iap2Builder b;
    b.add_group(1, wireless)
     .add_u32(2, cfg.airplay_port);
    if (!cfg.device_identifier.empty()) {
        b.add_string(3, cfg.device_identifier);
    }
    b.add_string(4, cfg.airplay_pubkey_hex)
     .add_string(5, cfg.airplay_source_version);
    return b.build(kMsgCarPlayStartSession);
}

bool Iap2WirelessBootstrap::flush_output() {
    Bytes out = link_.take_output();
    if (!out.empty() && !stream_.write(out.data(), out.size())) {
        tx_failed_ = true;
    }
    return !tx_failed_;
}

bool Iap2WirelessBootstrap::send_csm(const Iap2Frame& frame) {
    Bytes wire = Iap2CsmFramer::encode_frame(frame.msg_id, frame.payload);
    size_t max_chunk = link_.max_payload_bytes();
    uint64_t t = now_ms();
    for (size_t off = 0; off < wire.size(); off += max_chunk) {
        size_t n = std::min(max_chunk, wire.size() - off);
        Bytes chunk(wire.begin() + off, wire.begin() + off + n);
        if (!link_.send_control(chunk, t)) return false;
    }
    return flush_output();
}

void Iap2WirelessBootstrap::maybe_send_subscriptions() {
    if (!identified_ || !authenticated_ || subscribed_) return;
    subscribed_ = true;
    LOGI(kTag, "Wireless iAP2 Identified & Authenticated! Sending 5 subscriptions");

    // 1. StartNowPlayingUpdates (0x5000)
    Iap2Builder np0, np1, np;
    for (uint16_t id : {0, 1, 4, 6, 12, 26}) np0.add_void(id);
    for (uint16_t id : {0, 1, 2, 7, 12, 16}) np1.add_void(id);
    np.add_group(0, np0).add_group(1, np1);
    send_csm(np.build(kMsgStartNowPlaying));

    // 2. StartRouteGuidanceUpdates (0x5200)
    Iap2Builder rg;
    rg.add_u16(0, 42).add_void(1).add_void(2);
    send_csm(rg.build(kMsgStartRouteGuidance));

    // 3. StartPowerUpdates (0xAE00)
    Iap2Builder pu;
    pu.add_void(4).add_void(5).add_void(6);
    send_csm(pu.build(kMsgStartPowerUpdates));

    // 4. StartCommunicationsUpdates (0x4157)
    Iap2Builder cu;
    cu.add_void(0).add_void(4).add_void(5);
    send_csm(cu.build(kMsgStartCommUpdates));

    // 5. StartCallStateUpdates (0x4154)
    Iap2Builder cs;
    for (uint16_t id : {0, 1, 2, 3, 4, 11}) cs.add_void(id);
    send_csm(cs.build(kMsgStartCallState));
}

void Iap2WirelessBootstrap::handle_csm_frame(const Iap2Frame& frame) {
    switch (frame.msg_id) {
        case kMsgStartIdentification:
            LOGI(kTag, "rx 0x1D00 StartIdentification -> tx wireless 0x1D01");
            send_csm(build_wireless_identification(cfg_));
            break;

        case kMsgIdentificationAccepted:
            LOGI(kTag, "rx 0x1D02 IdentificationAccepted");
            identified_ = true;
            maybe_send_subscriptions();
            break;

        case kMsgIdentificationRejected:
            LOGE(kTag, "rx 0x1D03 IdentificationRejected (%zu bytes)", frame.payload.size());
            break;

        case kMsgReqAuthCert:
            LOGI(kTag, "rx 0xAA00 RequestAuthCert -> tx 0xAA01 (%zu bytes)",
                 mfi_.certificate().size());
            {
                Iap2Builder b;
                b.add_bytes(0, mfi_.certificate());
                send_csm(b.build(kMsgAuthCert));
            }
            break;

        case kMsgReqAuthChallenge: {
            auto params = iap2_parse_params(frame.payload);
            const Iap2Param* ch = iap2_find_param(params, 0);
            if (!ch || ch->payload.size() != 32) {
                LOGE(kTag, "rx 0xAA02 invalid challenge len=%zu", ch ? ch->payload.size() : 0);
                break;
            }
            Bytes sig = mfi_.sign_digest(ch->payload.data(), ch->payload.size());
            LOGI(kTag, "rx 0xAA02 AuthChallenge (32B) -> tx 0xAA03 sig (%zuB)", sig.size());
            Iap2Builder b;
            b.add_bytes(0, sig);
            send_csm(b.build(kMsgAuthResponse));
            break;
        }

        case kMsgAuthSucceeded:
            LOGI(kTag, "rx 0xAA05 AuthenticationSucceeded");
            authenticated_ = true;
            maybe_send_subscriptions();
            break;

        case kMsgAuthFailed:
            LOGE(kTag, "rx 0xAA04 AuthenticationFailed!");
            break;

        case kMsgReqAccessoryWifiConfig:
            LOGI(kTag, "rx 0x5702 RequestAccessoryWiFiConfiguration -> tx 0x5703 (ch=%u)",
                 cfg_.wifi_channel);
            send_csm(build_wifi_config(cfg_));
            wifi_config_sent_ = true;
            if (on_wifi_config_sent_) on_wifi_config_sent_();
            break;

        case kMsgDeviceTransportIdNotif:
            LOGI(kTag, "rx 0x4E0E DeviceTransportIdentifierNotification (%zu bytes) -> resending 0x5703",
                 frame.payload.size());
            send_csm(build_wifi_config(cfg_));
            wifi_config_sent_ = true;
            if (on_wifi_config_sent_) on_wifi_config_sent_();
            break;

        case kMsgWirelessCarPlayUpdate: {
            // Parameter 0: 1 = the phone offers wireless CarPlay to this car, 0 = it does not.
            const auto params = iap2_parse_params(frame.payload);
            const Iap2Param* st = iap2_find_param(params, 0);
            const int status = st && st->payload.size() == 1 ? st->payload[0] : -1;
            LOGI(kTag, "rx 0x4E0D WirelessCarPlayUpdate: status=%d (%s)", status,
                 status == 1 ? "available" : status == 0 ? "NOT available on the phone" : "unknown");
            if (status == 1) refused_since_ = 0;
            else if (status == 0 && refused_since_ == 0) refused_since_ = now_ms();
            break;
        }

        case kMsgCarPlayAvailability:
            LOGI(kTag, "rx 0x4300 CarPlayAvailability -> tx wireless 0x4301 (ip=%s:%u)",
                 cfg_.wifi_ip.c_str(), cfg_.airplay_port);
            send_csm(build_wireless_carplay_start(cfg_));
            carplay_start_sent_ = true;
            handoff_sent_ms_ = now_ms();
            if (on_handoff_sent_) on_handoff_sent_();
            break;

        default:
            LOGD(kTag, "rx 0x%04x (%zu bytes)", frame.msg_id, frame.payload.size());
            break;
    }
}

bool Iap2WirelessBootstrap::run(const std::function<bool()>& cancelled,
                                int timeout_ms,
                                int linger_after_handoff_ms,
                                Callback on_wifi_config_sent,
                                Callback on_handoff_sent) {
    on_wifi_config_sent_ = std::move(on_wifi_config_sent);
    on_handoff_sent_ = std::move(on_handoff_sent);

    const uint64_t start_t = now_ms();
    const uint64_t deadline = start_t + static_cast<uint64_t>(std::max(1000, timeout_ms));

    // Bluetooth RFCOMM uses wired_initiator=false: sends FF 55 02 00 EE 10 detection marker,
    // waits for iPhone echo, then sends SYN.
    link_.start(false, start_t);
    if (!flush_output()) {
        LOGE(kTag, "Failed to send initial iAP2 detection marker over RFCOMM");
        return false;
    }

    uint8_t buf[4096];
    while (!cancelled() && !link_.is_dead() && !stream_.is_closed()) {
        uint64_t t = now_ms();
        if (t >= deadline) {
            LOGW(kTag, "Wireless iAP2 bootstrap timed out after %d ms (id=%d auth=%d wifi=%d start=%d)",
                 timeout_ms, identified_ ? 1 : 0, authenticated_ ? 1 : 0,
                 wifi_config_sent_ ? 1 : 0, carplay_start_sent_ ? 1 : 0);
            break;
        }
        if (not_allowed() && t >= refused_since_ + kRefusedMs) {
            LOGW(kTag, "the phone does not offer CarPlay to this car: no use waiting");
            break;
        }
        if (carplay_start_sent_ && linger_after_handoff_ms >= 0 &&
            t >= handoff_sent_ms_ + static_cast<uint64_t>(linger_after_handoff_ms)) {
            LOGI(kTag, "Wireless iAP2 handoff linger complete");
            break;
        }

        int n = stream_.read(buf, sizeof(buf), 100);
        t = now_ms();
        if (n < 0) {
            LOGI(kTag, "RFCOMM stream closed (id=%d auth=%d wifi=%d start=%d)",
                 identified_ ? 1 : 0, authenticated_ ? 1 : 0,
                 wifi_config_sent_ ? 1 : 0, carplay_start_sent_ ? 1 : 0);
            link_.feed_eof();
            break;
        }
        if (n > 0) {
            link_.feed(buf, static_cast<size_t>(n), t);
        }
        link_.advance_time(t);
        if (!flush_output()) break;

        while (auto ev = link_.poll_event()) {
            switch (ev->kind) {
                case Iap2LinkEngine::Event::Kind::Writable:
                    LOGI(kTag, "Wireless iAP2 link layer NORMAL (writable=%d)",
                         ev->writable ? 1 : 0);
                    break;
                case Iap2LinkEngine::Event::Kind::Control: {
                    auto frames = framer_.offer(ev->bytes.data(), ev->bytes.size());
                    for (const auto& f : frames) handle_csm_frame(f);
                    break;
                }
                case Iap2LinkEngine::Event::Kind::FileTransfer:
                    break;
                case Iap2LinkEngine::Event::Kind::Dead:
                    LOGW(kTag, "Wireless iAP2 link dead: %s", ev->reason.c_str());
                    return wifi_config_sent_ || carplay_start_sent_;
            }
        }
        if (!flush_output()) break;
    }

    return wifi_config_sent_ || carplay_start_sent_;
}

} // namespace carplay::wireless
