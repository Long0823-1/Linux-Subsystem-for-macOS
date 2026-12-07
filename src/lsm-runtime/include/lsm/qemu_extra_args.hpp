#pragma once
#include <string>

namespace lsm::runtime {
inline std::string qemu_extra_arg(const std::string& value) {
    std::string quoted = "'";
    for (char c : value) quoted += c == '\'' ? "'\\''" : std::string(1, c);
    return quoted + "'";
}
inline std::string qemu_option_path(std::string value) {
    std::string result;
    for (char c : value) {
        if (c == '\\') c = '/';
        result += c;
        if (c == ',') result += ',';
    }
    return result;
}
// Writable variant for the offline-repair payload: Recovery writes a small
// result file back so the host learns the detected macOS user / grant state.
inline std::string payload_extra_args_rw(const std::string& directory) {
    return "-drive " + qemu_extra_arg("if=none,id=lsmpayload,driver=vvfat,dir=" + qemu_option_path(directory) +
        ",fat-type=16,label=LSMPAYLOAD") +
        " -device usb-storage,bus=xhci.0,drive=lsmpayload,removable=on";
}
inline std::string payload_extra_args(const std::string& directory) {
    return "-drive " + qemu_extra_arg("if=none,id=lsmpayload,driver=vvfat,dir=" + qemu_option_path(directory) +
        ",fat-type=16,label=LSMPAYLOAD,read-only=on") +
        " -device usb-storage,bus=xhci.0,drive=lsmpayload,removable=on";
}
}
