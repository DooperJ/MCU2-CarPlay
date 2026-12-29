#include "airplay/hap_crypto.h"
#include "airplay/hid.h"
#include "airplay/rtsp.h"
#include "apple/iap2_link.h"
#include "apple/iap2_location.h"
#include "apple/mfi_auth.h"
#include "apple/usbmux_tcp.h"
#include "common/bplist.h"
#include "common/bytes.h"
#include "common/log.h"
#include "common/plist_xml.h"
#include "common/tlv8.h"
#include "net/lwip_stack.h"
#include "tesla/car_location.h"
#include "tesla/gps_feed.h"

extern "C" {
#include "usb/ncm_codec.h"
}

#include <cmath>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <openssl/bn.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <thread>
#include <utility>

#define CHECK(cond) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        std::exit(1); \
    } \
} while (0)

using namespace carplay;

namespace {

void test_bplist() {
    PlistValue root = PlistValue::make_dict();
    root.set("name", PlistValue::make_string("Tesla CarPlay"));
    root.set("cn", PlistValue::make_string("中文测试"));
    root.set("flag_t", PlistValue::make_bool(true));
    root.set("flag_f", PlistValue::make_bool(false));
    root.set("port", PlistValue::make_int(7000));
    root.set("features", PlistValue::make_uint(0x615653aee2ULL));
    root.set("blob", PlistValue::make_data({0xde, 0xad, 0xbe, 0xef}));
    root.set("arr", PlistValue::make_array({
        PlistValue::make_int(1), PlistValue::make_string("two")
    }));

    Bytes enc = bplist_encode(root);
    auto dec = bplist_decode(enc);
    CHECK(dec.has_value());
    CHECK(dec->get("name")->as_string() == "Tesla CarPlay");
    CHECK(dec->get("cn")->as_string() == "中文测试");
    CHECK(dec->get("flag_t")->as_bool() == true);
    CHECK(dec->get("flag_f")->as_bool() == false);
    CHECK(dec->get("port")->as_int() == 7000);
    CHECK(dec->get("features")->as_uint() == 0x615653aee2ULL);
    CHECK(dec->get("blob")->data_val == (Bytes{0xde, 0xad, 0xbe, 0xef}));
    CHECK(dec->get("arr")->array_val.size() == 2);
    std::printf("[PASS] test_bplist\n");
}

void test_plist_xml() {
    PlistValue d = PlistValue::make_dict();
    d.set("Request", PlistValue::make_string("StartService"));
    d.set("Port", PlistValue::make_int(51234));
    d.set("EnableServiceSSL", PlistValue::make_bool(true));
    d.set("Cert", PlistValue::make_data({1, 2, 3, 4, 5}));

    std::string xml = plist_xml_encode(d);
    auto dec = plist_xml_decode(xml);
    CHECK(dec.has_value());
    CHECK(dec->get("Request")->as_string() == "StartService");
    CHECK(dec->get("Port")->as_int() == 51234);
    CHECK(dec->get("EnableServiceSSL")->as_bool() == true);
    CHECK(dec->get("Cert")->data_val == (Bytes{1, 2, 3, 4, 5}));
    std::printf("[PASS] test_plist_xml\n");
}

void test_tlv8() {
    Bytes big(400, 0x5a);
    Bytes enc = tlv8_encode({{0x06, {1}}, {0x03, big}});
    auto dec = tlv8_decode(enc);
    CHECK(dec[0x06] == (Bytes{1}));
    CHECK(dec[0x03] == big);
    std::printf("[PASS] test_tlv8\n");
}

void test_ncm_codec() {
    uint8_t eth[64];
    for (int i = 0; i < 64; ++i) eth[i] = static_cast<uint8_t>(i);
    uint8_t ntb[512];
    size_t blen = ntb16_build_single(ntb, sizeof(ntb), eth, sizeof(eth), 7);
    CHECK(blen > 64);

    struct Rx { Bytes got; int count = 0; } rx;
    int cnt = ntb16_parse(ntb, blen, [](const uint8_t* f, size_t l, void* c) {
        auto* r = static_cast<Rx*>(c);
        r->got.assign(f, f + l);
        r->count++;
    }, &rx);
    CHECK(cnt == 1 && rx.count == 1 && rx.got.size() == sizeof(eth));
    CHECK(std::memcmp(rx.got.data(), eth, sizeof(eth)) == 0);
    std::printf("[PASS] test_ncm_codec\n");
}

// No credentials come with the sources: without them loading must fail and nothing may be signed.
void test_mfi_auth_missing_credentials() {
    MfiAuth mfi;
    CHECK(!mfi.load("/nonexistent/certificate.p7b", "/nonexistent/identity.pk8"));
    CHECK(!mfi.is_loaded());
    const Bytes digest(32, 1);
    CHECK(mfi.sign_digest(digest.data(), digest.size()).empty());
    Bytes req(33);
    req[0] = 0x01;
    CHECK(mfi.handle_auth_setup(req.data(), req.size()).empty());
    std::printf("[PASS] test_mfi_auth_missing_credentials\n");
}

void test_hap_pair_verify_and_cipher() {
    AirPlayPairingStore store;
    CHECK(store.load_or_create("/tmp/test_carplay_hap_identity.properties"));
    auto ctrl_lt = ed25519_generate();
    store.put_controller("test-iphone-id", ctrl_lt.pub);

    // PairVerify M1 -> M2 -> M3 -> M4
    PairVerify pv(store);
    auto cli_eph = x25519_generate();
    Bytes m1 = tlv8_encode({{0x06, {1}}, {0x03, cli_eph.pub}});
    Bytes m2_raw = pv.handle(m1.data(), m1.size());
    auto m2 = tlv8_decode(m2_raw);
    CHECK(m2[0x06] == (Bytes{2}));
    CHECK(m2[0x03].size() == 32);

    Bytes acc_eph = m2[0x03];
    Bytes shared = x25519_shared(cli_eph.priv, acc_eph);
    Bytes enc_key = hkdf_sha512(shared, str_to_bytes("Pair-Verify-Encrypt-Salt"),
                                str_to_bytes("Pair-Verify-Encrypt-Info"), 32);
    auto m2_plain = chacha_open(enc_key, hap_nonce_label("PV-Msg02"),
                                m2[0x05].data(), m2[0x05].size());
    CHECK(m2_plain.has_value());

    Bytes cid = str_to_bytes("test-iphone-id");
    Bytes sig_msg;
    append_bytes(sig_msg, cli_eph.pub);
    append_bytes(sig_msg, cid);
    append_bytes(sig_msg, acc_eph);
    Bytes sig = ed25519_sign(ctrl_lt.priv, sig_msg);
    Bytes m3_sub = tlv8_encode({{0x01, cid}, {0x0a, sig}});
    Bytes m3_enc = chacha_seal(enc_key, hap_nonce_label("PV-Msg03"), m3_sub.data(), m3_sub.size());
    Bytes m3 = tlv8_encode({{0x06, {3}}, {0x05, m3_enc}});

    Bytes m4_raw = pv.handle(m3.data(), m3.size());
    auto m4 = tlv8_decode(m4_raw);
    CHECK(m4[0x06] == (Bytes{4}));
    CHECK(pv.is_verified());

    // ControlCipher roundtrip (accessory write -> client read)
    ControlCipher acc_cipher(pv.read_key(), pv.write_key());
    ControlCipher cli_cipher(pv.write_key(), pv.read_key());
    Bytes msg = str_to_bytes("RTSP/1.0 200 OK\r\nCSeq: 1\r\nContent-Length: 0\r\n\r\n");
    Bytes enc = acc_cipher.encrypt(msg);
    Bytes dec;
    CHECK(cli_cipher.decrypt_append(enc.data(), enc.size(), dec));
    CHECK(dec == msg);
    std::printf("[PASS] test_hap_pair_verify_and_cipher\n");
}

void test_iap2_csm() {
    Iap2Builder b;
    b.add_string(0, "fe80::2").add_u32(2, 7000);
    Bytes wire = Iap2CsmFramer::encode_frame(0x4301, b.body());
    Iap2CsmFramer f;
    // Feed in fragmented chunks
    auto r1 = f.offer(wire.data(), 5);
    CHECK(r1.empty());
    auto r2 = f.offer(wire.data() + 5, wire.size() - 5);
    CHECK(r2.size() == 1 && r2[0].msg_id == 0x4301);
    auto params = iap2_parse_params(r2[0].payload);
    CHECK(iap2_param_string(*iap2_find_param(params, 0)) == "fe80::2");
    CHECK(read_u32_be(iap2_find_param(params, 2)->payload.data()) == 7000);
    std::printf("[PASS] test_iap2_csm\n");
}

CarMotion::Fix some_fix() {
    CarMotion::Fix f;
    f.utc_ms = 1798477445000; // 2026-12-28 17:04:05
    f.latitude = 31.5;
    f.longitude = -121.25;
    return f;
}

void test_nmea() {
    // As a factory head unit was seen to send it.
    CarMotion m;
    m.at_ms = 17877757;
    m.gear = 'P';
    m.wheel_speed_mps = 0;
    CHECK(nmea_wheel_speed(m) == "$PASCD,17877.757,C,P,0,1,0.00,0.000*6E\r\n");

    CarMotion::Fix f = some_fix();
    // What is not known stays empty: a zero would be taken for north, or for standing still.
    CHECK(nmea_gga(f).rfind("$GPGGA,170405.00,3130.00000,N,12115.00000,W,1,,,,M,,M,,*", 0) == 0);
    CHECK(nmea_rmc(f).rfind("$GPRMC,170405.00,A,3130.00000,N,12115.00000,W,,,281226,,,A*", 0) == 0);
    f.latitude = -0.9999999999; // rounds to a whole degree, not to 60 minutes
    f.longitude = 9.1;
    f.satellites = 9;
    f.hdop = 0.7;
    f.altitude_m = -3.21;
    f.speed_mps = 10;
    f.course_deg = 359.97;
    CHECK(nmea_gga(f).rfind("$GPGGA,170405.00,0100.00000,S,00906.00000,E,1,09,0.7,-3.2,M,,M,,*", 0) == 0);
    CHECK(nmea_rmc(f).rfind("$GPRMC,170405.00,A,0100.00000,S,00906.00000,E,19.44,0.0,281226,,,A*", 0) == 0);
    std::printf("[PASS] test_nmea\n");
}

void test_location_reporter() {
    CarMotion m;
    bool known = true;
    int asked = 0;
    const CarMotionSource read = [&](CarMotion& out) { ++asked; out = m; return known; };
    const auto kinds = [](const std::vector<Iap2Frame>& frames) {
        std::string s;
        for (const auto& f : frames) {
            CHECK(f.msg_id == 0xfffb);
            const auto params = iap2_parse_params(f.payload);
            s += iap2_param_string(*iap2_find_param(params, 0)).substr(1, 5) + " ";
        }
        return s;
    };
    LocationReporter r;
    CHECK(!r.active() && r.poll(read, 1000).empty() && asked == 0); // the phone has not asked
    r.start({});
    CHECK(!r.active());

    // Only what it asked for, at its pace, and nothing twice.
    r.start(Iap2Builder().add_u16(0, 43).add_void(1).add_void(2).add_void(4).add_u32(0x8002, 3000).body());
    m.fix = some_fix();
    m.gear = 'D';
    m.wheel_speed_mps = 12;
    m.at_ms = 1000;
    CHECK(kinds(r.poll(read, 1000)) == "GPGGA GPRMC PASCD ");
    CHECK(r.poll(read, 1100).empty() && asked == 1);
    CHECK(r.poll(read, 2000).empty() && asked == 2);
    m.fix->utc_ms += 1000, m.at_ms = 2000;
    CHECK(kinds(r.poll(read, 2200)) == "GPGGA PASCD ");
    m.fix->utc_ms += 2000, m.at_ms = 4000;
    CHECK(kinds(r.poll(read, 4200)) == "GPGGA GPRMC PASCD ");

    m.fix.reset(); // a tunnel: the speed goes on
    m.at_ms = 6000;
    CHECK(kinds(r.poll(read, 6000)) == "PASCD ");
    m.gear = 0;
    m.at_ms = 8000;
    CHECK(r.poll(read, 8000).empty());
    known = false;
    CHECK(r.poll(read, 9000).empty());
    known = true;
    m.fix = some_fix();
    r.start(Iap2Builder().add_void(4).body()); // the wheel speed alone
    CHECK(r.poll(read, 10000).empty());
    r.stop();
    CHECK(!r.active());
    std::printf("[PASS] test_location_reporter\n");
}

void test_car_location() {
    CarMotion m = parse_car_speed("VAPI_vehicleSpeed=60\nVAPI_shiftState=\"D\"\n", 1000);
    CHECK(!m.fix && m.gear == 'D' && std::fabs(m.wheel_speed_mps - 26.8224) < 1e-6 && m.at_ms == 1000);
    // Not the car, or it is asleep.
    m = parse_car_speed("", 2000);
    CHECK(m.gear == 0 && std::isnan(m.wheel_speed_mps));
    m = parse_car_speed("VAPI_vehicleSpeed=\"<invalid>\"\nVAPI_shiftState=\"<invalid>\"\n", 3000);
    CHECK(m.gear == 0 && std::isnan(m.wheel_speed_mps));

    const auto line = [](const std::string& body) {
        unsigned sum = 0;
        for (const unsigned char c : body) sum ^= c;
        char end[8];
        std::snprintf(end, sizeof(end), "*%02X\r\n", sum);
        return "$" + body + end;
    };
    const auto rmc = [&](const char* time, const char* status, const char* speed) {
        return line(std::string("GNRMC,") + time + "," + status + ",3130.00000,N,12115.00000,W," + speed + ",90.50,281226,2.23,W,A");
    };
    const auto gga = [&](const char* time, const char* rest) {
        return line(std::string("GNGGA,") + time + ",3130.00000,N,12115.00000,W," + rest + ",M,-29.7,M,,");
    };
    GpsSentences s;
    CHECK(!s.feed(rmc("170405.00", "A", "19.44")) && !s.fix());
    CHECK(!s.feed(line("GNVTG,,T,,M,0.000,N,0.000,K,E")) && !s.feed("$PTSLA_FASTGPS,1") && !s.feed("") && !s.feed("$*"));
    CHECK(s.feed(gga("170405.00", "1,11,0.80,45.6")));
    CHECK(s.fix() && s.fix()->utc_ms == 1798477445000 && s.fix()->latitude == 31.5 && s.fix()->longitude == -121.25);
    CHECK(std::fabs(s.fix()->speed_mps - 10) < 0.01 && s.fix()->course_deg == 90.5 && s.fix()->satellites == 11);
    CHECK(s.fix()->hdop == 0.8 && s.fix()->altitude_m == 45.6 && !s.fix()->estimated);
    CHECK(!s.feed(gga("170405.00", "1,11,0.80,45.6"))); // the same again
    CHECK(!s.feed(rmc("170406.00", "A", "0.000")) && !s.feed(gga("170407.00", "1,11,0.80,45.6"))); // of another second
    // In the garage: position by wheels and gyroscope, as the car sends it.
    CHECK(!s.feed(rmc("170408.00", "A", "0.000")) && s.feed(gga("170408.00", "6,00,99.99,457.4")));
    CHECK(s.fix()->estimated && s.fix()->satellites == 0 && std::isnan(s.fix()->course_deg));
    CHECK(nmea_gga(*s.fix()).rfind("$GPGGA,170408.00,3130.00000,N,12115.00000,W,6,,,457.4,M,,M,,*", 0) == 0);
    CHECK(nmea_rmc(*s.fix()).rfind("$GPRMC,170408.00,A,3130.00000,N,12115.00000,W,0.00,,281226,,,E*", 0) == 0);
    std::string damaged = rmc("170409.00", "V", "0.000");
    damaged[10] ^= 1;
    CHECK(!s.feed(damaged) && s.fix());
    CHECK(!s.feed(rmc("170409.00", "V", "0.000")) && !s.fix()); // the car does not know
    CHECK(!s.feed(gga("170409.00", "0,00,99.99,")) && !s.fix());

    Bytes ip(28, 0);
    ip[0] = 0x45, ip[25] = 8 + 4;
    for (const char c : std::string("$GN,")) ip.push_back(static_cast<uint8_t>(c));
    CHECK(gps_packet_text(ip.data(), ip.size()) == "$GN,");
    for (size_t n = 0; n < ip.size(); ++n) CHECK(gps_packet_text(ip.data(), n).empty());
    std::printf("[PASS] test_car_location\n");
}

void test_iap2_retransmit_timer() {
    Iap2LinkEngine us, phone;
    us.start(true, 0);
    phone.start(true, 0);
    for (int i = 0; i < 6; ++i) {
        const Bytes a = us.take_output(), b = phone.take_output();
        phone.feed(a.data(), a.size(), 0);
        us.feed(b.data(), b.size(), 0);
    }
    CHECK(us.send_control({1}, 1000));
    CHECK(!us.take_output().empty()); // lost
    CHECK(us.send_control({2}, 4000));
    CHECK(!us.take_output().empty()); // lost too
    us.advance_time(4999);
    CHECK(us.take_output().empty());
    us.advance_time(5000); // the first one is due although another was sent since
    CHECK(!us.take_output().empty());
    us.advance_time(7999);
    CHECK(us.take_output().empty());
    us.advance_time(8000);
    CHECK(!us.take_output().empty() && !us.is_dead());
    std::printf("[PASS] test_iap2_retransmit_timer\n");
}

// The phone's ACKs go out on the USB thread while other threads send data (a cover arriving while we
// answer it): every number must reach the phone in order, or it stops listening to that connection.
void test_usbmux_concurrent_send() {
    constexpr size_t kHead = 36;
    std::mutex mu;
    std::atomic<uint32_t> client_port{0};
    int frames = 0, out_of_order = 0;
    uint16_t next_mux = 0;
    uint32_t next_tcp = 0, last_ack = 0;
    UsbmuxHost host([&](const uint8_t* d, size_t len) {
        std::lock_guard<std::mutex> lk(mu);
        CHECK(len >= kHead);
        out_of_order += read_u16_be(d + 12) != next_mux;
        next_mux = static_cast<uint16_t>(read_u16_be(d + 12) + 1);
        const uint32_t seq = read_u32_be(d + 20), ack = read_u32_be(d + 24);
        const bool syn = d[29] & 0x02;
        out_of_order += seq != next_tcp || ack < last_ack;
        next_tcp = seq + static_cast<uint32_t>(len - kHead) + (syn ? 1 : 0);
        last_ack = ack;
        ++frames;
        if (syn) client_port = read_u16_be(d + 16);
        return true;
    });
    const auto from_phone = [&](uint32_t seq, uint8_t flags, size_t len) {
        Bytes f(kHead + len, 0);
        write_u32_be(f.data(), 6);
        write_u32_be(f.data() + 4, static_cast<uint32_t>(f.size()));
        write_u32_be(f.data() + 8, 0xFEEDFACEu);
        write_u16_be(f.data() + 18, static_cast<uint16_t>(client_port.load()));
        write_u32_be(f.data() + 20, seq);
        f[28] = 0x50;
        f[29] = flags;
        host.on_usb_rx(f.data(), f.size());
    };
    std::shared_ptr<UsbmuxTcpStream> stream;
    std::thread connecting([&] { stream = host.connect(1234, 5000); });
    while (client_port == 0) std::this_thread::yield();
    from_phone(0, 0x12, 0);
    connecting.join();
    CHECK(stream);

    constexpr int kRounds = 40000;
    std::thread usb([&] { for (int i = 0; i < kRounds; ++i) from_phone(1 + static_cast<uint32_t>(i) * 8, 0x10, 8); });
    std::thread other([&] { for (int i = 0; i < kRounds; ++i) CHECK(stream->send(Bytes(20, 1))); });
    usb.join();
    other.join();
    CHECK(frames >= 2 * kRounds);
    CHECK(out_of_order == 0);
    std::printf("[PASS] test_usbmux_concurrent_send (%d frames)\n", frames);
}

void test_rtsp_and_hid() {
    Bytes raw = str_to_bytes("GET /info RTSP/1.0\r\nCSeq: 7\r\nContent-Length: 4\r\n\r\nABCD");
    auto msgs = rtsp_parse_messages(raw);
    CHECK(msgs.size() == 1 && raw.empty());
    CHECK(msgs[0].method == "GET" && msgs[0].path == "/info");
    CHECK(bytes_to_str(msgs[0].body) == "ABCD");

    Bytes tr = airplay_hid::touch_report({{0, 500, 300, true}});
    CHECK(tr.size() == 12 && tr[1] == 1 && read_u16_le(tr.data() + 2) == 500 && read_u16_le(tr.data() + 4) == 300);
    std::printf("[PASS] test_rtsp_and_hid\n");
}

void test_lwip_ipv6_stack() {
    LwipStack stack;
    int tx_frames = 0;
    stack.set_io([&](const uint8_t*, size_t) { ++tx_frames; return true; }, []() {});
    CHECK(stack.bring_up({0x02, 0x43, 0x50, 0x00, 0x00, 0x02}));
    auto srv = stack.listen_tcp(7000, [](std::shared_ptr<ITcpConn>) {});
    CHECK(srv != nullptr && srv->local_port() == 7000);
    auto udp = stack.bind_udp(0, [](const Ip6Endpoint&, const uint8_t*, size_t) {});
    CHECK(udp != nullptr && udp->local_port() >= 49152);
    // Advance timers across 1.2s so ip6_reass_tmr & nd6_tmr execute cleanly on x86_64
    uint64_t end = now_ms() + 1200;
    while (now_ms() < end) {
        stack.poll();
        struct timespec ts{0, 20000000};
        nanosleep(&ts, nullptr);
    }
    udp->close_now();
    srv->close_now();
    stack.bring_down();
    std::printf("[PASS] test_lwip_ipv6_stack (fe80::2 TCP:7000 + UDP + 1.2s timers OK)\n");
}

} // namespace

int main() {
    test_bplist();
    test_plist_xml();
    test_tlv8();
    test_ncm_codec();
    test_mfi_auth_missing_credentials();
    test_hap_pair_verify_and_cipher();
    test_iap2_csm();
    test_iap2_retransmit_timer();
    test_nmea();
    test_location_reporter();
    test_car_location();
    test_usbmux_concurrent_send();
    test_rtsp_and_hid();
    test_lwip_ipv6_stack();
    std::printf("ALL PROTOCOL UNIT TESTS PASSED!\n");
    return 0;
}
