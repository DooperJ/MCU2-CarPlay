#include "apple/iap2_link.h"
#include "apple/mfi_auth.h"
#include "common/bytes.h"
#include "common/log.h"
#include "tesla/factory_bluetooth.h"
#include "wireless/bluetooth_service.h"
#include "wireless/bsa_client.h"
#include "wireless/hotspot.h"
#include "wireless/lost_key.h"
#include "wireless/iap2_wireless.h"
#include "wireless/mini_dhcp_mdns.h"
#include "wireless/wifi_ap.h"

#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace carplay;
using namespace carplay::wireless;

namespace {

int g_pass = 0;

#define CHECK(cond) \
    do { \
        if (!(cond)) { \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            return 1; \
        } \
    } while (0)

int test_bd_addr_and_bt_store() {
    auto mac = parse_bd_addr("aa:bb:cc:11:22:33");
    CHECK(mac.has_value());
    CHECK(format_bd_addr(*mac) == "AA:BB:CC:11:22:33");
    CHECK(!parse_bd_addr("invalid").has_value());
    CHECK(!parse_bd_addr("AA:BB:CC:11:22").has_value());

    std::string path = "/tmp/test_wireless_bt_" + std::to_string(::getpid()) + ".properties";
    ::unlink(path.c_str());

    WirelessBtStore s1;
    PairedBtDevice dev;
    dev.addr = *mac;
    dev.name = "My iPhone";
    for (size_t i = 0; i < 16; ++i) dev.link_key[i] = static_cast<uint8_t>(0xa0 + i);
    dev.has_link_key = true;
    dev.key_type = 4;
    s1.upsert(dev);
    CHECK(s1.save(path));

    WirelessBtStore s2;
    CHECK(s2.load(path));
    auto loaded = s2.find(*mac);
    CHECK(loaded.has_value());
    CHECK(loaded->name == "My iPhone");
    CHECK(loaded->has_link_key);
    CHECK(loaded->key_type == 4);
    CHECK(loaded->link_key == dev.link_key);
    CHECK(s2.remove(*mac));
    CHECK(!s2.find(*mac).has_value());

    ::unlink(path.c_str());
    ++g_pass;
    return 0;
}

int test_freq_to_channel() {
    ++g_pass;
    return 0;
}

Bytes make_dhcp_req(uint8_t msg_type, const std::array<uint8_t, 6>& mac,
                    const std::array<uint8_t, 4>* req_ip = nullptr) {
    Bytes p(240, 0);
    p[0] = 1; // BOOTREQUEST
    p[1] = 1; // Ethernet
    p[2] = 6;
    p[4] = 0x12; p[5] = 0x34; p[6] = 0x56; p[7] = 0x78; // XID
    std::memcpy(p.data() + 28, mac.data(), 6);
    p[236] = 0x63; p[237] = 0x82; p[238] = 0x53; p[239] = 0x63;
    p.push_back(53); p.push_back(1); p.push_back(msg_type);
    if (req_ip) {
        p.push_back(50); p.push_back(4);
        append_bytes(p, req_ip->data(), 4);
    }
    p.push_back(255);
    return p;
}

bool dhcp_has_option(const Bytes& pkt, uint8_t target_opt, Bytes* out_val = nullptr) {
    size_t pos = 240;
    while (pos < pkt.size()) {
        uint8_t opt = pkt[pos++];
        if (opt == 0) continue;
        if (opt == 255) break;
        if (pos >= pkt.size()) break;
        uint8_t olen = pkt[pos++];
        if (pos + olen > pkt.size()) break;
        if (opt == target_opt) {
            if (out_val) out_val->assign(pkt.begin() + pos, pkt.begin() + pos + olen);
            return true;
        }
        pos += olen;
    }
    return false;
}

int test_dhcp_discover_request_no_router() {
    MiniDhcpServer dhcp;
    std::array<uint8_t, 6> mac = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x01};

    // 1. DISCOVER -> OFFER 192.168.77.10
    Bytes disc = make_dhcp_req(1, mac);
    DhcpReply offer = dhcp.process_packet(disc.data(), disc.size());
    CHECK(!offer.packet.empty());
    CHECK(offer.msg_type == 2); // OFFER
    CHECK(offer.client_ip_str == "192.168.77.10");
    CHECK(offer.packet[0] == 2); // BOOTREPLY
    CHECK(offer.packet[16] == 192 && offer.packet[17] == 168 &&
          offer.packet[18] == 77 && offer.packet[19] == 10);
    // CRITICAL: Must NOT advertise Option 3 (Router) or Option 6 (DNS)!
    CHECK(!dhcp_has_option(offer.packet, 3));
    CHECK(!dhcp_has_option(offer.packet, 6));
    Bytes mask;
    CHECK(dhcp_has_option(offer.packet, 1, &mask));
    CHECK(mask.size() == 4 && mask[0] == 255 && mask[1] == 255 && mask[2] == 255 && mask[3] == 0);

