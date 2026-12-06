#include "lsm/host_probe.hpp"
#include "lsm/protocol.hpp"
#include "lsm/compositor.hpp"
#include "lsm/services.hpp"
#include "lsm/app_registry.hpp"
#include "lsm/guest_bridge.hpp"
#include "lsm/shell_integration.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <cassert>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <thread>
#include <vector>

#pragma comment(lib, "ws2_32.lib")

#define LSM_CHECK(cond) do { \
    if (!(cond)) { \
        std::cerr << "CHECK FAILED at line " << __LINE__ << ": " #cond "\n"; \
        return 1; \
    } \
} while (0)

int main() {
    std::cout << std::unitbuf;
    std::cout << "[test] 1. Protocol header validation...\n";
    lsm::proto::FrameHeader hdr{};
    hdr.channel = static_cast<uint16_t>(lsm::proto::Channel::Window);
    hdr.type = static_cast<uint16_t>(lsm::proto::MsgType::WindowFrame);
    hdr.payload_size = 1024;
    LSM_CHECK(lsm::proto::validate_header(hdr));
    hdr.payload_size = lsm::proto::LSM_MAX_PAYLOAD_SIZE + 1;
    LSM_CHECK(!lsm::proto::validate_header(hdr));

    std::cout << "[test] 2. WHPX live partition verification...\n";
    auto whpx = lsm::core::probe_whpx(true);
    LSM_CHECK(whpx.dll_present);
    LSM_CHECK(whpx.hypervisor_present);
    LSM_CHECK(whpx.partition_create_verified);

    std::cout << "[test] 3. Vulkan & discrete GPU verification...\n";
    auto gpu = lsm::core::probe_primary_gpu();
    LSM_CHECK(gpu.vulkan_supported);
    LSM_CHECK(gpu.dedicated_vram_bytes > 0);
    std::cout << "       GPU=" << gpu.name
              << " Vulkan=" << gpu.vulkan_api_major << "." << gpu.vulkan_api_minor << "." << gpu.vulkan_api_patch
              << " Win32ExtMem=" << gpu.ext_external_memory_win32 << "\n";

    std::cout << "[test] 4. SharedFolderManager path traversal security...\n";
    lsm::services::SharedFolderManager sfm;
    std::string err;
    LSM_CHECK(!sfm.add_mapping({"bad", "C:\\", "/Volumes/C", false}, err)); // Must block C:\ root
    LSM_CHECK(sfm.add_mapping({"shared", "F:\\LSM\\runtime\\shared", "/Volumes/LSM-Shared", false}, err));
    std::string resolved;
    LSM_CHECK(sfm.resolve_safe_host_path("shared", "docs/readme.txt", resolved));
    LSM_CHECK(!sfm.resolve_safe_host_path("shared", "../../Windows/System32", resolved)); // Must block traversal

    std::cout << "[test] 5. Mach-O x86_64 & ARM64 & Universal header parser...\n";
    std::filesystem::create_directories("F:\\LSM\\cache\\tmp");
    auto write_u32s = [](const std::string& p, const std::vector<uint32_t>& words) {
        std::ofstream f(p, std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(words.data()), words.size() * sizeof(uint32_t));
    };
    write_u32s("F:\\LSM\\cache\\tmp\\test_x64.macho", {0xFEEDFACFu, 0x01000007u});
    write_u32s("F:\\LSM\\cache\\tmp\\test_arm64.macho", {0xFEEDFACFu, 0x0100000Cu});
    LSM_CHECK(lsm::runtime::inspect_macho_architecture("F:\\LSM\\cache\\tmp\\test_x64.macho") == lsm::runtime::BinaryArch::X86_64);
    LSM_CHECK(lsm::runtime::inspect_macho_architecture("F:\\LSM\\cache\\tmp\\test_arm64.macho") == lsm::runtime::BinaryArch::Arm64);

    std::cout << "[test] 6. VK -> macOS keycode translation...\n";
    LSM_CHECK(lsm::compositor::vk_to_mac_keycode('A') == 0x00);
    LSM_CHECK(lsm::compositor::vk_to_mac_keycode(VK_RETURN) == 0x24);
    LSM_CHECK(lsm::compositor::vk_to_mac_keycode(VK_LWIN) == 0x37);

    std::cout << "[test] 7. End-to-end GuestBridge -> DirectComposition TCP loopback...\n";
    {
        WSADATA wsa{};
        LSM_CHECK(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
        SOCKET srv = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        LSM_CHECK(srv != INVALID_SOCKET);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(17445);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        int opt = 1;
        setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt), sizeof(opt));
        LSM_CHECK(bind(srv, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        LSM_CHECK(listen(srv, 1) == 0);

        lsm::compositor::RootlessCompositor comp;
        lsm::services::ClipboardBridge clip;
        lsm::services::WasapiAudioBridge audio;
        std::string comp_err;
        LSM_CHECK(comp.start({}, comp_err));

        lsm::runtime::GuestBridge bridge(comp, clip, audio);
        bridge.start("127.0.0.1", 17445);

        std::thread mock_guest([srv]() {
            SOCKET cli = accept(srv, nullptr, nullptr);
            if (cli == INVALID_SOCKET) return;

            const char* title = "Calculator (Loopback Test)";
            lsm::proto::WindowDescriptor desc{};
            desc.window_id = 4242;
            desc.pid = 777;
            desc.bounds = {100, 100, 320, 240};
            desc.visible = 1;
            desc.title_len = static_cast<uint16_t>(std::strlen(title));

            std::vector<uint8_t> wbuf(sizeof(desc) + desc.title_len);
            std::memcpy(wbuf.data(), &desc, sizeof(desc));
            std::memcpy(wbuf.data() + sizeof(desc), title, desc.title_len);

            lsm::proto::FrameHeader hdr{};
            hdr.channel = static_cast<uint16_t>(lsm::proto::Channel::Window);
            hdr.type = static_cast<uint16_t>(lsm::proto::MsgType::WindowCreated);
            hdr.payload_size = static_cast<uint32_t>(wbuf.size());
            send(cli, reinterpret_cast<const char*>(&hdr), sizeof(hdr), 0);
            send(cli, reinterpret_cast<const char*>(wbuf.data()), static_cast<int>(wbuf.size()), 0);

            Sleep(200);

            lsm::proto::WindowFrameHeader fh{};
            fh.window_id = 4242;
            fh.width = 320;
            fh.height = 240;
            fh.stride = 320 * 4;
            fh.pixel_format = 0;

            std::vector<uint8_t> fbuf(sizeof(fh) + fh.stride * fh.height, 0xCC);
            std::memcpy(fbuf.data(), &fh, sizeof(fh));

            hdr.type = static_cast<uint16_t>(lsm::proto::MsgType::WindowFrame);
            hdr.payload_size = static_cast<uint32_t>(fbuf.size());
            send(cli, reinterpret_cast<const char*>(&hdr), sizeof(hdr), 0);
            send(cli, reinterpret_cast<const char*>(fbuf.data()), static_cast<int>(fbuf.size()), 0);

            Sleep(300);
            closesocket(cli);
        });

        for (int i = 0; i < 60 && bridge.frames_received() < 2; ++i) Sleep(25);
        Sleep(150);
        auto wins = comp.list_windows();
        std::cout << "       frames_received=" << bridge.frames_received() << " wins=" << wins.size() << "\n";
        LSM_CHECK(wins.size() == 1);
        LSM_CHECK(wins[0].window_id == 4242);
        LSM_CHECK(wins[0].frames_presented >= 1);
        std::cout << "       Loopback window '" << wins[0].title << "' presented "
                  << wins[0].frames_presented << " hardware frame(s) over TCP!\n";

        bridge.stop();
        mock_guest.join();
        closesocket(srv);
        comp.destroy_window(4242);
        Sleep(50);
        comp.stop();
        WSACleanup();
    }

    std::cout << "[test] 8. Apple .icns -> Windows .ico converter...\n";
    {
        // Construct a minimal valid .icns containing an ic08 PNG chunk
        std::vector<uint8_t> icns = {
            'i','c','n','s', 0,0,0,32,
            'i','c','0','8', 0,0,0,24,
            0x89,'P','N','G',0x0D,0x0A,0x1A,0x0A,
            0,0,0,0, 0,0,0,0
        };
        std::ofstream f("F:\\LSM\\cache\\tmp\\test.icns", std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(icns.data()), icns.size());
        f.close();
        LSM_CHECK(lsm::runtime::convert_icns_to_ico("F:\\LSM\\cache\\tmp\\test.icns", "F:\\LSM\\cache\\tmp\\test.ico"));
        LSM_CHECK(std::filesystem::file_size("F:\\LSM\\cache\\tmp\\test.ico") == 22 + 16);
    }

    std::cout << "[test] ALL 8 CORE & INTEGRATION TESTS PASSED!\n";
    return 0;
}
