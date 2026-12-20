#pragma once
// Linux USB passthrough: enumerate host USB devices from sysfs, give a
// user-selected device (any kind: storage, HID, audio, camera, Apple
// devices, Bluetooth/Wi-Fi adapters, ...) to the macOS guest. QEMU
// has no Bluetooth/Wi-Fi emulation, so a real adapter is also the
// only way to give the guest a radio; whether macOS can drive it
// depends on the chip (docs/WIRELESS.md). Listing is read-only: it
// never opens, rebinds or claims a device.
// user-selected device to the macOS guest through QEMU usb-host
// (device_add/device_del on the xhci.0 bus), and remember the selection
// so it is re-attached when the VM starts or the device is replugged.
//
// Identity: a device is remembered by vendor:product plus its serial
// number when it has a meaningful one, otherwise by its physical port
// path (sysfs name such as "1-8.1.2"). Bus/address numbers change on
// replug, so they are only used for the immediate device_add.
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>
#include <unistd.h>

namespace lsm::runtime {

struct UsbHostDevice {
    unsigned bus = 0, address = 0, vendor = 0, product = 0;
    unsigned device_class = 0, device_subclass = 0, device_protocol = 0;
    unsigned interface_class = 0; // first interface class when device class is 0
    std::string manufacturer, name, serial, speed, sysfs_name;
    bool bluetooth_interface = false, wifi_interface = false;
    std::vector<unsigned> interface_classes;
    bool writable = false; // /dev/bus/usb/BBB/DDD openable read-write by this user
    std::string key;       // persistent identity (see above)
    std::string qid;       // QEMU device id derived from the key
    std::string kind;      // apple, bluetooth, hid, storage, audio, video, network, printer, other
};

inline std::string usb_trim(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '\t')) s.pop_back();
    size_t b = 0;
    while (b < s.size() && (s[b] == ' ' || s[b] == '\t')) ++b;
    return s.substr(b);
}
inline std::string usb_read(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return {};
    return usb_trim(std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()));
}
inline unsigned usb_parse_hex(const std::string& s) {
    try { return s.empty() ? 0 : static_cast<unsigned>(std::stoul(s, nullptr, 16)); } catch (...) { return 0; }
}
inline unsigned usb_parse_dec(const std::string& s) {
    try { return s.empty() ? 0 : static_cast<unsigned>(std::stoul(s, nullptr, 10)); } catch (...) { return 0; }
}
inline std::string usb_hex4(unsigned v) {
    char b[8]; std::snprintf(b, sizeof(b), "%04x", v & 0xffff); return b;
}
inline bool usb_serial_meaningful(const std::string& serial) {
    if (serial.size() < 4) return false;
    // VIA/Generic hubs and many cheap devices report placeholder
    // serials; those collide across devices and must not be used as
    // identity. Measured placeholders: all-zero, all-same-character,
    // zero-padded tiny counters ("0000000000000001" on a USB-C PD
    // device) and the Realtek generic "00e04c000001".
    if (serial.find_first_not_of(serial[0]) == std::string::npos) return false;
    std::string lower;
    for (char c : serial) lower += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (lower == "00e04c000001") return false;
    size_t first = serial.find_first_not_of('0');
    if (first != std::string::npos && first >= 6 && serial.size() - first <= 2) return false;
    return true;
}
// Apple DFU/Recovery devices report a descriptor string as the
// serial, and both the product id (1227 DFU / 1281 Recovery) and the
// descriptor change with the mode. The ECID inside it is the stable
// per-device identity across modes and replugs.
inline std::string usb_apple_ecid(const std::string& text) {
    size_t pos = text.find("ECID:");
    if (pos == std::string::npos) return {};
    std::string ecid;
    for (size_t i = pos + 5; i < text.size() && std::isxdigit(static_cast<unsigned char>(text[i])); ++i)
        ecid += static_cast<char>(std::toupper(static_cast<unsigned char>(text[i])));
    return ecid.size() >= 8 ? ecid : std::string{};
}
inline std::string usb_device_key(unsigned vendor, unsigned product,
                                  const std::string& serial, const std::string& sysfs_name) {
    if (vendor == 0x05ac) {
        std::string ecid = usb_apple_ecid(serial);
        if (!ecid.empty()) return "05ac:ecid:" + ecid;
    }
    std::string id = usb_hex4(vendor) + ":" + usb_hex4(product) + ":";
    if (usb_serial_meaningful(serial)) {
        std::string s;
        for (char c : serial) s += (c == '\t' || c == '\n' || c == '\r') ? '_' : c;
        return id + "s:" + s;
    }
    return id + "p:" + sysfs_name;
}
inline std::string usb_qid_for_key(const std::string& key) {
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : key) { h ^= c; h *= 1099511628211ull; }
    char b[32]; std::snprintf(b, sizeof(b), "lsmusb_%016llx", static_cast<unsigned long long>(h));
    return b;
}
// A remembered selection key matches a present device exactly, or by
// ECID for Apple devices selected under a legacy mode-specific key
// (DFU key must still match the same device in Recovery mode).
inline bool usb_key_matches_device(const std::string& key, const UsbHostDevice& d) {
    if (key == d.key) return true;
    if (d.vendor != 0x05ac) return false;
    std::string a = usb_apple_ecid(key), b = usb_apple_ecid(d.serial);
    if (b.empty()) b = usb_apple_ecid(d.key);
    return !a.empty() && a == b;
}
inline std::string usb_kind(const UsbHostDevice& d) {
    if (d.vendor == 0x05ac) return "apple";
    unsigned cls = d.device_class ? d.device_class : d.interface_class;
    if (d.wifi_interface) return "wifi";
    if (d.bluetooth_interface ||
        (cls == 0xe0 && d.device_subclass == 0x01 && d.device_protocol == 0x01)) return "bluetooth";
    // Composite devices (class 00/ef): classify by the most specific
    // interface present, not whichever interface enumerated first
    // (a keyboard+mouse receiver must not read as "other" because a
    // vendor interface came first).
    if (!d.device_class || d.device_class == 0xef) {
        for (unsigned want : {0x03u, 0x08u, 0x01u, 0x0eu, 0x02u, 0x0au, 0x07u}) {
            if (std::find(d.interface_classes.begin(), d.interface_classes.end(), want) ==
                d.interface_classes.end())
                continue;
            cls = want;
            break;
        }
    }
    switch (cls) {
        case 0x01: return "audio";
        case 0x02: case 0x0a: return "network";
        case 0x03: return "hid";
        case 0x07: return "printer";
        case 0x08: return "storage";
        case 0x0e: return "video";
        case 0xe0: return "wireless";
        default: return "other";
    }
}