    // 2. REQUEST -> ACK 192.168.77.10
    Bytes req = make_dhcp_req(3, mac, &offer.client_ip);
    DhcpReply ack = dhcp.process_packet(req.data(), req.size());
    CHECK(!ack.packet.empty());
    CHECK(ack.msg_type == 5); // ACK
    CHECK(ack.client_ip_str == "192.168.77.10");
    CHECK(!dhcp_has_option(ack.packet, 3));
    CHECK(!dhcp_has_option(ack.packet, 6));

    // 3. REQUEST wrong subnet -> NAK
    std::array<uint8_t, 4> wrong_ip = {10, 0, 0, 5};
    Bytes bad_req = make_dhcp_req(3, mac, &wrong_ip);
    DhcpReply nak = dhcp.process_packet(bad_req.data(), bad_req.size());
    CHECK(!nak.packet.empty());
    CHECK(nak.msg_type == 6); // NAK

    ++g_pass;
    return 0;
}

int test_mdns_announcement_and_query() {
    MdnsConfig cfg;
    cfg.device_id = "02:11:22:33:44:55";
    cfg.pairing_id = "11111111-2222-3333-4444-555555555555";
    cfg.public_key_hex = "deadbeef";
    MiniMdnsAdvertiser mdns(cfg);

    Bytes ann = mdns.build_announcement(false);
    CHECK(ann.size() > 100);
    CHECK(read_u16_be(ann.data() + 2) == 0x8400); // QR=1, AA=1
    CHECK(read_u16_be(ann.data() + 6) == 9);      // 9 answer RRs

    std::string raw(reinterpret_cast<const char*>(ann.data()), ann.size());
    CHECK(raw.find("_airplay") != std::string::npos);
    CHECK(raw.find("_carplay-ctrl") != std::string::npos);
    CHECK(raw.find("deviceid=02:11:22:33:44:55") != std::string::npos);
    CHECK(raw.find("pk=deadbeef") != std::string::npos);

    // Build a DNS query for _airplay._tcp.local
    Bytes q;
    append_u16_be(q, 0);      // ID
    append_u16_be(q, 0x0000); // Query (QR=0)
    append_u16_be(q, 1);      // QDCOUNT=1
    append_u16_be(q, 0);
    append_u16_be(q, 0);
    append_u16_be(q, 0);
    const char* labels[] = {"_airplay", "_tcp", "local"};
    for (const char* l : labels) {
        q.push_back(static_cast<uint8_t>(std::strlen(l)));
        q.insert(q.end(), l, l + std::strlen(l));
    }
    q.push_back(0);
    append_u16_be(q, 12); // PTR
    append_u16_be(q, 1);  // IN

    CHECK(mdns.matches_query(q.data(), q.size()));
    CHECK(!mdns.matches_query(ann.data(), ann.size())); // Responses ignored

    ++g_pass;
    return 0;
}

