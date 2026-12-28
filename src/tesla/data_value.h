#pragma once

#include <string>

namespace carplay {

// The value in a "name=value" line of `out`, where the car's `lv <name>` printed it. Empty if it has none.
inline std::string data_value(const std::string& out, const std::string& name) {
    size_t at = out.find(name + "=");
    while (at != std::string::npos && at > 0 && out[at - 1] != '\n') at = out.find(name + "=", at + 1);
    if (at == std::string::npos) return "";
    const size_t b = at + name.size() + 1;
    std::string v = out.substr(b, out.find('\n', b) - b);
    if (v.size() >= 2 && v.front() == '"') v = v.substr(1, v.rfind('"') - 1);
    return v[0] == '<' ? "" : v; // "<invalid>"
}

} // namespace carplay
