#pragma once
#include <algorithm>
#include <optional>
#include <utility>
#include <vector>

namespace lsm::runtime {
struct FocusBounds { int x, y, w, h, z; };
inline bool guest_point_covered(int x, int y, int z, const std::vector<FocusBounds>& windows) {
    for (const auto& w : windows)
        if (w.z > z && x >= w.x && y >= w.y && x < w.x + w.w && y < w.y + w.h) return true;
    return false;
}
inline std::optional<std::pair<int,int>> visible_title_point(const FocusBounds& w,
    const std::vector<FocusBounds>& windows, int screen_w, int screen_h) {
    const int y = w.y + 8;
    if (w.h < 24 || y < 0 || y >= screen_h) return {};
    const auto usable = [&](int x) { return x >= 0 && x < screen_w && !guest_point_covered(x, y, w.z, windows); };
    const int center = w.x + w.w / 2;
    if (usable(center)) return std::pair{center,y};
    // Avoid the traffic lights and the outer rounded edge.
    for (int x = w.x + std::min(110, w.w / 2); x < w.x + w.w - 28; x += 16)
        if (usable(x)) return std::pair{x,y};
    return {};
}
}