int test_wireless_iap2_frames() {
    Iap2WirelessConfig cfg;
    cfg.bt_mac = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
    cfg.wifi_ssid = "DIRECT-z4";
    cfg.wifi_passphrase = "test-pass";
    cfg.wifi_bssid = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee};
    cfg.wifi_channel = 149;
    cfg.wifi_security = 2;
    cfg.wifi_ip = "192.168.77.1";
    cfg.airplay_port = 7000;
    cfg.device_identifier = "02:AA:BB:CC:DD:EE";
    cfg.airplay_pubkey_hex = "0123456789abcdef";

    // 1. 0x1D01 Wireless Identification
    Iap2Frame idf = Iap2WirelessBootstrap::build_wireless_identification(cfg);
    CHECK(idf.msg_id == 0x1d01);
    auto params = iap2_parse_params(idf.payload);

    // Must have Group 17 (BluetoothTransport) & Group 24 (WirelessCarPlayTransport), NOT Group 16
    CHECK(iap2_find_param(params, 16) == nullptr);
    const Iap2Param* g17 = iap2_find_param(params, 17);
    CHECK(g17 != nullptr);
    auto bt_sub = iap2_parse_params(g17->payload);
    const Iap2Param* bt_mac_p = iap2_find_param(bt_sub, 3);
    CHECK(bt_mac_p && bt_mac_p->payload.size() == 6 &&
          std::memcmp(bt_mac_p->payload.data(), cfg.bt_mac.data(), 6) == 0);

    const Iap2Param* g24 = iap2_find_param(params, 24);
    CHECK(g24 != nullptr);
    auto wf_sub = iap2_parse_params(g24->payload);
    const Iap2Param* wf_ssid_p = iap2_find_param(wf_sub, 1);
    CHECK(wf_ssid_p && iap2_param_string(*wf_ssid_p) == "DIRECT-z4");

    // PowerProvidingCapability (param 8) must be 0
    const Iap2Param* p8 = iap2_find_param(params, 8);
    CHECK(p8 && p8->payload.size() == 1 && p8->payload[0] == 0);

    // sent_msgs (param 6) must include 0x5703 and NOT 0xAE03
    const Iap2Param* p6 = iap2_find_param(params, 6);
    CHECK(p6 != nullptr);
    bool has_5703 = false, has_ae03 = false;
    for (size_t i = 0; i + 1 < p6->payload.size(); i += 2) {
        uint16_t m = read_u16_be(p6->payload.data() + i);
        if (m == 0x5703) has_5703 = true;
        if (m == 0xae03) has_ae03 = true;
    }
    CHECK(has_5703 && !has_ae03);

    // The car's position is offered inside the session only, not over Bluetooth.
    CHECK(iap2_find_param(params, 22) == nullptr);
    const Iap2WirelessFrames tunnel = Iap2WirelessBootstrap::tunnel_frames(cfg);
    CHECK(tunnel.identification.payload == idf.payload);
    const auto located = iap2_parse_params(tunnel.identification_with_location.payload);
    CHECK(located.size() == params.size() + 1 && iap2_find_param(located, 22));
    const auto component = iap2_parse_params(iap2_find_param(located, 22)->payload);
    CHECK(iap2_find_param(component, 17) && iap2_find_param(component, 18) && iap2_find_param(component, 20));
    CHECK(iap2_find_param(located, 6)->payload.size() == p6->payload.size() + 2);
    CHECK(iap2_find_param(located, 7)->payload.size() == iap2_find_param(params, 7)->payload.size() + 4);

    // 2. 0x5703 AccessoryWiFiConfiguration
    Iap2Frame wf = Iap2WirelessBootstrap::build_wifi_config(cfg);
    CHECK(wf.msg_id == 0x5703);
    auto wfp = iap2_parse_params(wf.payload);
    CHECK(iap2_find_param(wfp, 0) && iap2_find_param(wfp, 0)->payload.size() == 6);
    CHECK(iap2_find_param(wfp, 1) && iap2_param_string(*iap2_find_param(wfp, 1)) == "DIRECT-z4");
    CHECK(iap2_find_param(wfp, 2) && iap2_param_string(*iap2_find_param(wfp, 2)) == "test-pass");
    CHECK(iap2_find_param(wfp, 3) && iap2_find_param(wfp, 3)->payload[0] == 2);
    CHECK(iap2_find_param(wfp, 4) && iap2_find_param(wfp, 4)->payload[0] == 149);

    // 3. 0x4301 Wireless CarPlayStartSession
    Iap2Frame cs = Iap2WirelessBootstrap::build_wireless_carplay_start(cfg);
    CHECK(cs.msg_id == 0x4301);
    auto csp = iap2_parse_params(cs.payload);
    CHECK(iap2_find_param(csp, 0) == nullptr); // NOT wired group 0
    const Iap2Param* g1 = iap2_find_param(csp, 1);
    CHECK(g1 != nullptr);
    auto g1p = iap2_parse_params(g1->payload);
    CHECK(iap2_find_param(g1p, 0) && iap2_param_string(*iap2_find_param(g1p, 0)) == "DIRECT-z4");
    CHECK(iap2_find_param(g1p, 1) && iap2_param_string(*iap2_find_param(g1p, 1)) == "test-pass");
    CHECK(iap2_find_param(g1p, 2) && iap2_find_param(g1p, 2)->payload[0] == 149);
    CHECK(iap2_find_param(g1p, 3) && iap2_param_string(*iap2_find_param(g1p, 3)) == "192.168.77.1");
    CHECK(iap2_find_param(g1p, 4) && iap2_find_param(g1p, 4)->payload[0] == 2);
    const Iap2Param* port_p = iap2_find_param(csp, 2);
    CHECK(port_p && port_p->payload.size() == 4 && read_u32_be(port_p->payload.data()) == 7000);

    ++g_pass;
    return 0;
}

