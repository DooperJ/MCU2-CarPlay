#include "app/self_check.h"

#include "common/bytes.h"
#include "common/log.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <iterator>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <sys/stat.h>

namespace carplay {

namespace {
constexpr const char* kTag = "check";
constexpr const char* kOtherApp = "carplay.native"; // "PlaidBox 原生 CarPlay"

bool is_dir(const std::string& path) {
    struct stat st{};
    return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

Bytes read_file(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    return Bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

std::string md5_hex(const Bytes& data) {
    static const char* digits = "0123456789abcdef";
    uint8_t md[EVP_MAX_MD_SIZE];
    unsigned len = 0;
    std::string out;
    if (EVP_Digest(data.data(), data.size(), md, &len, EVP_md5(), nullptr) != 1) return out;
    for (unsigned i = 0; i < len; ++i) {
        out += digits[md[i] >> 4];
        out += digits[md[i] & 15];
    }
    return out;
}
} // namespace

// Only MCU2 has an Intel Atom; its successor has an AMD Ryzen, with other graphics and another Bluetooth.
// Both are x86_64. If the processor cannot be read, nothing is held against the car.
SelfCheck::Result SelfCheck::processor() const {
    Result r{"processor", "unknown", {}};
    std::ifstream f(setup_.cpuinfo);
    std::string line, name;
    while (name.empty() && std::getline(f, line)) {
        if (line.rfind("model name", 0) == 0 && line.find(':') != std::string::npos) name = line.substr(line.find(':') + 1);
    }
    // "Intel(R) Atom(TM) Processor A3950 @ 1.60GHz" -> "Intel Atom A3950"
    name = name.substr(0, name.find('@'));
    for (const char* noise : {"(R)", "(TM)", " Processor"}) {
        for (size_t at; (at = name.find(noise)) != std::string::npos;) name.erase(at, std::string(noise).size());
    }
    while (!name.empty() && name.front() == ' ') name.erase(0, 1);
    while (!name.empty() && std::isspace(static_cast<unsigned char>(name.back()))) name.pop_back();
    if (name.empty()) return r;
    r.log = name;
    if (name.find("Atom") == std::string::npos) {
        r.log += " NOT SUPPORTED";
        r.problems.push_back({true, "不支持这台车机", {"本程序只支持 Intel Atom 车机（MCU2），这台是 " + name}});
    }
    return r;
}

// A wrong certificate gets surprisingly far: the phone pairs, takes the invitation and only then hangs up,
// without a word (feedback Z56Y, WVP5, Q68F: the certificate without its PKCS#7 envelope, 558 bytes).
SelfCheck::Result SelfCheck::certificate() const {
    Result r{"certificate", "", {}};
    std::vector<std::string> missing, wrong;
    const auto look = [&](const char* name, const std::string& want, bool secret) {
        Bytes data = read_file(setup_.mfi_dir + "/" + name);
        const std::string md5 = data.empty() ? "" : md5_hex(data);
        const bool ok = md5 == want;
        if (data.empty()) missing.push_back(name);
        else if (!ok) wrong.push_back(name);
        if (!r.log.empty()) r.log += ", ";
        r.log += std::string(name) + (data.empty() ? " MISSING" : ok ? " ok" : " WRONG");
        if (!ok && !data.empty()) r.log += " (" + std::to_string(data.size()) + " bytes" + (secret ? "" : ", MD5 " + md5) + ")";
        if (secret && !data.empty()) OPENSSL_cleanse(data.data(), data.size());
    };
    look("certificate.p7b", setup_.certificate_md5, false);
    look("identity.pk8", setup_.identity_md5, true);
    if (missing.empty() && wrong.empty()) return r;

    const auto join = [](const std::vector<std::string>& v) { return v.size() == 2 ? v[0] + " 和 " + v[1] : v[0]; };
    std::string which = missing.empty() ? "" : "缺少 " + join(missing);
    if (!wrong.empty()) which += (which.empty() ? "" : "，") + join(wrong) + " 不正确";
    r.problems.push_back({true, "证书校验未通过，无法使用 CarPlay",
                          {which + "。请按项目 README 的“MFi 证书”一节，重新核对两个文件的 MD5，然后重新安装",
                           "github.com/DooperJ/MCU2-CarPlay"}});
    return r;
}

// It keeps running with its window closed, and takes the iPhone's USB interfaces and the only free
// Wi-Fi interface for itself (feedback 7G32, FWCM). Switched off in its store it does neither.
SelfCheck::Result SelfCheck::other_carplay() const {
    Result r{"other CarPlay", "none", {}};
    if (!is_dir(setup_.web_apps + "/" + kOtherApp)) return r;
    const Bytes raw = read_file(setup_.store_switches + "/" + kOtherApp + ".json");
    std::string json;
    for (uint8_t c : raw) if (!std::isspace(c)) json += static_cast<char>(c);
    const bool off = json.find("\"enabled\":false") != std::string::npos;
    r.log = std::string(kOtherApp) + (off ? " installed, switched off" : " INSTALLED and not switched off");
    if (!off) {
        r.problems.push_back({false, "", {"检测到 PlaidBox CarPlay，会影响本程序连接手机。请在 PlaidBox 里关闭它，然后重启车机"}});
    }
    return r;
}

std::vector<Problem> SelfCheck::run() {
    const Result results[] = {processor(), certificate(), other_carplay()};
    std::vector<Problem> out;
    logged_.resize(std::size(results));
    for (size_t i = 0; i < std::size(results); ++i) {
        const Result& r = results[i];
        if (logged_[i] != r.log) {
            if (r.problems.empty()) LOGI(kTag, "%s: %s", r.name, r.log.c_str());
            else LOGW(kTag, "%s: %s%s", r.name, r.log.c_str(), any_blocks(r.problems) ? "; no phone gets connected" : "");
            logged_[i] = r.log;
        }
        out.insert(out.end(), r.problems.begin(), r.problems.end());
    }
    std::stable_sort(out.begin(), out.end(), [](const Problem& a, const Problem& b) { return a.blocks && !b.blocks; });
    return out;
}

bool any_blocks(const std::vector<Problem>& problems) {
    return std::any_of(problems.begin(), problems.end(), [](const Problem& p) { return p.blocks; });
}

} // namespace carplay