// All non-hub host USB devices, sorted by bus/address. Hubs (class 09,
// including root hubs) are never offered: passing a hub through would
// take every device behind it away from the host at once.
inline std::vector<UsbHostDevice> enumerate_usb_devices(
        const std::string& sysfs_root = "/sys/bus/usb/devices",
        const std::string& dev_root = "/dev/bus/usb") {
    namespace fs = std::filesystem;
    std::vector<UsbHostDevice> out;
    std::error_code ec;
    for (auto& e : fs::directory_iterator(sysfs_root, ec)) {
        std::string vendor = usb_read(e.path() / "idVendor");
        std::string product = usb_read(e.path() / "idProduct");
        std::string bus = usb_read(e.path() / "busnum");
        std::string addr = usb_read(e.path() / "devnum");
        if (vendor.empty() || product.empty() || bus.empty() || addr.empty()) continue;
        UsbHostDevice d;
        d.vendor = usb_parse_hex(vendor); d.product = usb_parse_hex(product);
        d.bus = usb_parse_dec(bus); d.address = usb_parse_dec(addr);
        if (!d.vendor || !d.bus || !d.address) continue;
        d.device_class = usb_parse_hex(usb_read(e.path() / "bDeviceClass"));
        d.device_subclass = usb_parse_hex(usb_read(e.path() / "bDeviceSubClass"));
        d.device_protocol = usb_parse_hex(usb_read(e.path() / "bDeviceProtocol"));
        // Hubs / root hubs, and USB-C Billboard devices (class 11,
        // the PD alternate-mode descriptor): never offered. Passing
        // a hub would take every device behind it from the host.
        if (d.device_class == 0x09 || d.device_class == 0x11 || d.vendor == 0x1d6b) continue;
        d.sysfs_name = e.path().filename().string();
        d.manufacturer = usb_read(e.path() / "manufacturer");
        d.name = usb_read(e.path() / "product");
        d.serial = usb_read(e.path() / "serial");
        d.speed = usb_read(e.path() / "speed");
        {
            // Composite devices report class 0; interface classes
            // describe them. Bluetooth HCI and Wi-Fi (ieee80211
            // child) often only appear at interface level.
            std::error_code iec;
            for (auto& i : fs::directory_iterator(e.path(), iec)) {
                if (i.path().filename().string().find(':') == std::string::npos) continue;
                unsigned ic = usb_parse_hex(usb_read(i.path() / "bInterfaceClass"));
                unsigned isub = usb_parse_hex(usb_read(i.path() / "bInterfaceSubClass"));
                unsigned iproto = usb_parse_hex(usb_read(i.path() / "bInterfaceProtocol"));
                if (ic && !d.interface_class) d.interface_class = ic;
                if (ic) d.interface_classes.push_back(ic);
                if (ic == 0xe0 && isub == 0x01 && iproto == 0x01) d.bluetooth_interface = true;
                std::error_code wec;
                if (fs::exists(i.path() / "ieee80211", wec)) d.wifi_interface = true;
            }
        }
        // Some hubs report device class 00 and only expose the hub
        // function at interface level; exclude those too.
        if (std::find(d.interface_classes.begin(), d.interface_classes.end(), 0x09u) !=
            d.interface_classes.end())
            continue;
        char dev[64];
        std::snprintf(dev, sizeof(dev), "/%03u/%03u", d.bus, d.address);
        d.writable = ::access((dev_root + dev).c_str(), R_OK | W_OK) == 0;
        d.key = usb_device_key(d.vendor, d.product, d.serial, d.sysfs_name);
        d.qid = usb_qid_for_key(d.key);
        d.kind = usb_kind(d);
        out.push_back(d);
    }
    std::sort(out.begin(), out.end(), [](const UsbHostDevice& a, const UsbHostDevice& b) {
        return a.bus != b.bus ? a.bus < b.bus : a.address < b.address;
    });
    return out;
}