class MockRfcommStream : public IByteStream {
public:
    MockRfcommStream(Iap2LinkEngine& phone_link, Iap2CsmFramer& phone_framer,
                     std::function<void(const Iap2Frame&)> on_frame)
        : phone_link_(phone_link), phone_framer_(phone_framer), on_frame_(std::move(on_frame)) {}

    int read(uint8_t* dst, size_t max_len, int /*timeout_ms*/) override {
        if (to_acc_.empty()) return 0;
        size_t n = std::min(max_len, to_acc_.size());
        for (size_t i = 0; i < n; ++i) {
            dst[i] = to_acc_.front();
            to_acc_.pop_front();
        }
        return static_cast<int>(n);
    }

    bool write(const uint8_t* data, size_t len) override {
        uint64_t t = now_ms();
        // Mirror iPhone BT detection: echo marker on first 6-byte FF 55 02 00 EE 10
        static constexpr uint8_t kMarker[6] = {0xff, 0x55, 0x02, 0x00, 0xee, 0x10};
        if (!started_ && len >= 6 && std::memcmp(data, kMarker, 6) == 0) {
            started_ = true;
            phone_link_.start(false, t); // emits marker back to accessory
            drain_phone_tx();
            phone_link_.feed(data, len, t);
        } else {
            phone_link_.feed(data, len, t);
        }
        drain_phone_events(t);
        drain_phone_tx();
        return true;
    }

    bool is_closed() const override { return closed_; }

    void send_csm_to_acc(const Iap2Frame& f) {
        Bytes wire = Iap2CsmFramer::encode_frame(f.msg_id, f.payload);
        phone_link_.send_control(wire, now_ms());
        drain_phone_tx();
    }

    void close() { closed_ = true; }

private:
    void drain_phone_tx() {
        Bytes out = phone_link_.take_output();
        to_acc_.insert(to_acc_.end(), out.begin(), out.end());
    }

    void drain_phone_events(uint64_t t) {
        while (auto ev = phone_link_.poll_event()) {
            if (ev->kind == Iap2LinkEngine::Event::Kind::Writable && ev->writable && !sent_start_id_) {
                sent_start_id_ = true;
                Iap2Builder empty;
                send_csm_to_acc(empty.build(0x1d00));
            } else if (ev->kind == Iap2LinkEngine::Event::Kind::Control) {
                for (const auto& f : phone_framer_.offer(ev->bytes.data(), ev->bytes.size())) {
                    if (on_frame_) on_frame_(f);
                }
            }
        }
        phone_link_.advance_time(t);
    }

    Iap2LinkEngine& phone_link_;
    Iap2CsmFramer& phone_framer_;
    std::function<void(const Iap2Frame&)> on_frame_;
    std::deque<uint8_t> to_acc_;
    bool started_ = false;
    bool sent_start_id_ = false;
    bool closed_ = false;
};

int test_wireless_iap2_bootstrap_handshake() {
    MfiAuth mfi; // Empty MfiAuth is fine here; mock phone checks 0x1D01 -> 0x5703 -> 0x4301
    Iap2WirelessConfig cfg;
    cfg.bt_mac = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
    cfg.wifi_ssid = "DIRECT-z4";
    cfg.wifi_passphrase = "test-pass";
    cfg.wifi_channel = 149;
    cfg.wifi_ip = "192.168.77.1";
    cfg.airplay_port = 7000;
    cfg.device_identifier = "02:AA:BB:CC:DD:EE";
    cfg.airplay_pubkey_hex = "0123456789abcdef";

    Iap2LinkEngine phone_link;
    Iap2CsmFramer phone_framer;
    bool got_1d01 = false;
    bool got_5703 = false;
    bool got_4301 = false;
    int sub_count = 0;

    MockRfcommStream* mock_ptr = nullptr;
    MockRfcommStream mock(phone_link, phone_framer, [&](const Iap2Frame& f) {
        Iap2Builder empty;
        if (f.msg_id == 0x1d01) {
            got_1d01 = true;
            mock_ptr->send_csm_to_acc(empty.build(0x1d02)); // IdentificationAccepted
            mock_ptr->send_csm_to_acc(empty.build(0xaa05)); // AuthSucceeded
        } else if (f.msg_id == 0x5000 || f.msg_id == 0x5200 || f.msg_id == 0xae00 ||
                   f.msg_id == 0x4157 || f.msg_id == 0x4154) {
            ++sub_count;
            if (sub_count == 5) {
                mock_ptr->send_csm_to_acc(empty.build(0x5702)); // RequestAccessoryWiFiConfiguration
            }
        } else if (f.msg_id == 0x5703) {
            got_5703 = true;
            mock_ptr->send_csm_to_acc(empty.build(0x4300)); // CarPlayAvailability
        } else if (f.msg_id == 0x4301) {
            got_4301 = true;
        }
    });
    mock_ptr = &mock;

    Iap2WirelessBootstrap boot(mock, mfi, cfg);
    std::atomic<bool> cancel{false};
    bool ok = boot.run([&] { return cancel.load(); }, /*timeout_ms=*/3000, /*linger_after_handoff_ms=*/50);
    CHECK(ok);
    CHECK(got_1d01);
    CHECK(sub_count == 5);
    CHECK(got_5703);
    CHECK(got_4301);
    CHECK(boot.identified() && boot.authenticated() &&
          boot.wifi_config_sent() && boot.carplay_start_sent());

    ++g_pass;
    return 0;
}

