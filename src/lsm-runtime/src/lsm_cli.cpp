#include "lsm/host_probe.hpp"
#include "lsm/vm_manager.hpp"
#include "lsm/qmp_unix.hpp"
#include "lsm/compositor.hpp"
#include "lsm/services.hpp"
#include "lsm/app_registry.hpp"
#include "lsm/shell_integration.hpp"
#include "lsm/paths.hpp"

#include <windows.h>
#include <tlhelp32.h>
#include <shlobj.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

static void print_usage() {
    std::cout << "LSM — Windows Subsystem for macOS (CLI v0.1.0)\n"
              << "Usage:\n"
              << "  lsm doctor              Probe WHPX, Vulkan/GPU, storage, and host readiness\n"
              << "  lsm vm-cmd              Print the configured QEMU WHPX + LSM graphics command\n"
              << "  lsm inspect <path>      Inspect a macOS .app bundle or Mach-O binary\n"
              << "  lsm apps                List registered macOS applications\n"
              << "  lsm import <path>       Import a macOS .app/.dmg/.pkg and create Start Menu shortcut\n"
              << "  lsm open <path>         Handle double-clicked .dmg/.pkg/.app from Windows Explorer\n"
              << "  lsm launch <bundle_id>  Auto-start LSM runtime and launch a registered macOS app\n"
              << "  lsm register-shell      Register .dmg, .pkg, .app double-click handlers in Windows\n"
              << "  lsm bench               Measure real DirectComposition full-frame & dirty-rect latency\n"
              << "  lsm compositor-verify   Verify hardware DirectComposition rootless surface\n"
              << "  lsm audio-verify        Verify WASAPI low-latency audio endpoint\n";
}