// Parse HMP "info usb" for one device id. QEMU keeps an unclaimed
// usb-host device as a dummy at 1.5 Mb/s waiting for a hotplug it can
// claim, so presence alone is not attachment: the reported speed must
// match the host device speed (a genuine low-speed device stays
// 1.5 Mb/s and is accepted when the host speed is 1.5 too).
struct UsbInfoUsbEntry { bool present = false; bool claimed = false; };
inline UsbInfoUsbEntry usb_info_usb_entry(const std::string& info, const std::string& qid,
                                          double host_speed_mbps) {
    UsbInfoUsbEntry out;
    std::istringstream in(info);
    std::string line;
    while (std::getline(in, line)) {
        if (line.find("ID: " + qid) == std::string::npos) continue;
        out.present = true;
        size_t sp = line.find("Speed ");
        double speed = 0;
        if (sp != std::string::npos) {
            try { speed = std::stod(line.substr(sp + 6)); } catch (...) { speed = 0; }
        }
        out.claimed = speed > 0 && (host_speed_mbps <= 1.5 || speed > 1.5);
        return out;
    }
    return out;
}
inline double usb_speed_mbps(const std::string& speed) {
    try { return speed.empty() ? 0 : std::stod(speed); } catch (...) { return 0; }
}

// True when a host kernel driver (btusb, hid-generic, usb-storage,
// ...) is still bound to any interface. QEMU usb-host device_add
// succeeds even when libusb cannot open/claim the device (it then
// waits as a dummy 1.5 Mb/s device for a hotplug it can claim), so
// "device_add returned ok" is not proof the guest has the device.
// A successful claim detaches the kernel driver, so a still-bound
// driver means the passthrough did not actually happen.
inline bool usb_host_driver_bound(const std::string& sysfs_name,
                                  const std::string& sysfs_root = "/sys/bus/usb/devices") {
    namespace fs = std::filesystem;
    std::error_code ec;
    for (auto& i : fs::directory_iterator(fs::path(sysfs_root) / sysfs_name, ec)) {
        if (i.path().filename().string().find(':') == std::string::npos) continue;
        std::error_code lec;
        auto target = fs::read_symlink(i.path() / "driver", lec);
        if (!lec && target.filename().string() != "usbfs") return true;
    }
    return false;
}

// Persistent selection file: one "key<TAB>display name" per line.
// Lines starting with '#' are comments and are preserved by callers
// only in spirit; the file is owned by LSM.
inline std::map<std::string, std::string> usb_selection_parse(const std::string& text) {
    std::map<std::string, std::string> out;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        line = usb_trim(line);
        if (line.empty() || line[0] == '#') continue;
        auto tab = line.find('\t');
        std::string key = usb_trim(line.substr(0, tab));
        std::string name = tab == std::string::npos ? "" : usb_trim(line.substr(tab + 1));
        if (key.size() >= 11 && key[4] == ':' && key[9] == ':') out[key] = name;
    }
    return out;
}
inline std::string usb_selection_serialize(const std::map<std::string, std::string>& sel) {
    std::string out = "# LSM USB passthrough selection (key<TAB>name). Managed by LSM Manager / 'lsm usb'.\n";
    for (auto& [key, name] : sel) out += key + "\t" + name + "\n";
    return out;
}

