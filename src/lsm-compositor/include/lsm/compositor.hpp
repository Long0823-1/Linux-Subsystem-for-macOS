#pragma once
#include "lsm/protocol.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace lsm::compositor {

struct WindowSummary {
    uint64_t window_id = 0;
    uint32_t pid = 0;
    std::string title;
    int32_t x = 0;
    int32_t y = 0;
    int32_t width = 0;
    int32_t height = 0;
    bool visible = false;
    bool focused = false;
    uint64_t frames_presented = 0;
    std::string monitor;      // host display the window is shown on
    double host_scale = 1.0;  // that display's scale/DPI factor
    double zoom = 1.0;        // host logical/X pixels per macOS point
    bool minimized = false;   // host and/or guest minimized (taskbar keeps icon)
    int32_t frame_width = 0;  // retained guest frame pixels (density check)
    int32_t frame_height = 0;
};

// Physical (host seat) input diagnostics. Synthetic input-test events
// bypass the seat handlers, so when a person reports "clicks/keys do
// nothing" while input-test works, these counters separate the stages:
// seat event received -> consumed locally (traffic light / title-bar
// drag / edge resize / IME preedit) -> dropped (no focused window,
// unmapped key) -> forwarded to the guest callback. Counts are
// cumulative since compositor start; last_* describe the most recent
// physical event (unix ms, kind, target window id, 0 = none).
struct PhysicalInputStats {
    // Wayland seat events received.
    uint64_t wl_pointer_enter = 0, wl_pointer_leave = 0;
    uint64_t wl_pointer_motion = 0, wl_pointer_button = 0;
    uint64_t wl_pointer_axis = 0;
    uint64_t wl_keyboard_enter = 0, wl_keyboard_leave = 0;
    uint64_t wl_keyboard_key = 0, wl_keyboard_modifiers = 0;
    uint64_t wl_seat_capabilities_events = 0;
    uint32_t wl_seat_capabilities = 0;  // last caps bitmask (1=ptr,2=kbd)
    bool wl_pointer_bound = false, wl_keyboard_bound = false;
    // Wayland disposition.
    uint64_t wl_button_forwarded = 0;
    uint64_t wl_button_consumed_traffic_light = 0;
    uint64_t wl_button_consumed_move_resize = 0;
    uint64_t wl_button_dropped_no_window = 0;
    uint64_t wl_button_release_swallowed = 0;  // press was consumed
    uint64_t wl_key_forwarded = 0;
    uint64_t wl_key_dropped_no_window = 0;
    uint64_t wl_key_dropped_preedit = 0;    // host IME composing
    uint64_t wl_key_dropped_unmapped = 0;
    uint64_t wl_key_release_swallowed = 0;  // press was dropped
    uint64_t wl_text_commit_forwarded = 0;  // IME commit_string
    uint64_t wl_leave_stale_ignored = 0;    // leave for non-current surface
    // X11 events received / forwarded.
    uint64_t x11_button = 0, x11_key = 0, x11_motion = 0;
    uint64_t x11_focus_in = 0, x11_focus_out = 0;
    uint64_t x11_button_forwarded = 0, x11_key_forwarded = 0;
    uint64_t x11_button_consumed_traffic_light = 0;
    uint64_t x11_button_release_swallowed = 0;
    uint64_t x11_key_dropped_unmapped = 0;
    uint64_t x11_text_commit_forwarded = 0;
    // Current seat focus (0 = none) and IME composition state.
    uint64_t wl_pointer_window = 0, wl_keyboard_window = 0;
    bool ime_preedit_active = false;
    // Most recent physical event.
    uint64_t last_unix_ms = 0;
    std::string last_kind;
    uint64_t last_window_id = 0;
};

struct MonitorInfo {
    std::string name;
    int32_t x = 0, y = 0, width = 0, height = 0; // host logical (Wayland) or X pixels
    double scale = 1.0;
    double dpi = 96.0;
    bool primary = false;
};