int main(int argc, char** argv) {
    if (argc < 2) {
        print_usage();
        return 0;
    }

    std::string cmd = argv[1];

    if (cmd == "snap-manager" && argc >= 3) {
        // Dev aid: captures the LSM Manager window (including WebView2 content) to a BMP.
        HWND h = FindWindowW(L"LsmNativeManagerWindow", nullptr);
        if (!h) { std::cerr << "LSM window not found\n"; return 1; }
        ShowWindow(h, SW_RESTORE); SetForegroundWindow(h); Sleep(500);
        RECT r{}; GetWindowRect(h, &r);
        int w = r.right - r.left, hh = r.bottom - r.top;
        HDC screen = GetDC(nullptr), mem = CreateCompatibleDC(screen);
        HBITMAP bmp = CreateCompatibleBitmap(screen, w, hh);
        SelectObject(mem, bmp);
        BitBlt(mem, 0, 0, w, hh, screen, r.left, r.top, SRCCOPY);
        BITMAPINFOHEADER bi{sizeof(bi), w, -hh, 1, 24, BI_RGB};
        int stride = ((w * 3 + 3) & ~3);
        std::vector<char> px(static_cast<size_t>(stride) * hh);
        GetDIBits(mem, bmp, 0, hh, px.data(), reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS);
        BITMAPFILEHEADER fh{0x4D42, static_cast<DWORD>(sizeof(fh) + sizeof(bi) + px.size()), 0, 0, sizeof(fh) + sizeof(bi)};
        std::ofstream f(argv[2], std::ios::binary);
        f.write(reinterpret_cast<char*>(&fh), sizeof(fh)); f.write(reinterpret_cast<char*>(&bi), sizeof(bi)); f.write(px.data(), px.size());
        DeleteObject(bmp); DeleteDC(mem); ReleaseDC(nullptr, screen);
        std::cout << w << "x" << hh << "\n";
        return 0;
    }

    if (cmd == "qmp" && argc >= 3) {
        // Dev aid: sends each argument as one raw QMP command on the runtime's socket.
        lsm::core::QmpUnixClient qmp;
        int rc = 0;
        for (int i = 2; i < argc; ++i) {
            std::string resp;
            bool ok = qmp.execute(argv[i], resp, 5000);
            std::cout << resp << "\n";
            if (!ok) rc = 1;
            Sleep(60);
        }
        return rc;
    }

    if (cmd == "qmp-reset-hold" && argc >= 4) {
        // Resets the runtime and keeps a key combination pressed through firmware start, e.g.
        // "meta_l+r" for OpenCore's Recovery hotkey. Usage: lsm qmp-reset-hold <combo> <seconds>
        lsm::core::QmpUnixClient qmp;
        std::string resp;
        std::string keys;
        std::string combo = argv[2];
        size_t start = 0;
        while (start <= combo.size()) {
            size_t plus = combo.find('+', start);
            std::string k = combo.substr(start, plus == std::string::npos ? std::string::npos : plus - start);
            keys += std::string(keys.empty() ? "" : ",") + "{\"type\":\"qcode\",\"data\":\"" + k + "\"}";
            if (plus == std::string::npos) break;
            start = plus + 1;
        }
        qmp.execute("{\"execute\":\"system_reset\"}", resp);
        DWORD until = GetTickCount() + static_cast<DWORD>(atof(argv[3]) * 1000);
        int sent = 0;
        while (GetTickCount() < until) {
            qmp.execute("{\"execute\":\"send-key\",\"arguments\":{\"keys\":[" + keys + "],\"hold-time\":250}}", resp, 1500);
            ++sent;
        }
        std::cout << "reset, held " << combo << " (" << sent << " presses)\n";
        return 0;
    }

    if (cmd == "relink-shortcuts") {
        // Re-creates every installed app's Start menu and Desktop shortcuts (used after upgrades).
        lsm::runtime::AppRegistry reg;
        reg.load();
        for (const auto& a : reg.list()) {
            lsm::runtime::remove_app_shortcuts(a.name, a.id);
            std::string ico = lsm::core::resolve_lsm_root() + "\\runtime\\apps\\icons\\" + a.id + ".ico";
            if (!std::filesystem::exists(ico) && !a.icon_path.empty()) lsm::runtime::convert_icns_to_ico(a.icon_path, ico);
            std::string lnk;
            bool ok = lsm::runtime::create_app_start_menu_shortcut(a.name, a.id, ico, lnk);
            std::cout << (ok ? "linked  " : "FAILED  ") << a.name << "  " << lnk << "\n";
        }
        std::error_code ec;
        PWSTR p = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Programs, 0, nullptr, &p))) {
            std::filesystem::path old = std::filesystem::path(p) / L"LSM Apps";
            if (std::filesystem::is_empty(old, ec)) std::filesystem::remove(old, ec);
        }
        CoTaskMemFree(p);
        return 0;
    }

    if (cmd == "hide-runtime-windows") {
        // The macOS runtime must never be visible to the user: hide any window owned by QEMU.
        std::vector<DWORD> pids;
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        PROCESSENTRY32W pe{}; pe.dwSize = sizeof(pe);
        if (snap != INVALID_HANDLE_VALUE && Process32FirstW(snap, &pe)) {
            do { if (_wcsicmp(pe.szExeFile, L"qemu-system-x86_64.exe") == 0) pids.push_back(pe.th32ProcessID); }
            while (Process32NextW(snap, &pe));
        }
        if (snap != INVALID_HANDLE_VALUE) CloseHandle(snap);
        struct Ctx { std::vector<DWORD>* pids; int n; } ctx{&pids, 0};
        EnumWindows([](HWND h, LPARAM l) -> BOOL {
            auto* c = reinterpret_cast<Ctx*>(l);
            DWORD pid = 0; GetWindowThreadProcessId(h, &pid);
            // Hiding the window stalls reims-vgpu's presenter (no swapchain -> the guest display stops).
            // Instead keep it shown but off-screen, out of the taskbar and Alt+Tab, and click-through.
            for (DWORD p : *c->pids) if (p == pid) {
                wchar_t cls[64]{}; GetClassNameW(h, cls, 64);
                if (wcscmp(cls, L"IME") == 0 || wcscmp(cls, L"MSCTFIME UI") == 0) continue;
                LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
                ex = (ex | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT) & ~WS_EX_APPWINDOW;
                SetWindowLongPtrW(h, GWL_EXSTYLE, ex);
                RECT r{}; GetWindowRect(h, &r);
                SetWindowPos(h, HWND_BOTTOM, -32000, -32000, r.right - r.left, r.bottom - r.top,
                             SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_FRAMECHANGED);
                c->n++;
            }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&ctx));
        std::cout << "Hidden " << ctx.n << " runtime window(s) across " << pids.size() << " runtime process(es).\n";
        return 0;
    }

    if (cmd == "doctor") {
        auto report = lsm::core::probe_host_system(lsm::core::resolve_lsm_root() + "");
        std::cout << lsm::core::host_report_to_json(report) << "\n";
        return (report.whpx.partition_create_verified && report.primary_gpu.vulkan_supported) ? 0 : 1;
    }

    if (cmd == "vm-cmd") {
        lsm::core::VmManager vm;
        lsm::core::VmConfig cfg;
        std::cout << vm.build_qemu_command(cfg) << "\n";
        return 0;
    }

    if (cmd == "inspect" && argc >= 3) {
        lsm::runtime::AppBundleInfo info;
        std::string err;
        if (!lsm::runtime::inspect_macos_app(argv[2], info, err)) {
            std::cerr << "Error: " << err << "\n";
            return 1;
        }
        std::cout << "Name:       " << info.name << "\n"
                  << "Bundle ID:  " << info.id << "\n"
                  << "Version:    " << info.version << "\n"
                  << "Min macOS:  " << info.min_macos << "\n"
                  << "Arch:       " << lsm::runtime::arch_to_string(info.arch) << "\n"
                  << "ARM64 JIT:  " << (info.requires_arm64_translation ? "required" : "native x86_64") << "\n"
                  << "Executable: " << info.executable_path << "\n";
        return 0;
    }

    if (cmd == "apps") {
        lsm::runtime::AppRegistry reg;
        reg.load();
        std::cout << reg.to_json();
        return 0;
    }

    if (cmd == "import" && argc >= 3) {
        lsm::runtime::AppRegistry reg;
        reg.load();
        lsm::runtime::AppBundleInfo info;
        std::string err;
        if (!reg.register_app(argv[2], info, err)) {
            std::cerr << "Import failed: " << err << "\n";
            return 1;
        }
        std::string ico_out = lsm::core::resolve_lsm_root() + "\\runtime\\apps\\icons\\" + info.id + ".ico";
        if (!info.icon_path.empty()) {
            lsm::runtime::convert_icns_to_ico(info.icon_path, ico_out);
        }
        std::string lnk_path;
        lsm::runtime::create_app_start_menu_shortcut(info.name, info.id, ico_out, lnk_path);
        std::cout << "Imported: " << info.name << " (" << info.id << ") ["
                  << lsm::runtime::arch_to_string(info.arch) << "]\n"
                  << "Start Menu: " << lnk_path << "\n";
        return 0;
    }

    if (cmd == "open" && argc >= 3) {
        // Double-click handler for .dmg / .pkg / .app from Windows Explorer
        lsm::runtime::AppRegistry reg;
        reg.load();
        lsm::runtime::AppBundleInfo info;
        std::string err;
        if (!reg.register_app(argv[2], info, err)) {
            std::cerr << "Open failed: " << err << "\n";
            return 1;
        }
        std::string ico_out = lsm::core::resolve_lsm_root() + "\\runtime\\apps\\icons\\" + info.id + ".ico";
        if (!info.icon_path.empty()) lsm::runtime::convert_icns_to_ico(info.icon_path, ico_out);
        std::string lnk;
        lsm::runtime::create_app_start_menu_shortcut(info.name, info.id, ico_out, lnk);
        std::cout << "Registered & ready to launch: " << info.name << " (" << info.id << ")\n";
        return 0;
    }

    if (cmd == "register-shell") {
        std::string err;
        if (!lsm::runtime::register_windows_shell_associations(lsm::core::resolve_lsm_root() + "\\build\\native\\bin\\lsm.exe", err)) {
            std::cerr << "Shell registration failed: " << err << "\n";
            return 1;
        }
        std::cout << "Registered Windows Explorer double-click handlers for .dmg, .pkg, and .app (HKCU).\n";
        return 0;
    }

    if (cmd == "qmp-status") {
        lsm::core::QmpUnixClient qmp;
        std::string resp;
        if (!qmp.execute("{\"execute\":\"query-status\"}", resp)) {
            std::cerr << "QMP AF_UNIX query failed: " << resp << "\n";
            return 1;
        }
        std::cout << resp << "\n";
        return 0;
    }

    if (cmd == "qmp-type" && argc >= 3) {
        lsm::core::QmpUnixClient qmp;
        // Send Ctrl+C first to clear any partial bash line
        std::string resp;
        qmp.execute("{\"execute\":\"send-key\",\"arguments\":{\"keys\":[{\"type\":\"qcode\",\"data\":\"ctrl\"},{\"type\":\"qcode\",\"data\":\"c\"}],\"hold-time\":40}}", resp);
        Sleep(200);
        qmp.type_ascii_text(std::string(argv[2]) + "\n");
        std::cout << "Cleared prompt and typed command into guest via AF_UNIX QMP.\n";
        return 0;
    }

    if (cmd == "qmp-dump" && argc >= 3) {
        lsm::core::QmpUnixClient qmp;
        std::string ppm = lsm::core::resolve_lsm_root() + "\\cache\\tmp\\cli_screendump.ppm";
        std::string err;
        if (!qmp.capture_screendump_ppm(ppm, err)) {
            std::cerr << "QMP screendump failed: " << err << "\n";
            return 1;
        }
        std::vector<uint8_t> bmp;
        if (!lsm::core::ppm_file_to_bmp_bytes(ppm, bmp)) {
            std::cerr << "PPM -> BMP conversion failed\n";
            return 1;
        }
        std::ofstream f(argv[2], std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(bmp.data()), bmp.size());
        std::cout << "Captured headless setup frame to " << argv[2] << " (" << bmp.size() << " bytes)\n";
        return 0;
    }

    if (cmd == "bench") {
        lsm::compositor::RootlessCompositor comp;
        std::string err;
        if (!comp.start({}, err)) {
            std::cerr << "Compositor start failed: " << err << "\n";
            return 1;
        }
        std::cout << "Benchmarking DirectComposition on " << comp.gpu_adapter_name() << " (1920x1080, 120 frames)...\n";
        auto full = comp.benchmark_present(1920, 1080, 120, false);
        auto dirty = comp.benchmark_present(1920, 1080, 120, true);
        std::cout << "  Full-frame 1080p : avg=" << full.avg_us << " us, p50=" << full.p50_us
                  << " us, p99=" << full.p99_us << " us (" << full.fps << " FPS)\n"
                  << "  Dirty-rect 128x64: avg=" << dirty.avg_us << " us, p50=" << dirty.p50_us
                  << " us, p99=" << dirty.p99_us << " us (" << dirty.fps << " FPS)\n";
        comp.stop();
        return 0;
    }

    if (cmd == "compositor-verify") {
        lsm::compositor::RootlessCompositor comp;
        std::string err;
        if (!comp.start({}, err)) {
            std::cerr << "Compositor start failed: " << err << "\n";
            return 1;
        }
        std::cout << "DirectComposition initialized on GPU: " << comp.gpu_adapter_name() << "\n";

        lsm::proto::WindowDescriptor desc{};
        desc.window_id = 1001;
        desc.pid = GetCurrentProcessId();
        desc.bounds = {120, 120, 640, 360};
        desc.visible = 1;
        comp.create_or_update_window(desc, "LSM DirectComposition Hardware Surface Check");
        Sleep(150);

        std::vector<uint8_t> pixels(640u * 360u * 4u, 0xFF);
        for (uint32_t y = 0; y < 360; ++y) {
            for (uint32_t x = 0; x < 640; ++x) {
                size_t idx = (y * 640u + x) * 4u;
                pixels[idx + 0] = static_cast<uint8_t>((x * 255) / 640); // B
                pixels[idx + 1] = static_cast<uint8_t>((y * 255) / 360); // G
                pixels[idx + 2] = 48;                                    // R
                pixels[idx + 3] = 255;                                   // A
            }
        }
        bool presented = comp.present_bgra_frame(1001, 640, 360, 640 * 4, pixels.data());
        auto wins = comp.list_windows();
        std::cout << "Presented hardware frame: " << (presented ? "OK" : "FAIL")
                  << " | Active windows: " << wins.size() << "\n";
        Sleep(250);
        comp.destroy_window(1001);
        Sleep(100);
        comp.stop();
        return presented ? 0 : 1;
    }

    if (cmd == "audio-verify") {
        lsm::services::WasapiAudioBridge audio;
        if (!audio.initialize(48000, 2)) {
            std::cerr << "WASAPI initialization failed.\n";
            return 1;
        }
        std::cout << "WASAPI initialized on endpoint: " << audio.device_name() << "\n";
        std::vector<float> silence(480 * 2, 0.0f);
        bool ok = audio.write_float_pcm(silence.data(), 480);
        std::cout << "PCM buffer submission: " << (ok ? "OK" : "FAIL") << "\n";
        audio.shutdown();
        return ok ? 0 : 1;
    }

    print_usage();
    return 1;
}