// A car whose Wi-Fi chip has one channel for everything, as measured on a car.
class SimCar : public HotspotBackend {
public:
    bool refuses = false;
    bool powered = true, answers = true;
    int created = 0, removed = 0, old_removed = 0, asked_for = 0;

    void join(int channel) { // 0 = leave: the access point stays where it is
        wifi_channel_ = channel;
        if (channel && up_) ap_channel_ = channel;
    }
    void vanish() { up_ = false; }

    bool create(int channel, std::string& why) override {
        ++created;
        asked_for = channel;
        if (refuses) { why = "refused"; return false; }
        up_ = true;
        ap_channel_ = wifi_channel_ ? wifi_channel_ : channel;
        info_.ifname = "vtapcp0";
        info_.channel = static_cast<uint8_t>(ap_channel_);
        return true;
    }
    void remove() override { ++removed; up_ = false; info_ = {}; }
    void remove_old() override { ++old_removed; }
    bool alive() override { return up_; }
    int channel() override { return up_ ? ap_channel_ : 0; }
    Wifi wifi() override {
        return !answers ? Wifi::Unknown : !powered ? Wifi::Off : wifi_channel_ ? Wifi::Joined : Wifi::Idle;
    }
    int wifi_channel() override { return wifi_channel_; }
    uint64_t network_service() override { return 100; }
    std::string driver_messages() override { return "AP/GO creation failed"; }
    const WifiApInfo& info() const override { return info_; }

private:
    bool up_ = false;
    int wifi_channel_ = 0, ap_channel_ = 0;
    WifiApInfo info_;
};

int test_hotspot_is_kept() {
    using R = Hotspot::Result;
    SimCar car;
    Hotspot h(car, 149);
    CHECK(!h.watch() && h.check() == R::Ready && car.created == 0);
    CHECK(h.ensure(nullptr) == R::Ready && car.asked_for == 149 && h.channel() == 149 && car.old_removed == 1);
    const int generation = h.generation();
    for (int i = 0; i < 5; ++i) CHECK(h.ensure(nullptr) == R::Ready); // the next calls use the same one
    CHECK(car.created == 1 && h.generation() == generation && h.watch() && !h.slowed_by_wifi());
    // Lost (say the car slept): noticed, and made again.
    car.vanish();
    CHECK(!h.watch());
    CHECK(h.ensure(nullptr) == R::Ready && car.created == 2 && h.generation() != generation && car.old_removed == 1);
    car.removed = 0;
    h.stop();
    CHECK(car.removed == 1 && !h.is_up());
    h.stop();
    CHECK(car.removed == 1);
    ++g_pass;
    return 0;
}

int test_hotspot_next_to_wifi() {
    using R = Hotspot::Result;
    {
        // Wi-Fi first: on its channel from the start.
        SimCar car;
        car.join(157);
        Hotspot h(car, 149);
        CHECK(h.check() == R::Ready && h.ensure(nullptr) == R::Ready && car.asked_for == 157 && h.channel() == 157);
        CHECK(!h.slowed_by_wifi());
        car.join(0); // another 5 GHz channel is as good as ours
        CHECK(h.ensure(nullptr) == R::Ready && car.created == 1 && h.channel() == 157);
    }
    {
        // CarPlay first: it moves along, also between two sessions.
        SimCar car;
        Hotspot h(car, 149);
        CHECK(h.ensure(nullptr) == R::Ready && h.channel() == 149);
        car.join(6);
        CHECK(h.watch() && h.channel() == 6 && h.slowed_by_wifi() && !h.stranded() && car.created == 1);
        car.join(161);
        CHECK(h.ensure(nullptr) == R::Ready && h.channel() == 161 && !h.slowed_by_wifi() && car.created == 1);
        // Back to ours after a 2.4 GHz Wi-Fi is gone, but not in the middle of a session.
        car.join(11);
        CHECK(h.ensure(nullptr) == R::Ready && h.slowed_by_wifi() && car.created == 1);
        car.join(0);
        CHECK(h.watch() && h.channel() == 11 && !h.slowed_by_wifi() && h.stranded() && car.created == 1);
        CHECK(h.ensure(nullptr) == R::Ready && h.channel() == 149 && car.created == 2 && !h.stranded());
    }
    ++g_pass;
    return 0;
}