struct InputCallbacks {
    std::function<void(const proto::InputKeyEvent&)> on_key;
    std::function<void(const proto::InputMouseMoveEvent&)> on_mouse_move;
    std::function<void(const proto::InputMouseButtonEvent&)> on_mouse_button;
    std::function<void(const proto::InputScrollEvent&)> on_scroll;
    std::function<void(const proto::WindowActionEvent&)> on_window_action;
    // For popup (guest-drawn) windows: a Win32 hit-test code for client point (x, y), e.g.
    // HTCAPTION for empty title bar (native drag) or HTMINBUTTON for the guest's minimize
    // button; 0 sends the point to the guest as normal input.
    std::function<int(uint64_t window_id, int x, int y)> hit_caption;
    // Files dropped from File Explorer onto an app window (full Windows paths, UTF-16).
    std::function<void(uint64_t window_id, const std::vector<std::wstring>& paths)> on_files_dropped;
    // The user drags an edge of an app window (Windows' size loop). phase 0 = start, 1 = moved,
    // 2 = released; edge = WMSZ_* (left, right, bottom and the bottom corners); x/y/w/h = the
    // window's new rectangle in runtime points (Windows pixels / UI scale). The runtime resizes
    // its window to match; the Windows window follows its geometry once the drag ends.
    std::function<void(uint64_t window_id, int phase, int edge, int x, int y, int w, int h)> on_resize;
    // Keyboard focus left the app windows for a Windows window (Start menu, Alt+Tab, Win+Shift+S
    // ...). Keys and buttons still held go up there, so the runtime never sees them released.
    std::function<void(uint64_t window_id)> on_focus_lost;
    // Host IME committed text (Wayland text-input-v3 commit_string),
    // UTF-8. The guest injects it as unicode key events, so Japanese
    // etc. composition on the host lands in the macOS app.
    std::function<void(uint64_t window_id, const std::string& utf8)> on_input_text;
};

// Translates a Windows VK code to a macOS Carbon/CGKeyCode virtual keycode
uint32_t vk_to_mac_keycode(uint32_t vk_code) noexcept;

class RootlessCompositor {
public:
    RootlessCompositor();
    ~RootlessCompositor();

    RootlessCompositor(const RootlessCompositor&) = delete;
    RootlessCompositor& operator=(const RootlessCompositor&) = delete;

    // Initializes D3D11 + DXGI + DirectComposition on the host GPU and starts the HWND message pump thread
    bool start(InputCallbacks callbacks, std::string& err);
    void stop();

    bool is_running() const noexcept;
    std::string gpu_adapter_name() const;
    // Rootless host-window backend: "auto" (native Wayland in a Wayland
    // session, X11 otherwise), "x11" (X11/Xwayland, undecorated), or
    // "wayland" (native xdg-shell surfaces, no Xwayland). Takes effect on
    // the next start(); the daemon restarts the compositor to apply it
    // immediately without touching the VM.
    void set_backend_pref(const std::string& pref);
    std::string backend_pref() const;
    std::string active_backend() const;   // "x11", "wayland", or "" stopped
    std::string started_pref() const;     // pref the running backend used
    std::string backend_note() const;     // fallback reason, if any
    // Rootless display scale: "auto" follows the host monitor the window
    // is on (Wayland fractional-scale/wl_output, X11 Xft.dpi), or a manual
    // multiplier ("1", "1.25", "1.5", "1.75", "2"). Applies immediately.
    void set_scale_pref(const std::string& pref);
    std::string scale_pref() const;
    double host_scale() const;       // detected host monitor scale
    double effective_scale() const;  // manual value, or host scale in auto
    double guest_density() const;    // frame pixels per macOS point
    std::vector<MonitorInfo> monitors() const; // detected host displays
    // Synthesize one input event through the same callback path the
    // Wayland/X11 seat handlers use (unattended verification; the guest
    // sees a normal click/key/scroll/action). action: click, double-click,
    // right-click, key, scroll, move-window, resize, close, focus.
    // x/y are window-local macOS points; key is a macOS keycode for "key".
    bool inject_input_for_test(uint64_t window_id, const std::string& action,
                               int x, int y, int arg);
    void refresh_windows();          // re-apply size/scale to host windows
    // Desktop mode must not show rootless windows: hiding destroys /
    // unmaps only the host surfaces, tracked guest windows and their
    // retained frames survive, and no new host window is created
    // while hidden. Showing again recreates host windows from the
    // tracked descriptors (Window mode return).
    void set_windows_visible(bool visible);
    bool windows_visible() const;