// udev rules granting the logged-in seat user access to exactly the
// selected vendor:product pairs (TAG+="uaccess" -> logind ACL on
// /dev/bus/usb/...). Without this QEMU/libusb cannot open the device
// on a stock Arch install (root:root 0664). Installing the file needs
// root once (pkexec/sudo); it is never done silently.
inline std::string usb_udev_rules(const std::map<std::string, std::string>& sel) {
    std::string out = "# Installed by Linux Subsystem for macOS: let the logged-in user\n"
                      "# pass the selected USB devices through to the macOS guest.\n";
    std::vector<std::string> seen;
    for (auto& [key, name] : sel) {
        (void)name;
        if (key.size() < 9) continue;
        // Apple ECID identity spans DFU (1227) and Recovery (1281);
        // grant both modes so a mode switch does not lose access.
        if (key.rfind("05ac:ecid:", 0) == 0) {
            for (const char* pair : {"05ac:1227", "05ac:1281"}) {
                if (std::find(seen.begin(), seen.end(), pair) != seen.end()) continue;
                seen.push_back(pair);
                out += "SUBSYSTEM==\"usb\", ENV{DEVTYPE}==\"usb_device\", ATTRS{idVendor}==\"05ac\", "
                       "ATTRS{idProduct}==\"" + std::string(pair).substr(5, 4) + "\", TAG+=\"uaccess\"\n";
            }
            continue;
        }
        std::string pair = key.substr(0, 9);
        if (std::find(seen.begin(), seen.end(), pair) != seen.end()) continue;
        seen.push_back(pair);
        out += "SUBSYSTEM==\"usb\", ENV{DEVTYPE}==\"usb_device\", ATTRS{idVendor}==\"" + pair.substr(0, 4) +
               "\", ATTRS{idProduct}==\"" + pair.substr(5, 4) + "\", TAG+=\"uaccess\"\n";
    }
    return out;
}

// How to run the one-shot root install of the udev rule, in order.
// pkexec first (desktop polkit agent).  But when the caller is not
// part of the graphical logind session (lsmd started over SSH or
// detached), pkexec cannot use the desktop agent even with DISPLAY
// set: it falls back to a textual agent on /dev/tty and fails.
// Measured on Arch/KDE 2026-12-13.  In that specific failure mode
// retry with sudo + a graphical askpass program, which only needs
// the session environment.  A cancelled pkexec prompt must NOT fall
// through to a second prompt.
inline bool usb_permission_textual_agent_failure(const std::string& output) {
    return output.find("textual authentication agent") != std::string::npos;
}
inline std::vector<std::vector<std::string>> usb_permission_argv_candidates(
        const std::string& staged_path, const std::string& script,
        bool has_pkexec, bool has_sudo, const std::string& askpass) {
    std::vector<std::vector<std::string>> out;
    if (has_pkexec)
        out.push_back({"pkexec", "/bin/sh", "-c", script, "lsm-usb", staged_path});
    if (has_sudo && !askpass.empty())
        out.push_back({"sudo", "-A", "/bin/sh", "-c", script, "lsm-usb", staged_path});
    return out;
}

// Legacy candidate view (Apple / Bluetooth / Wi-Fi only), kept for
// callers that only care about radios and Apple devices.
struct UsbPassthroughDevice {
    unsigned bus = 0, address = 0, vendor = 0, product = 0;
    std::string kind;  // "apple" | "bluetooth" | "wifi"
    std::string name;
};
inline std::vector<UsbPassthroughDevice> enumerate_usb_passthrough_devices(
    const std::filesystem::path& sysfs_usb_devices) {
    std::vector<UsbPassthroughDevice> out;
    for (auto& d : enumerate_usb_devices(sysfs_usb_devices.string(), "/nonexistent-dev-bus-usb")) {
        if (d.kind != "apple" && d.kind != "bluetooth" && d.kind != "wifi") continue;
        UsbPassthroughDevice c;
        c.bus = d.bus; c.address = d.address; c.vendor = d.vendor; c.product = d.product;
        c.kind = d.kind;
        c.name = d.name;
        if (!d.manufacturer.empty() && c.name.find(d.manufacturer) == std::string::npos)
            c.name = c.name.empty() ? d.manufacturer : d.manufacturer + " " + c.name;
        out.push_back(c);
    }
    return out;
}

} // namespace lsm::runtime
