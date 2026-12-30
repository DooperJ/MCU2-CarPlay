#pragma once

#include <functional>
#include <string>
#include <vector>

namespace carplay {

// Bluetooth addresses here: "AA:BB:CC:DD:EE:FF".
std::string normalize_bt_address(const std::string& text); // "" if it is not one
std::string mask_bt_address(const std::string& address);   // "..EE:FF", for the log

struct FactoryPhone {
    std::string address;
    std::string name;
    std::string link_key; // 32 hex digits; never logged
};

// What the car's own Bluetooth (btd) knows about phones. Only reads.
//
// A phone paired there and used for CarPlay is trouble: wirelessly the car keeps calling it with its own
// link key, and in a wired session a call may go to the car's hands-free profile instead of CarPlay.
class FactoryBluetooth {
public:
    enum class Listed { No, Yes, Unknown };
    // Answers "devicePaired(<12 hex digits>)" of com.tesla.BluetoothStack as gdbus prints it.
    using Ask = std::function<std::string(const std::string& id)>;
    // The car's own address as `lv BLUETOOTH_address` prints it.
    using Own = std::function<std::string()>;

    explicit FactoryBluetooth(std::string dir = "/var/lib/btd", Ask ask = {}, Own own = {});

    // The running service is asked; its file only counts if that does not answer.
    Listed paired(const std::string& address) const;
    std::vector<FactoryPhone> phones() const; // from the file
    // The car's; "" if unknown. Takes some 30 ms. Not the <bd_addr> of bt_config.xml: that is a default,
    // the same in every car, and the chip has another one.
    std::string own_address() const;
    std::string own_name() const;             // what phones list the car as; "" if unknown
    bool same_key(const std::string& address, const std::string& key_hex) const;

private:
    bool read_phones(std::vector<FactoryPhone>& out) const;

    std::string dir_;
    Ask ask_;
    Own own_;
};

const char* listed_text(FactoryBluetooth::Listed l);

// The car's hands-free profile carries a call right now. False also if that cannot be read.
bool factory_call_active();

} // namespace carplay