    // Guest -> Host window lifecycle & frame submission
    // identity: guest bundle ID (e.g. com.apple.finder) for taskbar
    // icon/grouping via Wayland app_id / X11 WM_CLASS; empty = generic.
    bool create_or_update_window(const proto::WindowDescriptor& desc, const std::string& title,
                                 const std::string& identity = "");
    bool destroy_window(uint64_t window_id);
    // Supports full-frame or partial dirty-rect upload + DXGI Present1 damage tracking
    bool present_bgra_frame(uint64_t window_id, uint32_t width, uint32_t height,
                            uint32_t stride, const uint8_t* bgra_pixels,
                            uint32_t dirty_x = 0, uint32_t dirty_y = 0,
                            uint32_t dirty_w = 0, uint32_t dirty_h = 0,
                            bool dirty_payload = false,
                            bool count_frame = true,
                            bool defer_present = false,
                            bool full_frame = false);
    // Scroll-shift: move retained rows [region_y, region_y+region_h)
    // by -dy (dy>0 = content moved up), mirroring the guest agent's
    // prev-frame shift before it diffs the exposed rows. The next
    // present's dirty span is unioned with the shifted region.
    bool shift_retained_frame(uint64_t window_id, uint32_t width,
                              uint32_t height, int32_t dy,
                              uint32_t region_y, uint32_t region_h);
    // Frames actually committed to the host surface (Wayland
    // wl_surface.commit / X11 put), all windows. Counted on
    // commit success since 0.3.22; before that it incremented
    // before presenting, so buffer-held drops were invisible.
    uint64_t presented_total() const;
    uint64_t present_rejected_total() const; // stale-geometry drops
    // Wayland presents dropped because all 3 shm buffers were
    // still compositor-held (retained frame advanced, screen did
    // not). Always 0 on the X11 backend.
    uint64_t wl_buffer_busy_drops_total() const;
    bool ime_active() const;           // host text-input-v3 bound+enabled
    PhysicalInputStats physical_input_stats() const;

    // Benchmarks real DirectComposition hardware frame submission latency (microseconds)
    struct PerfMetrics {
        uint64_t frames = 0;
        double avg_us = 0.0;
        double p50_us = 0.0;
        double p99_us = 0.0;
        double fps = 0.0;
    };
    PerfMetrics benchmark_present(uint32_t width, uint32_t height, uint32_t frame_count, bool dirty_rect_only);

    std::vector<WindowSummary> list_windows() const;
    // Drop every tracked window (guest disconnected / VM stopped or
    // restarted): summaries from a previous boot must not linger.
    void clear_windows();

    // Groups the window on the taskbar with its app's shortcut (AppUserModelID) and sets its icon.
    bool set_window_identity(uint64_t window_id, const std::string& app_user_model_id,
                             const std::string& icon_path);

    // Size of macOS windows on Windows: runtime points x scale = Windows pixels (1.0 to 3.0).
    // Without it a 150 % / 200 % Windows display showed Mac apps at their 100 % size, with text
    // far smaller than every Windows app. Windows follow on their next geometry update.
    void set_ui_scale(float scale);
    float ui_scale() const;
    // Frame pixels per runtime point (2 on a HiDPI runtime screen). Frames are drawn at their
    // own size, never stretched to the window: a window partly outside the runtime's screen
    // only has that part's pixels, and stretching them over the whole window squashed it.
    void set_frame_density(float pixels_per_point);
    // The window's rectangle on the Windows desktop (pixels) as it is now, wherever the user
    // dragged it; false if there is no such window.
    bool window_screen_rect(uint64_t window_id, int& left, int& top, int& right, int& bottom) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace lsm::compositor