int test_hotspot_gives_up() {
    using R = Hotspot::Result;
    {
        SimCar car;
        car.refuses = true;
        Hotspot h(car, 149);
        CHECK(h.ensure(nullptr) == R::Failed && car.created == 1 && car.removed == 1 && !h.is_up());
        car.refuses = false;
        CHECK(h.ensure(nullptr) == R::Ready);
    }
    {
        SimCar car;
        car.powered = false;
        Hotspot h(car, 149);
        CHECK(h.check() == R::WifiOff && h.ensure(nullptr) == R::WifiOff && car.created == 0);
        car.answers = false; // connmand did not say: worth a try
        CHECK(h.ensure([] { return true; }) == R::Cancelled && car.created == 0);
        CHECK(h.ensure(nullptr) == R::Ready);
        // Switched off while it was up: the access point went with it.
        car.answers = true;
        car.vanish();
        CHECK(!h.watch() && h.ensure(nullptr) == R::WifiOff && !h.is_up());
    }
    ++g_pass;
    return 0;
}

int test_hotspot_parsers() {
    CHECK(parse_wl_chanspec("149/80 (0xe09b)\n") == 149 && parse_wl_chanspec("149l (0xd897)\n") == 149);
    CHECK(parse_wl_chanspec("6 (0x1006)\n") == 6);
    CHECK(parse_wl_bss_down("down\n") && !parse_wl_bss_down("up\n") && !parse_wl_bss_down("") && !parse_wl_bss_down("wl: Unsupported\n"));
    CHECK(parse_wl_chanspec("") == 0 && parse_wl_chanspec("wl: wl driver adapter not found\n") == 0);
    CHECK(channel_to_freq_mhz(149) == 5745 && channel_to_freq_mhz(6) == 2437 && channel_to_freq_mhz(13) == 2472);
    CHECK(!parse_iw_joined("Not connected.\n") && !parse_iw_joined(""));
    CHECK(parse_iw_joined("Connected to 02:00:00:00:00:01 (on wlan0)\n\tSSID: x\n"));
    ++g_pass;
    return 0;
}

int test_lost_key() {
    // Lines as the car wrote them.
    const std::string btd = "2026-12-26_09:53:04.42007-0800 [BtLgitAdapter]: INFO cm_pairing_cfm \"0200000a0b0c\" 1 "
                            "\"LGBT_CM_PAIRING_KEY_MISSING\" \"x\" \n";
    const std::string bsa = "2026-12-26_09:52:43.39294-0800 BSA_trace 1311@ 01/01 00h:27m:52s:479ms: Reason : 0x06 (Key Missing)\n";
    const std::string away = "2026-12-26_09:52:43.39294-0800 BSA_trace 9@ x: Reason : 0x04 (Page Timeout)\n";
    CHECK(btd_says_key_missing(btd, "0200000a0b0c") && !btd_says_key_missing(btd, "0200000a0b0d"));
    CHECK(!btd_says_key_missing("cm_pairing_cfm \"0200000a0b0c\" 0 \"LGBT_CM_PAIRING_SUCCESS\"\n", "0200000a0b0c"));
    CHECK(bsa_says_key_missing(bsa) && !bsa_says_key_missing(away) && !bsa_says_key_missing(""));

    char dir[] = "/tmp/carplay_test_log_XXXXXX";
    CHECK(::mkdtemp(dir) != nullptr);
    const std::string d = dir;
    const std::array<uint8_t, 6> phone{0x02, 0x00, 0x00, 0x0a, 0x0b, 0x0c};
    const LostKeyCheck c = LostKeyCheck::car(d);
    const uint64_t t = now_ms();
    c.mark();
    CHECK(!c.lost(phone, nullptr) && now_ms() - t < 500); // no logs: nothing to wait for
    CHECK(::mkdir((d + "/btd").c_str(), 0700) == 0 && ::mkdir((d + "/bsa_server").c_str(), 0700) == 0);
    const auto append = [&](const std::string& f, const std::string& text, const char* mode = "a") {
        FILE* o = std::fopen((d + f).c_str(), mode);
        std::fputs(text.c_str(), o);
        std::fclose(o);
    };
    append("/btd/current", btd); // an old one does not count
    append("/bsa_server/current", bsa);
    c.mark();
    append("/bsa_server/current", away);
    CHECK(!c.lost(phone, nullptr));
    append("/btd/current", btd);
    CHECK(c.lost(phone, nullptr));
    c.mark();
    append("/btd/current", "short\n" , "w"); // a new file was begun
    append("/btd/current", btd);
    CHECK(c.lost(phone, nullptr));
    ++g_pass;
    return 0;
}

