#include "apple/iap2_session.h"
#include "common/log.h"

#include <algorithm>
#include <cstring>

namespace carplay {

namespace {
constexpr const char* kTag = "iap2";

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
constexpr uint16_t kMsgNowPlayingUpdate = 0x5001;
constexpr uint16_t kMsgStartRouteGuidance = 0x5200;
constexpr uint16_t kMsgStartPowerUpdates = 0xae00;
constexpr uint16_t kMsgPowerSourceUpdate = 0xae03;
constexpr uint16_t kMsgStartCommUpdates = 0x4157;
constexpr uint16_t kMsgStartCallState = 0x4154;

constexpr uint16_t kMsgDeviceTransportIdNotif = 0x4e0e;
constexpr uint16_t kMsgReqAccessoryWifiConfig = 0x5702;

constexpr uint16_t kMsgCarPlayAvailability = 0x4300;
constexpr uint16_t kMsgCarPlayStartSession = 0x4301;

// File Transfer control bytes
constexpr uint8_t kFtData = 0x00;
constexpr uint8_t kFtStart = 0x01;
constexpr uint8_t kFtCancel = 0x02;
constexpr uint8_t kFtSetup = 0x04;
constexpr uint8_t kFtSuccess = 0x05;
constexpr uint8_t kFtFailure = 0x06;
constexpr uint8_t kFtFirst = 0x80;
constexpr uint8_t kFtLast = 0x40;
constexpr uint8_t kFtFirstLast = 0xc0;
constexpr uint64_t kMaxArtworkBytes = 4 * 1024 * 1024;
} // namespace

Iap2SessionRunner::Iap2SessionRunner(IByteStream& stream, const MfiAuth& mfi,
                                     const Iap2CarPlayConfig& cfg)
    : stream_(stream), mfi_(mfi), cfg_(cfg), offer_location_(cfg.motion != nullptr) {}

void Iap2SessionRunner::set_callbacks(ReadyCb on_ready, NowPlayingCb on_now_playing, ArtworkCb on_artwork) {
    on_ready_ = std::move(on_ready);
    on_now_playing_ = std::move(on_now_playing);
    on_artwork_ = std::move(on_artwork);
}

bool Iap2SessionRunner::flush_output() {
    Bytes out = link_.take_output();
    if (!out.empty() && !stream_.write(out.data(), out.size())) tx_failed_ = true;
    return !tx_failed_;
}

bool Iap2SessionRunner::send_csm(const Iap2Frame& frame) {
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

void Iap2SessionRunner::send_identification() {
    if (!cfg_.wireless) send_csm(build_identification());
    else send_csm(offer_location_ ? cfg_.wireless->identification_with_location : cfg_.wireless->identification);
}

void Iap2SessionRunner::handle_rejection(const Bytes& payload) {
    std::string ids;
    for (const Iap2Param& p : iap2_parse_params(payload)) ids += " " + std::to_string(p.id);
    LOGE(kTag, "rx 0x1D03 IdentificationRejected, parameters:%s", ids.empty() ? " none" : ids.c_str());
    if (!offer_location_) return;
    // Never lose CarPlay over the position: once more without it.
    LOGW(kTag, "identifying again without the car's position");
    offer_location_ = false;
    send_identification();
}

Iap2Frame Iap2SessionRunner::build_identification() const {
    std::vector<uint16_t> sent_msgs = {
        0xaa01, 0xaa03, 0x5000, 0x5002, 0x5200, 0x5203,
        0xae00, 0xae02, 0x4157, 0x4159, 0x4154, 0x4156,
        0xae03, 0x4301
    };
    std::vector<uint16_t> rx_msgs = {
        0xaa00, 0xaa02, 0xaa04, 0xaa05, 0xea00, 0xea01,
        0x5001, 0x5201, 0x5202, 0xae01, 0x4158, 0x4155,
        0x4300
    };
    if (offer_location_) {
        sent_msgs.push_back(kMsgLocation);
        rx_msgs.insert(rx_msgs.end(), {kMsgStartLocation, kMsgStopLocation});
    }

    Iap2Builder ea;
    ea.add_u8(0, 1).add_string(1, "com.tesla.carplay.v1").add_u8(2, 0);

    Iap2Builder usb_host;
    usb_host.add_u16(0, 0)
            .add_string(1, "USBHostTransport")
            .add_void(2)
            .add_u8(3, cfg_.ncm_control_if)
            .add_void(4);

    Iap2Builder rg;
    rg.add_u16(0, 42).add_string(1, "RouteGuidance").add_u16(2, 64).add_u16(4, 64).add_u16(6, 8);

    Iap2Builder b;
    b.add_string(0, cfg_.name)
     .add_string(1, cfg_.model)
     .add_string(2, cfg_.manufacturer)
     .add_string(3, cfg_.serial)
     .add_string(4, cfg_.fw_version)
     .add_string(5, cfg_.hw_version)
     .add_u16_list(6, sent_msgs)
     .add_u16_list(7, rx_msgs)
     .add_u8(8, 2) // power providing capability: advanced
     .add_u16(9, 20)
     .add_group(10, ea)
     .add_string(12, "en")
     .add_strings(13, {"en"})
     .add_group(16, usb_host);
    if (offer_location_) b.add_group(22, iap2_location_component());
    b.add_group(30, rg);
    return b.build(kMsgIdentificationInfo);
}

Iap2Frame Iap2SessionRunner::build_carplay_start() const {
    Iap2Builder wired;
    wired.add_string(0, cfg_.ipv6_address);

    Iap2Builder b;
    b.add_group(0, wired)
     .add_u32(2, cfg_.airplay_port);
    if (!cfg_.device_identifier.empty()) {
        b.add_string(3, cfg_.device_identifier);
    }
    b.add_string(4, cfg_.airplay_pubkey_hex)
     .add_string(5, cfg_.airplay_source_version);
    return b.build(kMsgCarPlayStartSession);
}

void Iap2SessionRunner::maybe_send_post_auth_subscriptions() {
    if (!identified_ || !authenticated_ || subscribed_) return;
    subscribed_ = true;
    LOGI(kTag, "Both Identified & Authenticated! Sending 5 subscriptions");

    if (!cfg_.wireless) { // PowerSourceUpdate (1000 mA, charging=1): only a cable charges
        Iap2Builder pwr;
        pwr.add_u16(0, 1000).add_u8(1, 1);
        send_csm(pwr.build(kMsgPowerSourceUpdate));
    }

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

    if (on_ready_) on_ready_();
}

void Iap2SessionRunner::handle_csm_frame(const Iap2Frame& frame) {
    switch (frame.msg_id) {
        case kMsgStartIdentification:
            LOGI(kTag, "rx 0x1D00 StartIdentification -> tx 0x1D01 (%s, position=%d)", cfg_.wireless ? "wireless" : "USB",
                 offer_location_ ? 1 : 0);
            send_identification();
            break;

        case kMsgReqAccessoryWifiConfig:
        case kMsgDeviceTransportIdNotif:
            if (cfg_.wireless) send_csm(cfg_.wireless->wifi_config);
            break;

        case kMsgIdentificationAccepted:
            LOGI(kTag, "rx 0x1D02 IdentificationAccepted");
            identified_ = true;
            maybe_send_post_auth_subscriptions();
            break;

        case kMsgIdentificationRejected:
            handle_rejection(frame.payload);
            break;

        case kMsgReqAuthCert:
            LOGI(kTag, "rx 0xAA00 RequestAuthCert -> tx 0xAA01 (%zu bytes)", mfi_.certificate().size());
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
            maybe_send_post_auth_subscriptions();
            break;

        case kMsgAuthFailed:
            LOGE(kTag, "rx 0xAA04 AuthenticationFailed!");
            break;

        case kMsgStartLocation:
            if (offer_location_) location_.start(frame.payload);
            break;

        case kMsgStopLocation:
            location_.stop();
            break;

        case kMsgCarPlayAvailability:
            start_carplay();
            break;

        case kMsgNowPlayingUpdate:
            handle_now_playing_update(frame.payload);
            break;

        default:
            LOGD(kTag, "rx 0x%04x (%zu bytes)", frame.msg_id, frame.payload.size());
            break;
    }
}

void Iap2SessionRunner::start_carplay() {
    // After this link was re-established under a running CarPlay session, inviting the phone again
    // would only disturb it.
    start_deferred_ = cfg_.carplay_active && cfg_.carplay_active();
    if (start_deferred_) {
        LOGI(kTag, "rx 0x4300 CarPlayAvailability: CarPlay is already running, not starting it again");
        return;
    }
    LOGI(kTag, "CarPlay available -> tx 0x4301 CarPlayStartSession");
    send_csm(cfg_.wireless ? cfg_.wireless->carplay_start : build_carplay_start());
}

void Iap2SessionRunner::handle_now_playing_update(const Bytes& payload) {
    auto top = iap2_parse_params(payload);
    bool changed = false;

    if (const Iap2Param* g0 = iap2_find_param(top, 0)) {
        auto item = iap2_parse_params(g0->payload);
        if (const Iap2Param* p = iap2_find_param(item, 0)) {
            if (p->payload.size() == 8) {
                uint64_t tid = read_u64_be(p->payload.data());
                if (tid != np_.track_id) { np_.track_id = tid; changed = true; }
            }
        }
        if (const Iap2Param* p = iap2_find_param(item, 1)) {
            std::string t = iap2_param_string(*p);
            if (t != np_.title) { np_.title = std::move(t); changed = true; }
        }
        if (const Iap2Param* p = iap2_find_param(item, 6)) {
            std::string al = iap2_param_string(*p);
            if (al != np_.album) { np_.album = std::move(al); changed = true; }
        }
        if (const Iap2Param* p = iap2_find_param(item, 12)) {
            std::string ar = iap2_param_string(*p);
            if (ar != np_.artist) { np_.artist = std::move(ar); changed = true; }
        }
        if (const Iap2Param* p = iap2_find_param(item, 26)) {
            if (p->payload.size() == 1) {
                int aid = p->payload[0];
                if (aid != np_.artwork_transfer_id) {
                    np_.artwork_transfer_id = aid;
                    ft_expect(aid);
                }
            }
        }
    }

    if (const Iap2Param* g1 = iap2_find_param(top, 1)) {
        auto pb = iap2_parse_params(g1->payload);
        if (const Iap2Param* p = iap2_find_param(pb, 0)) {
            if (p->payload.size() == 1 && (p->payload[0] != np_.playback_status || p->payload[0] == 1)) {
                np_.playback_status = p->payload[0];
                changed = true;
            }
        }
        if (const Iap2Param* p = iap2_find_param(pb, 7)) {
            std::string app = iap2_param_string(*p);
            if (app != np_.app_name) { np_.app_name = std::move(app); changed = true; }
        }
    }

    if (changed && on_now_playing_) {
        LOGD(kTag, "NowPlaying: status=%u", np_.playback_status);
        on_now_playing_(np_);
    }
}

void Iap2SessionRunner::ft_reply(uint8_t id, uint8_t kind) {
    Bytes pkt = {id, kind};
    link_.send_file_transfer(pkt, now_ms());
    flush_output();
}

void Iap2SessionRunner::ft_expect(int id) {
    if (id == expected_art_id_) return;
    if (art_active_) {
        ft_reply(art_id_, kFtCancel);
        art_active_ = false;
        art_buf_.clear();
    }
    expected_art_id_ = id;
    if (id < 0) return;
    auto it = pending_art_setups_.find(static_cast<uint8_t>(id));
    Bytes saved;
    if (it != pending_art_setups_.end()) {
        saved = std::move(it->second);
        pending_art_setups_.erase(it);
    }
    for (const auto& kv : pending_art_setups_) {
        ft_reply(kv.first, kFtCancel);
    }
    pending_art_setups_.clear();
    if (!saved.empty()) {
        handle_file_transfer(saved);
    }
}

void Iap2SessionRunner::handle_file_transfer(const Bytes& pkt) {
    if (pkt.size() < 2) return;
    uint8_t id = pkt[0];
    uint8_t kind = pkt[1];

    if (kind == kFtCancel || kind == kFtFailure) {
        if (art_active_ && art_id_ == id) {
            art_active_ = false;
            art_buf_.clear();
        }
        pending_art_setups_.erase(id);
        return;
    }

    if (kind == kFtSetup) {
        if ((pkt.size() != 10 && pkt.size() != 12) || id < 128) {
            ft_reply(id, kFtCancel);
            return;
        }
        uint64_t sz = read_u64_be(pkt.data() + 2);
        bool is_art = (pkt.size() == 10) || (read_u16_be(pkt.data() + 10) == 2);
        if (sz == 0 || sz > kMaxArtworkBytes || !is_art) {
            ft_reply(id, kFtCancel);
            return;
        }
        if (static_cast<int>(id) != expected_art_id_) {
            if (pending_art_setups_.size() < 4) pending_art_setups_[id] = pkt;
            else ft_reply(id, kFtCancel);
            return;
        }
        art_active_ = true;
        art_id_ = id;
        art_expected_size_ = sz;
        art_first_ = true;
        art_buf_.clear();
        art_buf_.reserve(static_cast<size_t>(sz));
        ft_reply(id, kFtStart);
        return;
    }

    if (!art_active_ || art_id_ != id) {
        ft_reply(id, kFtCancel);
        return;
    }
    bool is_first = (kind == kFtFirst || kind == kFtFirstLast);
    bool is_last = (kind == kFtLast || kind == kFtFirstLast);
    if ((kind != kFtData && !is_first && !is_last) || is_first != art_first_ ||
        art_buf_.size() + (pkt.size() - 2) > art_expected_size_) {
        art_active_ = false;
        art_buf_.clear();
        ft_reply(id, kFtCancel);
        return;
    }
    art_first_ = false;
    art_buf_.insert(art_buf_.end(), pkt.begin() + 2, pkt.end());
    if (is_last) {
        art_active_ = false;
        bool valid_jpeg = (art_buf_.size() == art_expected_size_ &&
                           art_buf_.size() >= 3 && art_buf_[0] == 0xff && art_buf_[1] == 0xd8);
        if (valid_jpeg) {
            LOGD(kTag, "received artwork JPEG (%zu bytes)", art_buf_.size());
            ft_reply(id, kFtSuccess);
            if (on_artwork_) on_artwork_(art_buf_);
        } else {
            ft_reply(id, kFtFailure);
        }
        art_buf_.clear();
    }
}

void Iap2SessionRunner::run(const std::atomic<bool>& cancel_flag) {
    link_.start(true, now_ms());
    if (!flush_output()) {
        LOGE(kTag, "failed to send initial iAP2 marker/SYN");
        return;
    }

    uint8_t buf[8192];
    while (!cancel_flag.load() && !link_.is_dead() && !stream_.is_closed()) {
        int n = stream_.read(buf, sizeof(buf), 100);
        uint64_t t = now_ms();
        if (n < 0) {
            LOGW(kTag, "stream recv EOF/error");
            link_.feed_eof();
            break;
        }
        if (n > 0) {
            link_.feed(buf, static_cast<size_t>(n), t);
        }
        link_.advance_time(t);
        if (!flush_output()) {
            LOGW(kTag, "stream flush_output failed (pre-events)");
            break;
        }

        while (auto ev = link_.poll_event()) {
            switch (ev->kind) {
                case Iap2LinkEngine::Event::Kind::Writable:
                    LOGI(kTag, "iAP2 link layer NORMAL (writable=%d)", ev->writable ? 1 : 0);
                    break;
                case Iap2LinkEngine::Event::Kind::Control: {
                    auto frames = framer_.offer(ev->bytes.data(), ev->bytes.size());
                    for (const auto& f : frames) handle_csm_frame(f);
                    break;
                }
                case Iap2LinkEngine::Event::Kind::FileTransfer:
                    handle_file_transfer(ev->bytes);
                    break;
                case Iap2LinkEngine::Event::Kind::Dead:
                    LOGW(kTag, "iAP2 link dead: %s", ev->reason.c_str());
                    return;
            }
        }
        if (!flush_output()) {
            LOGW(kTag, "stream flush_output failed (post-events)");
            break;
        }
        if (start_deferred_ && !cfg_.carplay_active()) start_carplay();
        if (location_.active()) {
            for (const auto& f : location_.poll(cfg_.motion, now_ms())) send_csm(f);
        }
    }
}

} // namespace carplay
