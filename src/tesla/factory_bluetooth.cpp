#include "tesla/factory_bluetooth.h"
#include "common/exec.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <iterator>

namespace carplay {

namespace {
std::string hex_digits(const std::string& s) {
    std::string out;
    for (char c : s) if (std::isxdigit(static_cast<unsigned char>(c))) out += static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return out;
}

bool read_file(const std::string& path, std::string& out) {
    std::ifstream in(path);
    if (!in) return false;
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return true;
}

// The text of the first <name>...</name>. These files have no attributes or nesting where it matters.
std::string element(const std::string& xml, const std::string& name) {
    const std::string open = "<" + name + ">";
    const size_t a = xml.find(open);
    if (a == std::string::npos) return {};
    const size_t b = xml.find("</" + name + ">", a);
    return b == std::string::npos ? std::string() : xml.substr(a + open.size(), b - a - open.size());
}

std::string ask_btd(const std::string& id) {
    return run_output("timeout 3 gdbus call --system --dest com.tesla.BluetoothStack --object-path /BluetoothStack "
                      "--method com.tesla.BluetoothStack.devicePaired " + id + " 2>&1");
}

std::string ask_own() {
    return run_output("timeout 2 /usr/local/bin/lv BLUETOOTH_address 2>/dev/null");
}
} // namespace

std::string normalize_bt_address(const std::string& text) {
    for (char c : text) if (!std::isxdigit(static_cast<unsigned char>(c)) && c != ':' && c != '-' && !std::isspace(static_cast<unsigned char>(c))) return {};
    const std::string h = hex_digits(text);
    if (h.size() != 12 || h == "000000000000") return {};
    std::string out;
    for (size_t i = 0; i < 12; i += 2) out += (i ? ":" : "") + h.substr(i, 2);
    return out;
}

std::string mask_bt_address(const std::string& address) {
    return address.size() < 5 ? "unknown" : ".." + address.substr(address.size() - 5);
}

FactoryBluetooth::FactoryBluetooth(std::string dir, Ask ask, Own own)
    : dir_(std::move(dir)), ask_(ask ? std::move(ask) : Ask(ask_btd)), own_(own ? std::move(own) : Own(ask_own)) {}

bool FactoryBluetooth::read_phones(std::vector<FactoryPhone>& out) const {
    std::string xml;
    if (!read_file(dir_ + "/bt_devices.xml", xml) || xml.find("<bt_devices>") == std::string::npos) return false;
    for (size_t at = 0; (at = xml.find("<device ", at)) != std::string::npos;) {
        const size_t end = xml.find("</device>", at);
        if (end == std::string::npos) break;
        const std::string d = xml.substr(at, end - at);
        at = end;
        const std::string address = normalize_bt_address(element(d, "bd_addr"));
        if (address.empty() || element(d, "Link_key_present") != "1") continue;
        out.push_back({address, element(d, "device_name"), hex_digits(element(d, "link_key"))});
    }
    return true;
}

std::vector<FactoryPhone> FactoryBluetooth::phones() const {
    std::vector<FactoryPhone> out;
    read_phones(out);
    return out;
}

FactoryBluetooth::Listed FactoryBluetooth::paired(const std::string& address) const {
    const std::string a = normalize_bt_address(address);
    if (a.empty()) return Listed::Unknown;
    std::string id;
    for (char c : a) if (c != ':') id += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    const std::string answer = ask_(id);
    if (answer.find("(true") != std::string::npos) return Listed::Yes;
    if (answer.find("(false") != std::string::npos || answer.find("Unknown device") != std::string::npos) return Listed::No;
    std::vector<FactoryPhone> all;
    if (!read_phones(all)) return Listed::Unknown;
    for (const auto& p : all) if (p.address == a) return Listed::Yes;
    return Listed::No;
}

std::string FactoryBluetooth::own_address() const {
    std::string text = own_(); // "aabbccddeeff", with the quotes
    text.erase(std::remove(text.begin(), text.end(), '"'), text.end());
    return normalize_bt_address(text);
}

std::string FactoryBluetooth::own_name() const {
    std::string xml;
    if (!read_file(dir_ + "/bt_config.xml", xml)) return {};
    return element(xml, "local_name");
}

bool FactoryBluetooth::same_key(const std::string& address, const std::string& key_hex) const {
    const std::string a = normalize_bt_address(address), key = hex_digits(key_hex);
    if (key.size() != 32) return false;
    std::string reversed;
    for (size_t i = key.size(); i > 0; i -= 2) reversed += key.substr(i - 2, 2);
    for (const auto& p : phones()) if (p.address == a) return p.link_key == key || p.link_key == reversed;
    return false;
}

const char* listed_text(FactoryBluetooth::Listed l) {
    return l == FactoryBluetooth::Listed::Yes ? "yes" : l == FactoryBluetooth::Listed::No ? "no" : "unknown";
}

bool factory_call_active() {
    return run_output("timeout 2 /usr/local/bin/lv GUI_hfpCallActive 2>/dev/null").find("true") != std::string::npos;
}

} // namespace carplay