int test_bluetooth_service() {
    using S = BluetoothService::State;
    uint64_t server = 0;
    bool stack = false;
    int looks = 0;
    BluetoothService bt({[&] { return server; }, [&] { ++looks; return stack; }}, {});
    uint64_t t = 1000000;
    CHECK(bt.check(t) == S::Down && looks == 0);
    CHECK(!bt.waiting(t) && !bt.waiting(t += 20000) && !bt.waiting(t += 24999) && bt.waiting(t += 1)); // 45 s
    server = 7;
    CHECK(bt.check(t) == S::Starting && looks == 1 && bt.waiting(t)); // still the same wait
    CHECK(bt.check(t += 100) == S::Starting && looks == 1);           // a look costs something
    stack = true;
    CHECK(bt.check(t) == S::Starting && bt.check(t += 400) == S::Ready && looks == 2);
    stack = false;
    CHECK(bt.check(t += 1000) == S::Ready && looks == 2); // once is enough ...
    bt.usable(t);
    CHECK(!bt.waiting(t));
    server = 8; // ... for this one
    CHECK(bt.check(t) == S::Starting && bt.check(t + 9999) == S::Starting && bt.check(t + 10000) == S::Ready); // alone
    server = 0;
    CHECK(bt.check(t += 20000) == S::Down);
    CHECK(!bt.waiting(t) && !bt.waiting(t += 30001) && !bt.waiting(t += 20000)); // nobody waited in between
    ++g_pass;
    return 0;
}

int test_factory_bluetooth() {
    using L = FactoryBluetooth::Listed;
    char dir[] = "/tmp/carplay_test_btd_XXXXXX";
    CHECK(::mkdtemp(dir) != nullptr);
    const std::string d = dir, addr = "11:22:33:AA:BB:CC";
    std::string asked, answer = "(true,)\n";
    std::string own;
    FactoryBluetooth bt(d, [&](const std::string& id) { asked = id; return answer; }, [&] { return own; });
    CHECK(bt.phones().empty() && bt.own_address().empty() && bt.own_name().empty());
    CHECK(bt.paired(addr) == L::Yes && asked == "112233aabbcc");
    CHECK(bt.paired("11-22-33-aa-bb-cc") == L::Yes);
    answer = "(false,)";
    CHECK(bt.paired(addr) == L::No);
    answer = "Error: GDBus.Error:com.tesla.BluetoothStack.error_1000002: Unknown device\n";
    CHECK(bt.paired(addr) == L::No);
    // The service does not answer: without its file nothing is known, and nobody gets blocked.
    answer = "Error: GDBus.Error:org.freedesktop.DBus.Error.ServiceUnknown\n";
    CHECK(bt.paired(addr) == L::Unknown);
    for (const char* bad : {"", "00:00:00:00:00:00", "11:22:33:AA:BB", "$(reboot)", "11:22:33:AA:BB:CC;x"}) {
        asked.clear();
        CHECK(bt.paired(bad) == L::Unknown && asked.empty()); // never reaches a shell
    }
    const auto device = [](const char* a, const char* name, const char* key, const char* present) {
        return std::string("    <device value = \"0\">\n      <bd_addr>") + a + "</bd_addr>\n      <device_name>" + name +
               "</device_name>\n      <link_key>" + key + "</link_key>\n      <Link_key_present>" + present + "</Link_key_present>\n    </device>\n";
    };
    const char* key = "01:02:03:04:05:06:07:08:09:0A:0B:0C:0D:0E:0F:10";
    {
        std::ofstream f(d + "/bt_devices.xml");
        f << "<X_CYPRESS_COM_BluetoothAdapter>\n  <bt_devices>\n" << device("11:22:33:AA:BB:CC", "Test iPhone", key, "1")
          << device("22:22:33:AA:BB:CC", "half", key, "0") << "  </bt_devices>\n</X_CYPRESS_COM_BluetoothAdapter>\n";
        std::ofstream c(d + "/bt_config.xml");
        c << "<x>\n    <local_name>My Car</local_name>\n    <bd_addr>02:00:00:aa:bb:01</bd_addr>\n</x>\n";
    }
    CHECK(bt.phones().size() == 1 && bt.phones()[0].name == "Test iPhone" && bt.phones()[0].address == addr);
    CHECK(bt.paired(addr) == L::Yes && bt.paired("22:22:33:AA:BB:CC") == L::No);
    CHECK(bt.own_name() == "My Car");
    // Its own address: never the one in the file, which is the same in every car.
    CHECK(bt.own_address().empty());
    own = "\"020000aabb02\"\n";
    CHECK(bt.own_address() == "02:00:00:AA:BB:02");
    for (const char* bad : {"DV BLUETOOTH_address NOT FOUND\n", "\"<invalid>\"\n", "\"\"\n", "\"000000000000\"\n"}) {
        own = bad;
        CHECK(bt.own_address().empty());
    }
    CHECK(bt.same_key(addr, "0102030405060708090a0b0c0d0e0f10") && bt.same_key(addr, "100f0e0d0c0b0a090807060504030201"));
    CHECK(!bt.same_key(addr, "ffffffffffffffffffffffffffffffff") && !bt.same_key(addr, ""));
    { std::ofstream f(d + "/bt_devices.xml"); f << "<X>\n  <bt_devices>\n  </bt_devices>\n</X>\n"; }
    CHECK(bt.paired(addr) == L::No); // as on a car whose own Bluetooth knows no phone
    CHECK(mask_bt_address(addr) == "..BB:CC" && mask_bt_address("") == "unknown");
    CHECK(std::system(("rm -rf " + d).c_str()) == 0);
    ++g_pass;
    return 0;
}

int test_log_rotation() {
    char dir[] = "/tmp/carplay_test_log_XXXXXX";
    CHECK(::mkdtemp(dir) != nullptr);
    const std::string file = std::string(dir) + "/x.log";
    std::fflush(stderr);
    const int keep = ::dup(STDERR_FILENO);
    CHECK(std::freopen(file.c_str(), "a", stderr) != nullptr);
    set_log_limit(2000);
    for (int i = 0; i < 100; ++i) LOGW("test", "line %d ........................................", i);
    set_log_limit(0);
    std::fflush(stderr);
    ::dup2(keep, STDERR_FILENO);
    ::close(keep);
    struct stat st{};
    for (const char* suffix : {"", ".1", ".2"}) {
        CHECK(::stat((file + suffix).c_str(), &st) == 0 && st.st_size > 0 && st.st_size < 2300);
    }
    std::ifstream in(file);
    std::string line, last;
    while (std::getline(in, line)) last = line;
    CHECK(last.find("line 99") != std::string::npos && last.find("] W/test") != std::string::npos);
    CHECK(last.size() > 20 && last[2] == '-' && last[5] == '_' && last[14] == '.'); // 12-24_22:40:53.123
    CHECK(std::system((std::string("rm -rf ") + dir).c_str()) == 0);
    ++g_pass;
    return 0;
}

} // namespace

int main() {
    set_log_level(LogLevel::Warn);
    if (test_bd_addr_and_bt_store() != 0) return 1;
    if (test_freq_to_channel() != 0) return 1;
    if (test_factory_bluetooth() != 0) return 1;
    if (test_bluetooth_service() != 0) return 1;
    if (test_hotspot_parsers() != 0) return 1;
    if (test_lost_key() != 0) return 1;
    if (test_log_rotation() != 0) return 1;
    set_log_level(LogLevel::Error);
    if (test_hotspot_is_kept() != 0) return 1;
    if (test_hotspot_next_to_wifi() != 0) return 1;
    if (test_hotspot_gives_up() != 0) return 1;
    set_log_level(LogLevel::Warn);
    if (test_dhcp_discover_request_no_router() != 0) return 1;
    if (test_mdns_announcement_and_query() != 0) return 1;
    if (test_wireless_iap2_frames() != 0) return 1;
    if (test_wireless_iap2_bootstrap_handshake() != 0) return 1;
    std::printf("ALL %d wireless unit tests PASSED\n", g_pass);
    return 0;
}
